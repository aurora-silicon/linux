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

Alternate-Granule User Table Geometry (``CONFIG_ARM64_USER4K_EXPERIMENTAL``)
=============================================================================

On a 16 KiB host kernel (``PAGE_SHIFT == 14``, 48-bit VA, ``TCR_EL1.T0SZ == 16``),
downstream mixed-granule userspace (enabled by default unless ``user4k=off``)
allows individual user ``mm_struct`` instances to run with 4 KiB, 16 KiB
(native), or 64 KiB ``TTBR0_EL1`` page tables. Every alternative-granule
address space uses 48-bit user VAs (``TCR_EL1.T0SZ == 16``).

Table Sizes, Packing, and Hook Level Mapping (16 KiB Host Kernel)
-----------------------------------------------------------------

.. list-table::
   :header-rows: 1

   * - User granule
     - Hardware levels (root -> leaf)
     - Root table size & backing
     - Non-root table size per level
     - Tables per 16 KiB host page & placement
     - Hook ``level`` argument
   * - **4 KiB** (``mm_page_shift == 12``)
     - 4 levels: ``L0 -> L1 -> L2 -> L3`` (9 bits/level, 512 entries/table)
     - 4 KiB (512 entries) from ``user4k_pgd_cache`` (4/page, 4 KiB-aligned); or 1 whole 16 KiB page (``order=0``, +12 KiB/mm) under ``ARM64_PGTABLE_PAGE_SIZED_PGD``
     - L1 (PUD): 4 KiB; L2 (PMD): 4 KiB; L3 (PTE): 4 KiB
     - **4 sub-tables per 16 KiB host page** (``order=0``) of the **same level and same mm**, packed at offsets ``+0x0000``, ``+0x1000``, ``+0x2000``, ``+0x3000`` via per-mm, per-level ``struct fragment_pool``
     - Exact 1:1 with 4 KiB hardware levels: L0 (``0``), L1 (``1``), L2 (``2``), L3 (``3``)
   * - **16 KiB** (native, ``mm_page_shift == 14``)
     - 4 levels: ``L0 -> L1 -> L2 -> L3`` (1 + 11 + 11 + 11 bits)
     - 16 B (2 entries) from ``pgd_cache`` (up to 1024/page, 16 B-aligned); or 1 whole 16 KiB page (``order=0``, +16,368 B/mm) under ``ARM64_PGTABLE_PAGE_SIZED_PGD``
     - L1 (PUD): 16 KiB (2048 entries); L2 (PMD): 16 KiB (2048); L3 (PTE): 16 KiB (2048)
     - 1 table per 16 KiB host page (``order=0``)
     - Exact 1:1 with 16 KiB hardware levels: L0 (``0``), L1 (``1``), L2 (``2``), L3 (``3``)
   * - **64 KiB** (``mm_page_shift == 16``)
     - 3 levels: ``L1 -> L2 -> L3`` (L0/PUD folded, ``mm_pud_folded(mm) == true``; 6 + 13 + 13 bits)
     - 64 KiB allocation (``order=2``, 4 contiguous 16 KiB host pages, 64 KiB-aligned; 64 active entries = 512 B) from ``user64k_pgd_cache`` or ``__get_free_pages(order=2)`` under ``ARM64_PGTABLE_PAGE_SIZED_PGD`` (+0 B/mm)
     - L2 (PMD): 64 KiB (8192 entries, ``order=2``); L3 (PTE): 64 KiB (8192 entries, ``order=2``)
     - No sub-table sharing; each table occupies 4 contiguous 16 KiB host pages (``order=2``, 64 KiB-aligned)
     - Exact 1:1 with 64 KiB hardware levels: root = L1 (``1``), PMD = L2 (``2``), PTE = L3 (``3``); L1 entries are written via ``pud_populate()`` -> ``set_pud()`` (level ``1``)

Sub-Table Pool Lifecycle (``arch/arm64/mm/user4k-pgalloc.c``)
-------------------------------------------------------------

- For 4 KiB user spaces on a 16 KiB kernel (``shift < PAGE_SHIFT``),
  ``arm64_user_pt_alloc_granule()`` maintains three separate
  ``struct fragment_pool`` lists per ``mm_struct``
  (``mm->context.user4k_pt_frag[USER4K_PT_{PTE,PMD,PUD}]``).
- Each backing 16 KiB host page (``struct ptdesc`` with ``PT_fragmented`` set
  and ``pt_frag_shift == 12``) holds 4 sub-tables at ``base + 0x0000``,
  ``+0x1000``, ``+0x2000``, ``+0x3000``, all belonging to the same hardware
  level (L1, L2, or L3).
- ``table_alloc(pa, order=0, level)`` is called **once** when the 16 KiB owner
  page is allocated and zeroed via ``pagetable_{pte,pmd,pud}_ctor()``;
  ``table_free(pa, order=0)`` is called **once** when the last of the 4 slots
  is released and ``pt_frag_refcount`` reaches zero.
- When a previously freed 4 KiB slot is recycled from a live owner page, the
  owner page remains marked at its level and the recycled 4 KiB slice (512
  entries) is cleared through a single
  ``write_range(slots, 0, 0, 512, hook_level)`` call.
- Table descriptors in L0, L1, and L2 of a 4 KiB user ``mm`` carry **4 KiB-aligned**
  next-table addresses (``desc & GENMASK_ULL(47, 12)``): bits ``[13:12]``
  select sub-table slot ``0..3`` inside the 16 KiB owner frame. A monitor
  validating a 4 KiB table descriptor must check that the containing 16 KiB
  frame ``(target_pa & PAGE_MASK)`` is owned at ``level + 1`` and that
  ``target_pa`` is 4 KiB-aligned (not necessarily 16 KiB-aligned).
- For 64 KiB user spaces (``shift > PAGE_SHIFT``), ``fragment_pt_alloc()``
  allocates an ``order = 2`` (64 KiB) contiguous block directly; ``table_alloc``
  and ``table_free`` receive ``order = 2`` covering all 4 host frames.

Entry Formats Observed Per User Granule
---------------------------------------

- **4 KiB user:**
  - L3 page leaves: 4 KiB pages (``PTE_TYPE_PAGE``), 4 KiB-aligned output
    address (bits ``[47:12]``).
  - L3 contiguous hint: 64 KiB (16 consecutive 4 KiB PTEs, ``PTE_CONT``);
    disabled when ``ARM64_PGTABLE_NO_CONT_BIT`` is set.
  - L2 block leaves: 2 MiB anonymous THP blocks (``PMD_TYPE_SECT``) via
    ``do_anonymous_subpage_pmd()`` (``subpage_pmd_mm(mm) == true``); disabled
    when ``ARM64_PGTABLE_NO_PMD_BLOCK`` is set.
  - L1 block leaves: never used.
  - HugeTLB: refused in ``mm/mmap.c`` (``-EINVAL`` whenever
    ``mm_page_size(mm) != PAGE_SIZE``).
- **16 KiB user (native):**
  - L3 page leaves: 16 KiB pages (``PTE_TYPE_PAGE``), 16 KiB-aligned OA.
  - L3 contiguous hint: 2 MiB (128 PTEs, ``PTE_CONT``) for ``contpte`` and
    HugeTLB; disabled by ``ARM64_PGTABLE_NO_CONT_BIT``.
  - L2 block leaves: 32 MiB blocks (``PMD_TYPE_SECT``) for THP and HugeTLB;
    disabled by ``ARM64_PGTABLE_NO_PMD_BLOCK``.
  - L2 contiguous hint: 1 GiB (32 PMDs, ``PMD_SECT_CONT``) for HugeTLB;
    disabled by ``ARM64_PGTABLE_NO_CONT_BIT``.
  - L1 block leaves: never used on 16 KiB granule.
- **64 KiB user:**
  - L3 page leaves: 64 KiB pages (``PTE_TYPE_PAGE``), 64 KiB-aligned OA
    (bits ``[47:16]``).
  - L3 contiguous hint: 2 MiB (32 PTEs, ``PTE_CONT``); disabled by
    ``ARM64_PGTABLE_NO_CONT_BIT``.
  - L2 / L1 block leaves: never used (``subpage_pmd_mm(mm) == false`` and
    HugeTLB refused).

``TCR_EL1`` Changes Across Granule Context Switches
---------------------------------------------------

Between user address spaces of different granules (``cpu_do_switch_mm()`` in
``arch/arm64/mm/context.c`` and ``cpu_set_mm_tg0()`` in
``arch/arm64/include/asm/mmu_context.h``), **only ``TCR_EL1.TG0`` (bits
``[15:14]``) changes**:

- 4 KiB user: ``TCR_TG0_4K`` (``0b00``)
- 64 KiB user: ``TCR_TG0_64K`` (``0b01``)
- 16 KiB user: ``TCR_TG0_16K`` (``0b10``)

``TCR_EL1.T0SZ`` remains fixed at ``TCR_T0SZ(vabits_actual)`` (``16`` for
48-bit VA) across all three user granules; ``TG1``, ``T1SZ``, ``IPS``, ``A1``,
``EPD0``/``EPD1``, ``IRGN0``/``ORGN0``/``SH0``, and ``HA``/``HD`` do not change
on user granule transitions. (``__cpu_set_tcr_t0sz()`` changes ``T0SZ`` and
restores native ``TG0`` only when installing/uninstalling ``idmap_pg_dir``.)

The exact switch sequence when ``TG0`` changes is:

1. Install ``reserved_pg_dir`` in ``TTBR0_EL1`` (``cpu_set_reserved_ttbr0_nosync()``).
2. ``isb()``, write the new ``TCR_EL1.TG0``, ``isb()``, then
   ``local_flush_tlb_all()`` (because hardware TLBs may cache ``TG0``
   independently of ASID).
3. Update ``TTBR1_EL1`` ASID (``TCR_EL1.A1 == 1``), ``isb()``, then install the
   next ``mm->pgd`` in ``TTBR0_EL1``, ``isb()``.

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

Per-CPU Lazy-MMU Deferred Batching
==================================

Range callbacks cover contiguous runs already formed by arm64 and generic
``mm/`` helpers (large folios, ``fault_around``, kernel leaf splitting, and
contiguous huge pages), but order-0 bulk operations (``fork``, ``exit``,
``mprotect``, ``munmap``, ``vmalloc``) iterate one folio (often ``nr == 1``) at
a time inside ``lazy_mmu_mode_enable()`` / ``lazy_mmu_mode_disable()``.

When a backend provides ``struct arm64_pgtable_write_ops::write_batch``, the
hook layer enables a per-CPU deferred queue of up to
``ARM64_PGTABLE_BATCH_MAX`` (128) ``struct arm64_pgtable_batch_entry`` items
and delivers each flush as a single ``write_batch(entries, nr, caller)`` call
in exact program order. When ``CONFIG_ARM64_PGTABLE_WRITE_HOOKS`` is disabled
or no ``write_batch`` callback is registered, ``arm64_pgtable_write_batch_key``
remains off and the direct path is unchanged.

Deferrable vs. Synchronous Operations
-------------------------------------

Only level-3 (leaf PTE) updates in task context (``in_task()``) while
``is_lazy_mmu_mode_active()`` is true and whose old descriptor value is not
returned to the caller may be queued:

- **Deferred (queued into ``write_batch``):**

  - Plain L3 writes (``__set_pte``, ``set_ptes``, ``pte_clear``, ``clear_full_ptes``,
    ``vmap``/``vunmap`` leaf writes): queued as ``ARM64_PGTABLE_BATCH_WRITE``.
  - ``wrprotect_ptes()`` / ``ptep_set_wrprotect()`` (``fork`` COW protection):
    returns ``void``; queued as ``ARM64_PGTABLE_BATCH_WRPROTECT``. Backends
    should compute the replacement descriptor via
    ``arm64_pgtable_wrprotect_val()`` (which atomically transfers hardware
    dirty state ``PTE_WRITE && !PTE_RDONLY`` into software ``PTE_DIRTY`` before
    clearing ``PTE_WRITE`` and setting ``PTE_RDONLY``).
  - ``modify_prot_start_ptes()`` + ``modify_prot_commit_ptes()`` (``mprotect``):
    unless ``ARM64_WORKAROUND_2645198`` requires break-before-make, ``start``
    reads the live PTEs (accumulating accessed/dirty bits across ``nr``) with
    zero backend calls, and ``commit`` queues
    ``ARM64_PGTABLE_BATCH_WRITE_PRESERVE_AD`` (or
    ``ARM64_PGTABLE_BATCH_WRITE_PRESERVE_A`` when explicitly cleaning an
    already hardware-dirty PTE in ``clean_record_pte()``, so concurrent
    hardware ``PTE_AF`` updates are still preserved), preserving ``PTE_CONT``
    across fully covered aligned contiguous blocks without break-before-make
    violations. On flush, backends should merge concurrent hardware ``PTE_AF``
    / DBM updates via ``arm64_pgtable_merge_preserve_ad()`` or
    ``arm64_pgtable_merge_preserve_a()``.

- **Synchronous (never deferred):**

  - ``xchg_entry`` / ``cmpxchg_entry`` / ``clear_range`` (for example
    ``get_and_clear_full_ptes()`` on file-backed pages, ``ptep_test_and_clear_young``,
    ``ptep_set_access_flags``), which return the old descriptor or accumulated
    accessed/dirty state to the caller.
  - All non-leaf writes (levels -1..2: ``set_pmd``, ``pmd_populate``,
    ``pmd_clear``, ``set_pud``, ``set_p4d``, ``set_pgd``).
  - Range writes larger than ``ARM64_PGTABLE_BATCH_MAX`` (dispatched directly
    to ``write_range``).
  - Any update outside ``lazy_mmu_mode`` or in hard-IRQ, soft-IRQ, or NMI
    context.

Flush Points, Lock-Scope Invariant, Preemption, and IRQ Rules
-------------------------------------------------------------

**Lock-scope invariant:** every queued write must be flushed before the lock
protecting its slot (the per-page-table spinlock for user tables, or
``pgtable_split_lock`` / vmalloc serialization for kernel tables) is released.
In particular, any lazy-MMU section that may invoke a blocking allocator (for
example ``split_pmd()`` and ``split_pud()`` calling ``GFP_PGTABLE_KERNEL``)
must bracket the blocking call with ``lazy_mmu_mode_pause()`` and
``lazy_mmu_mode_resume()`` so direct reclaim or compaction cannot enter rmap
with lazy-MMU batching still enabled. As a backstop, queuing silently refuses
``PF_MEMALLOC`` context (shrinkers can legitimately reach lazy sections while
unmapping pfn-mapped objects).

The per-CPU queue is flushed at every ordering boundary:

1. **Lazy-MMU exit / pause / explicit flush:** ``arch_flush_lazy_mmu_mode()``
   (called by ``arch_leave_lazy_mmu_mode()``, nested ``lazy_mmu_mode_disable()``,
   and ``lazy_mmu_mode_pause()``) flushes the queue before emitting
   ``dsb(ishst); isb()``.
2. **Buffer or span-table full:** before exceeding ``ARM64_PGTABLE_BATCH_MAX``
   (128) entries, immediately upon reaching 128, or before adding a fifth
   distinct page-table page to the queue (so the 4-span summary never overflows
   or degrades to linear scans).
3. **Read or synchronous RMW of a queued slot:** ``__ptep_get()`` (checked
   inline against per-CPU ``arm64_pgtable_batch_nr`` and ``in_task()``, matching
   the queuing context predicate even under ``local_bh_disable()``) and
   synchronous L3 hooks (``xchg``, ``cmpxchg``, ``clear_range``, ``write``
   outside queue) test the 4-page span summary and a 256-bit slot hash bitmap
   in O(1), flushing only if the slot is actually present in the queue.

   This read-side flush goes beyond the generic ``lazy_mmu`` contract (which
   assumes callers do not read back PTEs written inside the same lazy section)
   because several in-tree arm64/mm lazy sections read back slots they just
   wrote before exiting lazy mode: ``contpte_try_fold()`` /
   ``__contpte_try_fold()`` (re-reading the block to check foldability),
   ``__page_table_check_ptes_set()`` (reading old entries on overwrite),
   ``zap_install_uffd_wp_if_needed()`` -> ``contpte_try_unfold()``,
   ``split_kernel_leaf_mapping()`` (second endpoint reading a table split by
   the first), and ``CONFIG_DEBUG_VM`` ``__check_safe_pte_update()``.
4. **Before any TLB invalidation:** ``local_flush_tlb_all()``,
   ``flush_tlb_all()``, ``flush_tlb_mm()``, ``__do_flush_tlb_range()``,
   ``flush_tlb_kernel_range()``, and ``__flush_tlb_kernel_pgtable()`` flush
   before the leading ``dsb()`` and ``tlbi``.
5. **Before any non-leaf write or table free:** any level < 3 update (such as
   ``pmd_populate()`` or ``pmd_clear()`` in ``zap_empty_pte_table()``) and
   ``table_free()`` / ``table_free_if_marked()`` flush the queue first so
   child L3 updates always land before parent links change or tables are freed.
6. **Preemption and context switch:** arm64's lazy MMU mode permits preemption
   inside kernel lazy sections. Queue mutations run under ``preempt_disable()``,
   and ``__switch_to()`` checks per-CPU ``arm64_pgtable_batch_nr`` inline
   (avoiding any out-of-line call when the queue is empty) and flushes any
   pending queue before ``dsb(ish)`` so updates are never stranded on an old
   CPU if a task migrates and are never visible to the next task. Because
   ``__switch_to()`` runs with the runqueue lock held and interrupts disabled,
   ``write_batch()`` must be safe in scheduler context with IRQs off (no
   sleeping, no non-raw locks, no wakeups, no synchronous ``printk()`` or
   ``WARN*()``; use ``printk_deferred()`` for diagnostics).
7. **Interrupt / soft-IRQ / NMI safety:** only ``in_task()`` touches the
   per-CPU queue; hard-IRQ, serving-softirq, and NMI callers (such as
   ``__set_fixmap()`` in ``ghes_iounmap_irq()`` or RCU table-free callbacks)
   bypass the queue completely and execute synchronously, preventing re-entrant
   corruption of a task's in-progress queue.

Batched Clear-and-Return-Old (File-Backed Zap)
----------------------------------------------

Anonymous page zaps discard accessed/dirty state via ``clear_full_ptes()``
(queued into ``write_batch``), whereas file-backed zaps in
``zap_present_ptes()`` must inspect each cleared PTE's exact accessed and dirty
bits for ``folio_mark_accessed()`` and ``folio_mark_dirty()``. For order-0
file folios (such as executable text and shared libraries), ``folio_pte_batch()``
stops at ``nr == 1`` whenever adjacent PTEs map distinct folios.

When a backend provides ``struct arm64_pgtable_write_ops::clear_batch``, the
hook layer enables ``arm64_pgtable_clear_batch_key`` and arm64 overrides
``arch_can_batch_clear_ptes()`` and ``get_and_clear_full_ptes_batch()``.
``zap_present_ptes()`` pre-scans up to 32 consecutive present order-0
file-backed PTEs in the same L3 table (256-byte ``old_ptes[]`` buffer on a
``noinline`` leaf frame, bounded by current ``mmu_gather`` batch room so
``delayed_rmap`` never spans extra batches), calls ``clear_batch()`` once to
atomically exchange each slot with 0 and return all pre-clear values in
``old_vals[]``, and then feeds each returned descriptor into the shared
``__zap_present_folio_ptes()`` accounting path.

Audit Backend
=============

``CONFIG_ARM64_PGTABLE_WRITE_AUDIT`` provides a non-intrusive debug backend
that can be enabled at boot with ``arm64_pgtable_audit=on``. At
``early_initcall()`` (before SMP bring-up, avoiding concurrent boot-time table
modifications) it allocates a per-PFN tracking table, registers itself with
``arm64_pgtable_write_hooks_register()`` (including ``write_batch`` and
``clear_batch``), walks existing page tables, and then checks every hooked
single-entry, range, and batched update for slot ownership, slot level, child
table level, zero-on-alloc invariants, contiguous-bit break-before-make
invariants, and any active format restrictions. Hooked writes to non-table
slots (such as kernel stack temporaries or vmalloc addresses) are classified
separately under ``non_table_slot`` (and ``non_table_stack_slot`` when
``object_is_on_stack()`` is true), with per-caller attribution exposed at
``/sys/kernel/debug/arm64_pgtable_audit/violation_callers``.

Violations increment counters, capture the first violation's class, level,
stack indicator, slot address, physical address, descriptor value, and caller
for ``summary``, emit ``WARN_ONCE()`` (or ``printk_deferred_once()`` from
``write_batch()``), and then perform the write anyway. Operation, batch-queue,
and violation counters are exposed under
``/sys/kernel/debug/arm64_pgtable_audit/``, along with a top-N caller
attribution table at ``/sys/kernel/debug/arm64_pgtable_audit/callers``
(writing to ``callers`` or ``violation_callers`` resets the table between
workloads).

An isolated, fail-soft in-kernel self-test exercises THP split/collapse,
hugetlb PMD and contiguous-PTE map/unmap, page-table-spanning moves, huge
vmalloc mappings, and batched file-backed clearing (each step in its own
temporary ``mm`` so precondition failures skip cleanly without leaving state
behind). It can be triggered either at boot via
``arm64_pgtable_audit_selftest=on`` (``late_initcall_sync()``) or after boot
by writing to ``/sys/kernel/debug/arm64_pgtable_audit/selftest``; per-step
status, violation deltas, and observed call counts are logged to ``dmesg`` and
readable from ``/sys/kernel/debug/arm64_pgtable_audit/selftest``.
