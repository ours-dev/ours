ENTRY(MAIN_ENTRY)

SECTIONS {
    . = 0;

    PROVIDE_HIDDEN(__executable_start = .);

    /* Build ID */
    .interp : { *(.interp) }
    .dynamic : { *(.dynamic) }

    /*
     * Page boundary inside the image head: .dynamic is writable, everything
     * after it here is read-only, and ElfImage's load policy demands that
     * neighbouring PT_LOADs with different permissions own disjoint pages.
     */
    . = ALIGN(CONSTANT(MAXPAGESIZE));
    .hash : { *(.hash) }
    .gnu.hash : { *(.gnu.hash) }
    .dynsym : { *(.dynsym) }
    .dynstr : { *(.dynstr) }
    .relr.auth.dyn : { *(.relr.auth.dyn) }
    ASSERT(SIZEOF(.relr.auth.dyn) == 0, ".relr.auth.dyn is not supported")
    .relr.dyn : { *(.relr.dyn) }
    ASSERT(SIZEOF(.relr.dyn) == 0, ".relr.dyn is not supported")
    /* The static-PIE relocation table: ElfImage::relocate() walks it at load
     * time to apply every R_X86_64_RELATIVE entry. */
    .rela.dyn : { *(.rela.dyn) *(.rela.*) }

    .note.gnu.build-id : {
        PROVIDE_HIDDEN(__build_id_note_start = .);
        *(.note.gnu.build-id)
        PROVIDE_HIDDEN(__build_id_note_end = .);
        /*
         * Record the build ID size, without the note header (including name)
         * of 16 bytes.  This is used below.
         */
        HIDDEN(__build_id_size = ABSOLUTE(__build_id_note_end - __build_id_note_start) - 16);
    }

    /*
     * Each PT_LOAD must own whole pages: ElfImage's load policy (shared with
     * physload's module loader) maps segments independently and requires
     * page-disjoint mappings, since neighbours with different permissions
     * cannot share one. Page-align every permission boundary, not just 8.
     */
    . = ALIGN(CONSTANT(MAXPAGESIZE));
    PROVIDE_HIDDEN(__code_start = .);
    .text : {
        *(SORT_BY_ALIGNMENT(.text*))
    }
    . = ALIGN(CONSTANT(MAXPAGESIZE));
    PROVIDE_HIDDEN(__code_end = .);

    PROVIDE_HIDDEN(__rodata_start = .);
    .rodata : {
        *(SORT_BY_ALIGNMENT(.rodata*))
    }

    /*
     * Source-based coverage (//system/lib/profdata) reads the compiler's
     * instrumentation sections through a begin and an end symbol each. The
     * output sections keep the compiler's own names, because llvm-profdata
     * finds the counters in the unstripped binary by name. Without
     * binary correlation the function records and names are part of the
     * loaded image, read-only, and live here; with it these are empty. They
     * are placed explicitly, and their bounds defined here, in every kernel and
     * not only an instrumented one: a section the script does not name is
     * placed wherever the linker chooses, and an empty one may be dropped,
     * taking its begin and end symbols with it.
     */
    __llvm_prf_data : {
        PROVIDE_HIDDEN(__start___llvm_prf_data = .);
        KEEP(*(__llvm_prf_data))
        PROVIDE_HIDDEN(__stop___llvm_prf_data = .);
    }
    __llvm_prf_names : {
        PROVIDE_HIDDEN(__start___llvm_prf_names = .);
        KEEP(*(__llvm_prf_names))
        PROVIDE_HIDDEN(__stop___llvm_prf_names = .);
    }
    __llvm_prf_vtab : {
        PROVIDE_HIDDEN(__start___llvm_prf_vtab = .);
        KEEP(*(__llvm_prf_vtab))
        PROVIDE_HIDDEN(__stop___llvm_prf_vtab = .);
    }
    __llvm_prf_vns : {
        PROVIDE_HIDDEN(__start___llvm_prf_vns = .);
        KEEP(*(__llvm_prf_vns))
        PROVIDE_HIDDEN(__stop___llvm_prf_vns = .);
    }

    /*
     * The sampling profiler unwinds kernel C++ frames from CFI emitted into
     * .eh_frame (PC-relative, so no runtime relocations are needed). The
     * section must be part of the loaded image; it is read-only and never
     * written, so it lives in the rodata segment.
     */
    . = ALIGN(8);
    .eh_frame : {
        PROVIDE_HIDDEN(__eh_frame_start = .);
        KEEP(*(.eh_frame))
        KEEP(*(.eh_frame.*))
        PROVIDE_HIDDEN(__eh_frame_end = .);
    }

    . = ALIGN(CONSTANT(MAXPAGESIZE));
    PROVIDE_HIDDEN(__rodata_end = .);

    PROVIDE_HIDDEN(__data_start = .);
    .data : {
        /* logz4::Domain registry (Domain::all()). Writable, unlike the
         * command and counter-descriptor registries in RELRO below: each
         * record holds its domain's runtime level floor, which `log level`
         * stores into. KEEP because nothing references a domain that no
         * surviving code logs to, and it should still be listed -- and
         * settable -- by name. The bound names are the __start_/__stop_ pair
         * a default layout would synthesize for this C-identifier section,
         * so src/domain.cpp reads the same symbols everywhere. */
        PROVIDE_HIDDEN(__start_logz4_domains = .);
        KEEP(*(logz4_domains))
        PROVIDE_HIDDEN(__stop_logz4_domains = .);

        *(SORT_BY_ALIGNMENT(.data*))
    }

    /*
     * The coverage counters the compiler's instrumentation increments, and the
     * bitmaps of the same kind. Writable, so they belong in the data segment,
     * and not in the RELRO range below that physboot maps read-only once the
     * image is relocated: a section left for the linker to place may land
     * there, and the first instrumented function to run would fault on it.
     * KEEP because nothing references a counter except the code that counts.
     */
    __llvm_prf_cnts : {
        PROVIDE_HIDDEN(__start___llvm_prf_cnts = .);
        KEEP(*(__llvm_prf_cnts))
        PROVIDE_HIDDEN(__stop___llvm_prf_cnts = .);
    }
    __llvm_prf_bits : {
        PROVIDE_HIDDEN(__start___llvm_prf_bits = .);
        KEEP(*(__llvm_prf_bits))
        PROVIDE_HIDDEN(__stop___llvm_prf_bits = .);
    }
    __llvm_prf_ucnts : {
        PROVIDE_HIDDEN(__start___llvm_prf_ucnts = .);
        KEEP(*(__llvm_prf_ucnts))
        PROVIDE_HIDDEN(__stop___llvm_prf_ucnts = .);
    }

    /* Aligned to Page Size */
    . = ALIGN(CONSTANT(MAXPAGESIZE));
    PROVIDE_HIDDEN(__data_end = .);

    /*
     * LLD only makes particular named sections part of PT_GNU_RELRO, so
     * all the special RELRO sections have to be merged into one output section.
     */
    PROVIDE_HIDDEN(__relro_start = .);
    .got : { *(.got*) }
    .data.rel.ro : ALIGN(8) {
        PROVIDE_HIDDEN(__commands_start = .);
        /* KEEP, like every other registry section in this file. A GKTL_COMMAND
         * record is referenced by nothing -- being found by walking this range
         * is the entire mechanism -- so without KEEP, --gc-sections collects
         * every one of them and __commands_start == __commands_end. The
         * registry was empty at run time for exactly that reason, which is
         * invisible from the console: an unknown command and a command that
         * was collected both do nothing. */
        KEEP(*(SORT_BY_ALIGNMENT(.gktl.commands*)))
        PROVIDE_HIDDEN(__commands_end = .);

        /* hsien test records (system/lib/hsien's TestRecord, emitted by
         * ktest's KTEST macro). The `ktest` command reads them on demand,
         * long after the .init tail has been handed back to the page
         * allocator, so they cannot live in .init.rodata. KEEP for the same
         * reason as the command registry: being found by walking this range
         * is the only reference to a record. */
        PROVIDE_HIDDEN(__hsien_tests_start = .);
        KEEP(*(SORT_BY_ALIGNMENT(.hsien.tests)))
        PROVIDE_HIDDEN(__hsien_tests_end = .);

        /* ktest suite hook records (kernel/lib/ktest's SuiteHook, emitted by
         * KTEST_SUITE_SETUP and KTEST_SUITE_TEARDOWN). The `ktest` command
         * reads them on demand like the hsien records above, so they cannot
         * live in the .init tail either. KEEP for the same reason: walking
         * this range is the only reference to a record. */
        PROVIDE_HIDDEN(__ktest_suite_hooks_start = .);
        KEEP(*(SORT_BY_ALIGNMENT(.ktest.suite_hooks)))
        PROVIDE_HIDDEN(__ktest_suite_hooks_end = .);

        /* ktest death-test records (kernel/lib/ktest's KTEST_DEATH, the same
         * hsien::TestRecord the live tests carry, in a section of its own).
         * The live registry's walk never reads here, so `ktest all` and a
         * filter run cannot run a death test; `ktest death <name>` does, and
         * the panic it ends in is the verdict, which is why the host gives
         * each one a fresh boot. KEEP for the same reason as the registries
         * above: walking this range is the only reference to a record. */
        PROVIDE_HIDDEN(__ktest_death_start = .);
        KEEP(*(SORT_BY_ALIGNMENT(.ktest.death)))
        PROVIDE_HIDDEN(__ktest_death_end = .);

        PROVIDE_HIDDEN(__gktl_counter_desc_start = .);
        *(.gktl.counter.descs*)
        PROVIDE_HIDDEN(__gktl_counter_desc_end = .);

        /* ours::CpuHotplugHook records (ours/cpu_hotplug_hook.hpp), resident:
         * a CPU goes offline and comes back long after boot. KEEP, as for the
         * commands above: the walk is the only reference to them. */
        PROVIDE_HIDDEN(__cpu_hotplug_hooks_start = .);
        KEEP(*(.cpu_hotplug.hooks))
        PROVIDE_HIDDEN(__cpu_hotplug_hooks_end = .);

        /* TODO(https://fxbug.dev/384994543): Alignment should actually be 8 if present. */
        *(.data.rel.ro*)
        ASSERT(ALIGNOF(.data.rel.ro) <= 32 || SIZEOF(.data.rel.ro) == 0,
                       ".data.rel.ro overalignment -> padding gaps");
    }
    /* Aligned to Page Size */
    . = ALIGN(CONSTANT(MAXPAGESIZE));
    PROVIDE_HIDDEN(__relro_end = .);

    PROVIDE_HIDDEN(__bss_start = .);
    .bss : ALIGN(16) {
        *(SORT_BY_ALIGNMENT(.bss*))

        . = ALIGN(16);
    }
    /* Aligned to Page Size */
    . = ALIGN(CONSTANT(MAXPAGESIZE));
    PROVIDE_HIDDEN(__bss_end = .);

    /*
     * Reclaimed once initialization is over -- and therefore the tail of the
     * image, not a slice out of its middle.  physboot places the whole image
     * in one contiguous physical allocation, so the only parts the kernel can
     * hand back to the page allocator without punching a hole in that
     * allocation are its two ends; the tail is the one that merges with
     * whatever free memory follows.
     */
    PROVIDE_HIDDEN(__init_start = .);

    PROVIDE_HIDDEN(__init_code_start = .);
    .init.text : AT(ADDR(.init.text)) {
        *(SORT_BY_ALIGNMENT(.init.boot.head))
        *(SORT_BY_ALIGNMENT(.init.boot*))
        *(SORT_BY_ALIGNMENT(.init.text*))
    }
    . = ALIGN(CONSTANT(MAXPAGESIZE));
    PROVIDE_HIDDEN(__init_code_end = .);

    PROVIDE_HIDDEN(__init_rodata_start = .);
    .init.rodata : AT(ADDR(.init.rodata)) {
        /* ours::mm::CpuLocal::Constructor, one for each CPU_LOCAL_OBJECT. KEEP:
         * the walk in CpuLocal::init() is the only reference to them. */
        . = ALIGN(8);
        PROVIDE_HIDDEN(__percpu_ctors_start = .);
        KEEP(*(.init.percpu_ctors))
        PROVIDE_HIDDEN(__percpu_ctors_end = .);

        /* gktl::Counter descriptors */
        PROVIDE_HIDDEN(__gktl_counter_desc_start = .);
        KEEP(*(SORT_BY_ALIGNMENT(.gktl.counter.descs)))
        PROVIDE_HIDDEN(__gktl_counter_desc_end = .);

        *(SORT_BY_ALIGNMENT(.init.rodata*))
    }
    . = ALIGN(CONSTANT(MAXPAGESIZE));
    PROVIDE_HIDDEN(__init_rodata_end = .);

    PROVIDE_HIDDEN(__init_data_start = .);
    .init.data : AT(ADDR(.init.data)) {
        /* ours::CpuLocal begin */
        . = ALIGN(CONSTANT(MAXPAGESIZE));
        PROVIDE_HIDDEN(__cpu_local_start = .);

        /* gktl::Counter begin */
        /*
         * KEEP, and not decoration. Nothing references a counter's storage by
         * name: GKTL_COUNTER_DEFINE emits COUNTER_STORAGE_##VAR into this
         * section and the Counter object only ever holds &COUNTER_DESCRIPTOR,
         * reaching the slot as COUNTERS_START[descriptor index]. With
         * --gc-sections on and no referrer, every one of these input sections
         * was collected -- __attribute__((used)) stops the *compiler* from
         * dropping it, not the linker. The descriptors survive because they
         * do have a referrer, and because their own placement below is
         * already KEEP()ed.
         *
         * The consequence was not merely that counters read zero. The section
         * came out empty, so __gktl_counter_start coincided with
         * __cpu_local_start and COUNTERS_START[i] indexed into whatever the
         * catch-all glob below had placed at the front of the per-CPU area:
         * every read returned an unrelated per-CPU word, and every add()
         * corrupted one. SpinLock::num_held_cpu() reporting 0x0400b000_00000000
         * plus a working low-half count is what that looks like from outside.
         */
        PROVIDE_HIDDEN(__gktl_counter_start = .);
        KEEP(*(.init.data.cpu_local.gktl.counter.storage))
        PROVIDE_HIDDEN(__gktl_counter_end = .);
        /*
         * The counters fill whole pages and nothing else is on them: a
         * program is given these pages of every CPU's unit as a VMO, and a
         * VMO is made of pages, so a word of other per-CPU data on the last
         * one would be shown to it too. __gktl_counter_start is page
         * aligned, since it follows __cpu_local_start.
         */
        . = ALIGN(CONSTANT(COMMONPAGESIZE));
        PROVIDE_HIDDEN(__gktl_counter_pages_end = .);
        /* gktl::Counter end */

        *(SORT_BY_ALIGNMENT(.init.data.cpu_local*))

        PROVIDE_HIDDEN(__cpu_local_end = .);
        /* ours::CpuLocal end*/

        . = ALIGN(CONSTANT(MAXPAGESIZE));

        /* A pointer to each gktl::InitHook, which gktl::InitSequence sorts in
         * place. The hooks they point at are in .init.rodata above. */
        PROVIDE_HIDDEN(__init_hooks_start = .);
        KEEP(*(.init.data.gktl.init_hooks))
        PROVIDE_HIDDEN(__init_hooks_end = .);

        *(SORT_BY_ALIGNMENT(.init.data*))
    }

    /*
     * .init_array is writable, so .ccrt_init belongs beside .init.data
     * rather than after .init.rodata: two PT_LOADs with different
     * permissions may not share a page (see the note above .text).
     *
     * It still gets a page of its own, because it is also the RELRO that
     * physboot maps read-only once it has relocated the image -- and it can
     * only do that for whole pages it does not have to share with the
     * writable data ahead of it.
     */
    . = ALIGN(CONSTANT(MAXPAGESIZE));
    .ccrt_init : {
        PROVIDE_HIDDEN(__ccrt_init_start = .);
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)
               SORT_BY_INIT_PRIORITY(.ctors.*)))
        KEEP(*(.init_array .ctors))
        PROVIDE_HIDDEN(__ccrt_init_end  = .);

        ASSERT(ALIGNOF(.ccrt_init) == 8 || SIZEOF(.ccrt_init) == 0,
               ".ccrt_init overalignment -> maybe padding gaps");
    }
    . = ALIGN(CONSTANT(MAXPAGESIZE));
    PROVIDE_HIDDEN(__init_data_end = .);

    PROVIDE_HIDDEN(__init_end  = .);

    PROVIDE_HIDDEN(__executable_end = .);

    ASSERT(__init_end == __executable_end, "the `.init*` sections must be the tail of the kernel image")

    /* Non-allocated section needs to be protected from GC with BFD ld. */
    .code-patches 0 : {
        KEEP(*(.code-patches))
    }
}
