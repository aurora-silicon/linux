#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise MGLRU aging with and without the arm64 page-table write backend.

Compile the arm64 and generic pgtable predicates, the vmscan decision and the
no-walk sequence update. Count requests for page-table walks during normal
and forced aging.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]

PRELUDE = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

struct lru_gen_mm_state { unsigned long seq; void *head, *tail; };
struct lru_gen_folio { unsigned long max_seq; };
struct lruvec { struct lru_gen_folio lrugen; struct lru_gen_mm_state state; };
struct lru_gen_mm_walk {
    struct lruvec *lruvec;
    unsigned long seq;
    int swappiness;
    bool force_scan;
};
struct mm_struct { int unused; };
struct lru_gen_mm_list { bool lock; };
struct mem_cgroup { struct lru_gen_mm_list list; };
static struct mem_cgroup group;
static struct lru_gen_mm_walk walk_context;
static struct mm_struct task;
#ifdef CONFIG_ARM64_PGTABLE_WRITE_HOOKS
static bool hooks;
#endif
static bool hw_young, walk_cap;
static int allocations, walks, advances;

#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define VM_WARN_ON_ONCE(x) assert(!(x))
#define WARN_ON_ONCE(x) assert(!(x))
#define spin_lock(p) do { assert(!*(p)); *(p) = true; } while (0)
#define spin_unlock(p) do { assert(*(p)); *(p) = false; } while (0)
#define lruvec_memcg(v) (&group)
#define get_mm_list(cg) (&(cg)->list)
#define get_mm_state(v) (&(v)->state)
#ifndef __always_inline
#define __always_inline inline
#endif
#ifdef CONFIG_ARM64_PGTABLE_WRITE_HOOKS
#define arm64_pgtable_write_hooks_enabled() hooks
#endif
#define arch_has_hw_pte_young() hw_young
#define get_cap(cap) walk_cap

static struct lru_gen_mm_walk *set_mm_walk(void *unused, bool allocate)
{
    assert(!unused && allocate);
    allocations++;
    return &walk_context;
}

static bool iterate_mm_list(struct lru_gen_mm_walk *walk, struct mm_struct **mm)
{
    if (!*mm) {
        *mm = &task;
        return false;
    }
    *mm = NULL;
    walk->lruvec->state.seq = walk->seq;
    return true;
}

static void walk_mm(struct mm_struct *mm, struct lru_gen_mm_walk *walk)
{
    assert(mm == &task && walk == &walk_context);
    walks++;
}

static bool inc_max_seq(struct lruvec *v, unsigned long seq, int swappiness)
{
    assert(!group.list.lock && seq == v->lrugen.max_seq);
    assert(swappiness == 60);
    advances++;
    v->lrugen.max_seq++;
    return true;
}
"""

CASES = r"""
int main(void)
{
    for (int i = 0; i < 16; i++) {
        hw_young = i & 2;
        walk_cap = i & 4;
        bool force = i & 8;
        bool expected = hw_young && walk_cap;
#ifdef CONFIG_ARM64_PGTABLE_WRITE_HOOKS
        hooks = i & 1;
        expected &= !hooks;
        assert(arch_wants_mglru_mm_walk() == !hooks);
#else
        assert(arch_wants_mglru_mm_walk());
#endif
        struct lruvec v = { .lrugen.max_seq = 5, .state = {4, &task, &task} };
        allocations = walks = advances = 0;
        assert(should_walk_mmu() == expected);
        assert(try_to_inc_max_seq(&v, 5, 60, force));
        assert(v.state.seq == 5 && v.lrugen.max_seq == 6);
        assert(!group.list.lock && advances == 1);
        if (!expected)
            assert(!v.state.head && !v.state.tail);
        /* Another reclaimer already handled this sequence. */
        assert(!try_to_inc_max_seq(&v, 5, 60, force));
        assert(try_to_inc_max_seq(&v, 6, 60, force));
        assert(v.state.seq == 6 && v.lrugen.max_seq == 7 && advances == 2);
        assert(allocations == 2 * expected && walks == allocations);
    }
    puts("16 MGLRU aging cases passed");
    return 0;
}
"""


def function(source, name):
    start = source.index("static bool " + name + "(")
    return source[start:source.index("\n}", start) + 2]


def walk_predicates():
    arm64 = (ROOT / "arch/arm64/include/asm/pgtable.h").read_text()
    generic = (ROOT / "include/linux/pgtable.h").read_text()
    # Reproduce the header order and let the real guards select the hook.
    guard = "#ifdef CONFIG_ARM64_PGTABLE_WRITE_HOOKS\n"
    arch_start = arm64.index(guard + "#define arch_wants_mglru_mm_walk ")
    arch_end = arm64.index("\n}", arch_start) + 2
    default_start = generic.index("#ifndef arch_wants_mglru_mm_walk\n")
    default_end = generic.index("\n#endif", default_start) + len("\n#endif")
    return (arm64[arch_start:arch_end] + "\n#endif\n" +
            generic[default_start:default_end] + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation", choices=[
        "ignore-hooks", "deny-default", "skip-predicate", "skip-advance"])
    args = parser.parse_args()
    source = (ROOT / "mm/vmscan.c").read_text()
    predicates = walk_predicates()
    body = "\n".join(function(source, name) for name in
                     ("should_walk_mmu", "iterate_mm_list_nowalk", "try_to_inc_max_seq"))
    if args.mutation == "ignore-hooks":
        predicates = predicates.replace("arm64_pgtable_write_hooks_enabled()", "false")
    elif args.mutation == "deny-default":
        predicates = predicates.replace("return true;", "return false;")
    elif args.mutation == "skip-predicate":
        body = body.replace("arch_wants_mglru_mm_walk()", "true")
    elif args.mutation == "skip-advance":
        body = body.replace("goto done;", "return success;", 1)
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "aging.c"
        path.write_text(PRELUDE + predicates + body + CASES)
        exe = path.with_suffix("")
        for options in (["-DCONFIG_ARM64_PGTABLE_WRITE_HOOKS"], []):
            subprocess.run([os.environ.get("HOSTCC", "cc"), "-std=c11", "-Wall", "-Werror",
                            *options, str(path), "-o", str(exe)], check=True)
            result = subprocess.run([str(exe)])
            if result.returncode:
                return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
