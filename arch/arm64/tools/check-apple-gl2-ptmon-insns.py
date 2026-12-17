#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
Build-time forbidden-instruction scanner for Apple Silicon GL2 page-table
monitor kernels (CONFIG_ARM64_APPLE_GL2_PTMON).

Mirrors all 68 FORBID rules from Aura's gl2_pt_insn_scan.c and scans every
4-byte word in the vmlinux regions that remain mapped executable in
swapper_pg_dir when GL2_PT_OP_ADOPT runs:

  - [_stext, _etext) minus pre-ADOPT NX sections:
      .hyp.text         [__hyp_text_start, __hyp_text_end)
      .cpuinit.text     [__cpuinit_text_start, __cpuinit_text_end)
      .unmediated.text  [__unmediated_text_start, __unmediated_text_end)
  - [__inittext_begin, __inittext_end) minus pre-ADOPT NX section:
      .init.boot.text   [__init_boot_text_start, __init_boot_text_end)

Fails with non-zero exit status and symbol+offset diagnostics on any hit.
"""

import bisect
import struct
import sys

SYS_MASK = 0xFFFFFFE0
FAST_MASK = 0xFFA80000
FAST_VALUE = 0xD5080000


def enc_msr(op0, op1, crn, crm, op2):
    return (0xD5000000 | ((op0 & 0x3) << 19) | ((op1 & 0x7) << 16) |
            ((crn & 0xF) << 12) | ((crm & 0xF) << 8) | ((op2 & 0x7) << 5))


def enc_msrr(op0, op1, crn, crm, op2):
    return (0xD5400000 | ((op0 & 0x3) << 19) | ((op1 & 0x7) << 16) |
            ((crn & 0xF) << 12) | ((crm & 0xF) << 8) | ((op2 & 0x7) << 5))


def enc_sys(op1, crn, crm, op2):
    return enc_msr(1, op1, crn, crm, op2)


# Exact 68 FORBID rules from Aura src/gl2_pt_insn_scan.{h,c}
FORBID_RULES = [
    # SPRR, GXF, and GL-banked control registers (op0=3, op1=6/4, CRn=15)
    (2,  "APPLE_GXF_CONFIG",      enc_msr(3, 6, 15, 1, 2)),
    (3,  "APPLE_SPRR_USER",       enc_msr(3, 6, 15, 1, 5)),
    (5,  "APPLE_SPRR_UMASK0",     enc_msr(3, 6, 15, 3, 0)),
    (6,  "APPLE_GXF_STATUS",      enc_msr(3, 6, 15, 8, 0)),
    (7,  "APPLE_GXF_ENTER",       enc_msr(3, 6, 15, 8, 1)),
    (8,  "APPLE_GXF_ABORT",       enc_msr(3, 6, 15, 8, 2)),
    (9,  "APPLE_VBAR_GL1",        enc_msr(3, 6, 15, 10, 2)),
    # GL1/GL12-banked stack pointer and exception/fault context
    (10, "APPLE_SP_GL12",         enc_msr(3, 6, 15, 10, 0)),
    (11, "APPLE_TPIDR_GL1",       enc_msr(3, 6, 15, 10, 1)),
    (12, "APPLE_SPSR_GL1",        enc_msr(3, 6, 15, 10, 3)),
    (13, "APPLE_ASPSR_GL1",       enc_msr(3, 6, 15, 10, 4)),
    (14, "APPLE_ESR_GL1",         enc_msr(3, 6, 15, 10, 5)),
    (15, "APPLE_ELR_GL1",         enc_msr(3, 6, 15, 10, 6)),
    (16, "APPLE_FAR_GL1",         enc_msr(3, 6, 15, 10, 7)),
    (17, "APPLE_VBAR_GL12",       enc_msr(3, 6, 15, 9, 2)),
    (18, "APPLE_SPSR_GL12",       enc_msr(3, 6, 15, 9, 3)),
    (19, "APPLE_ASPSR_GL12",      enc_msr(3, 6, 15, 9, 4)),
    (20, "APPLE_ESR_GL12",        enc_msr(3, 6, 15, 9, 5)),
    (21, "APPLE_ELR_GL12",        enc_msr(3, 6, 15, 9, 6)),
    (22, "APPLE_FAR_GL12",        enc_msr(3, 6, 15, 9, 7)),
    (23, "APPLE_AFSR1_GL1",       enc_msr(3, 6, 15, 0, 1)),
    (24, "APPLE_AFSR1_GL12",      enc_msr(3, 6, 15, 0, 3)),
    # GXF/SPRR EL12/EL02 aliases and SPR/hypervisor lockdown controls
    (25, "APPLE_GXF_ENTER_EL12",  enc_msr(3, 6, 15, 15, 2)),
    (26, "APPLE_GXF_ABORT_EL12",  enc_msr(3, 6, 15, 15, 3)),
    (27, "APPLE_SPRR_PERM_EL12",  enc_msr(3, 6, 15, 15, 7)),
    (28, "APPLE_SPRR_PERM_EL02",  enc_msr(3, 4, 15, 5, 2)),
    (29, "APPLE_SPR_LOCKDOWN_EL2", enc_msr(3, 4, 15, 0, 5)),
    (30, "APPLE_SPR_LOCKDOWN_EL1", enc_msr(3, 4, 15, 0, 6)),
    (31, "APPLE_AHCR_EL2",        enc_msr(3, 4, 15, 12, 1)),
    # Stage-1 Permission Indirection (FEAT_S1PIE)
    (32, "PIRE0_EL1",             enc_msr(3, 0, 10, 2, 2)),
    (33, "PIR_EL1",               enc_msr(3, 0, 10, 2, 3)),
    (34, "PIRE0_EL2",             enc_msr(3, 4, 10, 2, 2)),
    (35, "PIR_EL2",               enc_msr(3, 4, 10, 2, 3)),
    # Stage-1 TTBR (EL2 and FEAT_D128 MSRR)
    (38, "TTBR0_EL2",             enc_msr(3, 4, 2, 0, 0)),
    (39, "TTBR1_EL2",             enc_msr(3, 4, 2, 0, 1)),
    (40, "MSRR_TTBR0_EL1",        enc_msrr(3, 0, 2, 0, 0)),
    (41, "MSRR_TTBR1_EL1",        enc_msrr(3, 0, 2, 0, 1)),
    (42, "MSRR_TTBR0_EL2",        enc_msrr(3, 4, 2, 0, 0)),
    (43, "MSRR_TTBR1_EL2",        enc_msrr(3, 4, 2, 0, 1)),
    # TCR / TCR2 / aliases
    (45, "TCR_EL2",               enc_msr(3, 4, 2, 0, 2)),
    (46, "TCR2_EL1",              enc_msr(3, 0, 2, 0, 3)),
    (47, "TCR2_EL2",              enc_msr(3, 4, 2, 0, 3)),
    (48, "TCRALIAS_EL1",          enc_msr(3, 0, 2, 7, 6)),
    (49, "TCR2ALIAS_EL1",         enc_msr(3, 0, 2, 7, 7)),
    # SCTLR / SCTLR2 / aliases
    (51, "SCTLR_EL2",             enc_msr(3, 4, 1, 0, 0)),
    (52, "SCTLR2_EL1",            enc_msr(3, 0, 1, 0, 3)),
    (53, "SCTLR2_EL2",            enc_msr(3, 4, 1, 0, 3)),
    (54, "SCTLRALIAS_EL1",        enc_msr(3, 0, 1, 4, 6)),
    (55, "SCTLR2ALIAS_EL1",       enc_msr(3, 0, 1, 4, 7)),
    # Exception vector base registers
    (56, "VBAR_EL1",              enc_msr(3, 0, 12, 0, 0)),
    (57, "VBAR_EL2",              enc_msr(3, 4, 12, 0, 0)),
    # MAIR / AMAIR / FEAT_AIE
    (59, "MAIR_EL2",              enc_msr(3, 4, 10, 2, 0)),
    (60, "MAIR2_EL1",             enc_msr(3, 0, 10, 2, 1)),
    (61, "MAIR2_EL2",             enc_msr(3, 4, 10, 1, 1)),
    (62, "AMAIR_EL1",             enc_msr(3, 0, 10, 3, 0)),
    (63, "AMAIR_EL2",             enc_msr(3, 4, 10, 3, 0)),
    (64, "AMAIR2_EL1",            enc_msr(3, 0, 10, 3, 1)),
    (65, "AMAIR2_EL2",            enc_msr(3, 4, 10, 3, 1)),
    # Stage-2 MSRR and secure/permission controls
    (67, "MSRR_VTTBR_EL2",        enc_msrr(3, 4, 2, 1, 0)),
    (69, "VSTTBR_EL2",            enc_msr(3, 4, 2, 6, 0)),
    (70, "MSRR_VSTTBR_EL2",       enc_msrr(3, 4, 2, 6, 0)),
    (71, "VSTCR_EL2",             enc_msr(3, 4, 2, 6, 2)),
    (72, "S2PIR_EL2",             enc_msr(3, 4, 10, 2, 5)),
    # Set/way invalidate-only data cache maintenance
    (75, "DC_ISW",                enc_sys(0, 7, 6, 2)),
    (76, "DC_IGSW",               enc_sys(0, 7, 6, 4)),
    (77, "DC_IGDSW",              enc_sys(0, 7, 6, 6)),
    # Apple VMSA lock controls (appended to preserve existing rule IDs)
    (78, "APPLE_VMSA_LOCK_EL1",   enc_msr(3, 4, 15, 1, 2)),
    (79, "APPLE_VMSA_LOCK_EL12",  enc_msr(3, 4, 15, 2, 6)),
]

RULE_MAP = {val: (rid, name) for rid, name, val in FORBID_RULES}


def parse_elf64_le(data):
    if len(data) < 64 or data[:4] != b"\x7fELF":
        raise ValueError("not an ELF binary")
    if data[4] != 2 or data[5] != 1:
        raise ValueError("expected 64-bit little-endian ELF")

    e_shoff, = struct.unpack_from("<Q", data, 40)
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 58)

    sections = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size, sh_link, sh_info, sh_addralign, sh_entsize = \
            struct.unpack_from("<IIQQQQIIQQ", data, off)
        sections.append({
            "name_off": sh_name,
            "type": sh_type,
            "flags": sh_flags,
            "addr": sh_addr,
            "offset": sh_offset,
            "size": sh_size,
            "link": sh_link,
            "entsize": sh_entsize,
        })

    shstr = sections[e_shstrndx]
    shstr_bytes = data[shstr["offset"]:shstr["offset"] + shstr["size"]]

    def read_cstr(buf, pos):
        end = buf.find(b"\x00", pos)
        if end < 0:
            end = len(buf)
        return buf[pos:end].decode("utf-8", errors="replace")

    for s in sections:
        s["name"] = read_cstr(shstr_bytes, s["name_off"])

    sym_by_name = {}
    sorted_syms = []  # (addr, name)
    for s in sections:
        if s["type"] != 2:  # SHT_SYMTAB
            continue
        strtab = sections[s["link"]]
        str_bytes = data[strtab["offset"]:strtab["offset"] + strtab["size"]]
        entsize = s["entsize"] or 24
        count = s["size"] // entsize
        for idx in range(count):
            pos = s["offset"] + idx * entsize
            st_name, st_info, st_other, st_shndx, st_value, st_size = \
                struct.unpack_from("<IBBHQQ", data, pos)
            if not st_name or not st_value:
                continue
            name = read_cstr(str_bytes, st_name)
            if not name or name.startswith("$"):
                continue
            sym_by_name[name] = st_value
            st_type = st_info & 0xF
            if st_type in (0, 2):  # NOTYPE or FUNC
                sorted_syms.append((st_value, name))

    sorted_syms.sort(key=lambda x: x[0])
    return sections, sym_by_name, sorted_syms


def subtract_ranges(base_start, base_end, excludes):
    cur = [(base_start, base_end)]
    for ex_s, ex_e in excludes:
        if ex_s >= ex_e:
            continue
        nxt = []
        for s, e in cur:
            if ex_e <= s or ex_s >= e:
                nxt.append((s, e))
            else:
                if s < ex_s:
                    nxt.append((s, ex_s))
                if ex_e < e:
                    nxt.append((ex_e, e))
        cur = nxt
    return cur


def resolve_symbol(sorted_syms, sym_addrs, va):
    idx = bisect.bisect_right(sym_addrs, va) - 1
    if idx < 0:
        return f"{va:#x}"
    s_addr, s_name = sorted_syms[idx]
    return f"{s_name}+{va - s_addr:#x}"


def main():
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <vmlinux>", file=sys.stderr)
        return 2

    vmlinux_path = sys.argv[1]
    with open(vmlinux_path, "rb") as f:
        data = f.read()

    sections, syms, sorted_syms = parse_elf64_le(data)
    sym_addrs = [s[0] for s in sorted_syms]

    required = ["_stext", "_etext", "__inittext_begin", "__inittext_end"]
    for name in required:
        if name not in syms:
            print(f"ERROR: missing required symbol {name} in {vmlinux_path}",
                  file=sys.stderr)
            return 2

    exclude_pairs = [
        ("__hyp_text_start", "__hyp_text_end"),
        ("__cpuinit_text_start", "__cpuinit_text_end"),
        ("__unmediated_text_start", "__unmediated_text_end"),
        ("__init_boot_text_start", "__init_boot_text_end"),
    ]
    page_size = 0x1000
    if "swapper_pg_dir" in syms and "reserved_pg_dir" in syms:
        diff = syms["swapper_pg_dir"] - syms["reserved_pg_dir"]
        if diff in (0x1000, 0x4000, 0x10000):
            page_size = diff

    excludes = []
    for s_name, e_name in exclude_pairs:
        if s_name in syms and e_name in syms:
            s_va = syms[s_name]
            e_va = syms[e_name]
            if (s_va & (page_size - 1)) or (e_va & (page_size - 1)):
                print(f"ERROR: pre-ADOPT NX section {s_name}..{e_name} "
                      f"({s_va:#x}..{e_va:#x}) is not {page_size:#x}-aligned",
                      file=sys.stderr)
                return 1
            excludes.append((s_va, e_va))

    scan_windows = []
    for label, s_key, e_key in [
        ("runtime-text", "_stext", "_etext"),
        ("init-text", "__inittext_begin", "__inittext_end"),
    ]:
        for sub_s, sub_e in subtract_ranges(syms[s_key], syms[e_key], excludes):
            scan_windows.append((label, sub_s, sub_e))

    # Build list of PROGBITS allocated sections covering the scan windows
    prog_secs = [
        s for s in sections
        if s["type"] == 1 and (s["flags"] & 2) and s["size"] > 0  # PROGBITS + ALLOC
    ]

    hits = []
    scanned_bytes = 0
    for label, w_start, w_end in scan_windows:
        for s in prog_secs:
            s_start = s["addr"]
            s_end = s["addr"] + s["size"]
            ov_s = max(w_start, s_start)
            ov_e = min(w_end, s_end)
            if ov_s >= ov_e:
                continue
            ov_s_al = (ov_s + 3) & ~3
            ov_e_al = ov_e & ~3
            if ov_s_al >= ov_e_al:
                continue

            f_off = s["offset"] + (ov_s_al - s_start)
            length = ov_e_al - ov_s_al
            scanned_bytes += length
            view = memoryview(data)[f_off:f_off + length]
            for pos, (insn,) in enumerate(struct.iter_unpack("<I", view)):
                if (insn & FAST_MASK) != FAST_VALUE:
                    continue
                match = RULE_MAP.get(insn & SYS_MASK)
                if match:
                    rid, rname = match
                    va = ov_s_al + pos * 4
                    sym = resolve_symbol(sorted_syms, sym_addrs, va)
                    hits.append((label, s["name"], va, sym, insn, rid, rname))

    if hits:
        print(f"ERROR: {len(hits)} forbidden GL2 ptmon instruction(s) found in "
              f"post-ADOPT executable text ({vmlinux_path}):", file=sys.stderr)
        for label, sec, va, sym, insn, rid, rname in hits:
            print(f"  [{label} {sec}] {va:#018x} ({sym}): "
                  f"insn={insn:#010x} rule={rname} (id={rid})", file=sys.stderr)
        return 1

    return 0


if __name__ == "__main__":
    sys.exit(main())
