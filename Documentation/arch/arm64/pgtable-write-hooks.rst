.. SPDX-License-Identifier: GPL-2.0-only

===================================
Arm64 Page-Table Write Hooks
===================================

Overview
========

``CONFIG_ARM64_PGTABLE_WRITE_HOOKS`` provides an architecture-level hook
interface (``arch/arm64/include/asm/pgtable-hooks.h``) that funnels host
stage-1 page-table descriptor updates and page-table page lifecycle
transitions through a single set of primitives.

It is intended for security and verification backends that protect page-table
pages from direct kernel writes—for example a hypervisor, a privileged
execution-level monitor, a protection-key scheme, or a runtime completeness
auditor.

When ``CONFIG_ARM64_PGTABLE_WRITE_HOOKS`` is disabled, the inline wrappers
compile directly to the plain ``WRITE_ONCE()``, ``xchg_relaxed()``,
``cmpxchg_relaxed()``, and ``try_cmpxchg()`` operations and empty lifecycle
stubs with no generated-code change. When enabled with no backend registered,
each hook evaluates a single patched static branch
(``arm64_pgtable_write_hooks_key``) and executes the plain operation inline.

Relationship to Existing Infrastructure
=======================================

- **Lazy MMU mode** (``lazy_mmu_mode_enable()`` / ``lazy_mmu_mode_disable()``):
  arm64's lazy MMU hooks in ``asm/pgtable.h`` defer PTE synchronization
  barriers across multi-entry updates and support nesting. Unlike protection-key
  hardening proposals that only toggle a CPU-local register around direct
  stores, a monitor or hypervisor backend must mediate each descriptor update
  itself and know the target table level. Lazy MMU sections remain the natural
  boundary for future write batching (see `Batching Considerations`_).
- **contpte** (``arch/arm64/mm/contpte.c``): manages ``PTE_CONT`` folding and
  unfolding above the raw ``__set_ptes()`` / ``__ptep_*()`` helpers, so its
  updates pass through the hook layer automatically.
- **page_table_check**: validates user-accessible leaf mappings at the generic
  MM layer rather than intercepting individual descriptor writes or table-page
  ownership.
- **KVM ``struct kvm_pgtable_mm_ops``**: mediates KVM stage-2 and hyp stage-1
  walkers under ``arch/arm64/kvm/``, which are separate from host stage-1
  tables in ``arch/arm64/mm/``.

Hardware Level Convention
=========================

Hooks pass arm64 hardware translation levels so backends can validate table
hierarchy invariants independently of compile-time or runtime level folding:

- ``ARM64_PGTABLE_LEVEL_LM1`` (``-1``): 5-level PGD (``FEAT_LPA2``)
- ``ARM64_PGTABLE_LEVEL_L0`` (``0``): P4D, or root PGD with 4-level paging
- ``ARM64_PGTABLE_LEVEL_L1`` (``1``): PUD, or root PGD with 3-level paging
- ``ARM64_PGTABLE_LEVEL_L2`` (``2``): PMD, or root PGD with 2-level paging
- ``ARM64_PGTABLE_LEVEL_L3`` (``3``): PTE (leaf entries only)

For any level ``N < ARM64_PGTABLE_LEVEL_L3``, a valid table descriptor
(bits ``[1:0] == 0b11``) points to a page-table page of level ``N + 1``.

Backend Registration Contract
=============================

A backend implements ``struct arm64_pgtable_write_ops`` and calls
``arm64_pgtable_write_hooks_register()`` after ``jump_label_init()``:

- ``restrictions``: bitmask of ``ARM64_PGTABLE_NO_*`` format restrictions
- ``write_entry(slot, val, level, caller)``
- ``xchg_entry(slot, val, level, caller)``
- ``cmpxchg_entry(slot, old, new, level, caller)``
- ``write_range(slot, val, step, nr, level, caller)`` *(optional)*
- ``clear_range(slot, nr, level, caller)`` *(optional)*
- ``wrprotect_range(slot, nr, level, caller)`` *(optional)*
- ``modify_prot_start_range(slot, nr, level, caller)`` *(optional)*
- ``modify_prot_commit_range(slot, val, step, nr, level, caller)`` *(optional)*
- ``table_alloc(pa, order, level, caller)`` *(optional)*
- ``table_free(pa, order, caller)`` *(optional)*
- ``table_free_if_marked(pa, order, caller)`` *(optional)*

Range Operations and Run Bounds
-------------------------------

The five range callbacks match the existing arm64 batched helpers so no generic
MM caller changes:

- ``write_range``: writes ``nr`` consecutive slots starting at ``slot`` with
  initial descriptor ``val`` and per-entry physical address increment ``step``
  (bytes, or ``0`` for a constant fill such as zeroing). Used by
  ``__set_ptes_anysz()``, ``__set_ptes()``, ``huge_pte_clear()``,
  ``split_pmd()``, and ``split_pud()``.
- ``clear_range``: atomically clears ``nr`` consecutive slots and returns the
  first old entry with ``PTE_DIRTY`` and ``PTE_AF`` accumulated across the run
  (when the first entry is present). Used by ``__clear_full_ptes()``,
  ``__get_and_clear_full_ptes()``, ``get_clear_contig()``, and
  ``clear_flush()``.
- ``wrprotect_range``: atomically write-protects ``nr`` consecutive slots while
  preserving hardware dirty state. Used by ``__wrprotect_ptes()``.
- ``modify_prot_start_range`` / ``modify_prot_commit_range``: start and commit
  an ``mprotect`` transaction across ``nr`` consecutive slots in
  ``modify_prot_start_ptes()`` and ``modify_prot_commit_ptes()``.

Every range call operates strictly within a **single hardware page table** and
never crosses a table boundary. Maximum ``nr`` is bounded by one table:

- 4 KiB granule: at most ``512`` entries (``PTRS_PER_PTE`` / ``PTRS_PER_PMD``)
- 16 KiB granule: at most ``2048`` entries (``PTRS_PER_PTE`` / ``PTRS_PER_PMD``)
- 64 KiB granule: at most ``8192`` entries (``PTRS_PER_PTE`` / ``PTRS_PER_PMD``)

Runs are split at:

1. Page-table boundaries (``pmd_addr_end()`` / ``pmd_addr_end_mm()``) and
   folio / VMA contiguity boundaries (``folio_pte_batch()``) in generic ``mm/``
   walkers (``copy_pte_range()``, ``zap_pte_range()``, ``change_pte_range()``,
   ``move_ptes()``).
2. Contiguous-hint boundaries (``pte_cont_addr_end_mm()``: 16 / 128 / 32
   entries for 4K / 16K / 64K) in ``contpte_set_ptes()`` when ``PTE_CONT`` is
   enabled.
3. Single huge-page extents (``1``, ``CONT_PTES``, or ``CONT_PMDS``) in
   ``hugetlbpage.c``.
4. Full newly allocated tables (``PTRS_PER_PTE`` / ``PTRS_PER_PMD``) in
   ``split_pmd()`` and ``split_pud()``.

If a backend omits any optional range callback, the dispatcher falls back to
the corresponding single-entry callback loop.

Callbacks may be called in atomic, spinlock-held, or hard-IRQ context (for
example ``__set_fixmap()`` from ``ghes_iounmap_irq()``) and must not sleep.
The ``slot`` pointer may lie in the linear map, the kernel image
(``swapper_pg_dir``, ``bm_pte``, ``tramp_pg_dir``), or the fixmap
(``FIX_PGD``..``FIX_PTE``). Because ``mark_rodata_ro()`` unmaps the linear
alias of ``.bss``, backends translating fixmap or kernel-image addresses must
resolve kernel-image physical addresses via ``__phys_to_kimg()`` rather than
``__va()``.

Backend Format Restrictions
===========================

A backend can declare descriptor-format restrictions either early (after
``jump_label_init()`` and before ``paging_init()`` via
``arm64_pgtable_write_hooks_restrict()``) or when registering via
``struct arm64_pgtable_write_ops::restrictions``:

- ``ARM64_PGTABLE_NO_TABLE_ATTRS``: omit hierarchical table attribute bits
  ``[63:59]`` (``PXNTable``/``UXNTable``/``APTable``/``NSTable``) on table
  descriptors in ``pgalloc.h`` populate helpers and ``mmu.c`` table builders
  and splitters.
- ``ARM64_PGTABLE_NO_CONT_BIT``: disable setting ``PTE_CONT`` / ``PMD_SECT_CONT``
  on leaf mappings across userspace ``contpte``, kernel linear-map /
  ``__create_pgd_mapping()`` and leaf splitters, ``vmalloc``/``ioremap``
  contiguous PTEs, and ``CONT_PTE`` / ``CONT_PMD`` HugeTLB page sizes.
- ``ARM64_PGTABLE_NO_PUD_BLOCK``: disable level-1 (PUD) block mappings via
  ``pud_sect_supported()`` (linear map, huge ``vmalloc``, and PUD HugeTLB).
- ``ARM64_PGTABLE_NO_PMD_BLOCK``: disable level-2 (PMD) block mappings across
  the linear map, ``vmemmap``, huge ``vmalloc``, PMD/CONT_PMD HugeTLB, and
  PMD transparent huge pages.
- ``ARM64_PGTABLE_PAGE_SIZED_PGD``: allocate each root PGD table as its own
  whole physical page instead of packing multiple sub-page PGDs into a shared
  ``pgd_cache`` slab page. Required by backends that track one table type and
  level per physical frame or pin a root frame while a CPU uses it. On a
  16 KiB / 48-bit VA kernel (``PGD_SIZE == 16``), this costs an extra
  16,368 bytes (~16 KiB) per process (0 bytes on a 4 KiB / 48-bit VA kernel
  where ``PGD_SIZE == PAGE_SIZE``).

Each flag is backed by a static key that compiles to constant ``false`` when
``CONFIG_ARM64_PGTABLE_WRITE_HOOKS`` is disabled. Each restriction can also be
enabled individually from the kernel command line for bring-up and testing:

- ``arm64.no_table_attrs`` (also honoured in early PI code before the initial
  kernel-image mapping via ``arm64_sw.notblattr=1``)
- ``arm64.no_cont_pte`` (also honoured in early PI code via
  ``arm64_sw.nocontpte=1``)
- ``arm64.no_pud_block``
- ``arm64.no_pmd_block``
- ``arm64.page_sized_pgd``
- ``arm64.pgtable_reserve_va`` (requests a ``PMD_SIZE`` early reserved VA
  window via ``arm64_pgtable_request_reserved_va()``)

Early ``arm64_sw.notblattr=1`` and ``arm64_sw.nocontpte=1`` software feature
overrides (parsed in ``arch/arm64/kernel/pi/idreg-override.c`` before the
initial kernel-image mapping) are automatically propagated into the
corresponding restriction static keys at the start of ``paging_init()``.

Dedicated Early VA Reservation
==============================

Backends that freeze the level-3 page table(s) mapping their own resident image
cannot share those level-3 tables with unrelated ``vmalloc`` or ``ioremap``
allocations. Because one arm64 level-3 table covers exactly ``PMD_SIZE`` of
virtual address space (2 MiB on 4 KiB pages, 32 MiB on 16 KiB pages, 512 MiB
on 64 KiB pages), a backend can call ``arm64_pgtable_request_reserved_va()``
before ``arch_mm_preinit()`` (for example from an ``early_param()`` handler).

``arch_mm_preinit()`` invokes ``arm64_pgtable_reserve_early_va()`` after
``kasan_init()`` and ``declare_kernel_vmas()`` and before ``vmalloc_init()``,
calling ``vm_area_register_early()`` with ``VM_IOREMAP | VM_NO_GUARD`` and
``PMD_SIZE`` minimum size and alignment. ``vmalloc_init()`` imports the range
into the permanent busy ``vmap_area`` tree so no other kernel caller can ever
allocate inside that level-3 table. The backend retrieves the window base and
size later via ``arm64_pgtable_reserved_va()``.

**Parent tables remain shared:** a ``PMD_SIZE`` reservation guarantees
exclusive use of one **last-level (L3) table page only**. The parent tables
along the walk path to that L3 table (L0/L1/L2 in ``swapper_pg_dir``) are still
shared with unrelated ``vmalloc``, ``ioremap``, module, and BPF mappings (for
example, one L2 PMD table on 16 KiB pages covers 64 GiB of ``vmalloc`` space).
A backend that freezes the walk to its own image must therefore protect the
**individual entries** in L0, L1, and L2 that lead to its L3 table, while
continuing to allow sibling entries in those parent tables to be updated. No
additional hook is required for this: every entry and range write callback
already receives the exact target ``slot`` address (translatable to physical
slot address) and hardware ``level``, which suffices for the backend to reject
overwrites of any pinned parent-table slot while allowing writes to sibling
slots.

Unhooked Early-Boot Sites
=========================

Table construction that runs before ``jump_label_init()`` or with the MMU off
remains as plain writes because no backend can be active yet:

- ``arch/arm64/kernel/head.S`` and ``arch/arm64/kernel/pi/`` (position-independent
  early idmap and kernel-image tables)
- ``arch/arm64/mm/kasan_init.c`` bulk ``memcpy()`` / ``memset()`` on early
  shadow and temporary ``__initdata`` tables
- ``arch/arm64/mm/proc.S`` (``idmap_kpti_install_ng_mappings``) and
  ``map_entry_trampoline()`` ``memset()`` of ``tramp_pg_dir`` before backend
  activation

A backend activated after early boot must walk existing roots
(``swapper_pg_dir``, ``idmap_pg_dir``, ``tramp_pg_dir``, ``reserved_pg_dir``,
``efi_mm``, and any live ``mm_struct``) to adopt tables created before the
static key was enabled.

Batching Considerations
=======================

The range callbacks above cover contiguous runs already formed by arm64 and
generic ``mm/`` helpers (large folios, ``fault_around``, kernel leaf
splitting, and contiguous huge pages) with one backend call per run.

For order-0 bulk operations (``fork``, ``exit``, ``mprotect``, ``munmap``,
``vmalloc``) where callers still iterate one entry at a time, a future lazy-MMU
deferred write queue can be layered on ``arch_enter_lazy_mmu_mode()``,
``arch_flush_lazy_mmu_mode()``, and ``arch_leave_lazy_mmu_mode()`` in
``asm/pgtable.h``. Those hooks already wrap ``copy_pte_range()``,
``zap_pte_range()``, ``change_pte_range()``, ``move_ptes()``,
``vmap_pages_pte_range()``, ``vunmap_pte_range()``, ``update_range_prot()``,
and ``split_kernel_leaf_mapping()``. Because arm64's lazy MMU mode permits
sleeping and preemption (for example ``split_kernel_leaf_mapping()``), any
future per-CPU deferred queue must also flush on context switch or disable
preemption while buffered entries are pending.
