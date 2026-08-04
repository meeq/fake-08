/* This file intentionally shadows the toolchain's n64.ld. Libdragon passes
 * -Tn64.ld while linking from platform/n64, and GNU ld searches that working
 * directory before the N64 library paths. FAKE-08 needs the Step-hot Lua
 * functions gathered immediately after the boot code so their complete span
 * fits in the VR4300 I-cache without self-conflicts. When libdragon updates
 * its linker script, re-copy it and re-apply the single linker-layout
 * divergence in this file: the *(.text.lua_hot) line below.
 */

/* ========================================================================
 *
 * n64.ld -- Libdragon linker script
 *
 * Originally based on n64ld.x, developed by Frank Somers <frank@g0dev.com>,
 * with modifications by hcs (halleyscometsoftware@hotmail.com),
 * released under the Unlicense.
 * ========================================================================
 */

OUTPUT_FORMAT ("elf32-bigmips", "elf32-bigmips", "elf32-littlemips")
OUTPUT_ARCH (mips)
EXTERN (_start)
ENTRY (_start)

PHDRS
{
    irq PT_LOAD AT ( 0x80000000 );
    main PT_LOAD AT ( 0x80000400 );
}

SECTIONS {
    .intvectors 0x80000000 : {
        . = ALIGN(32);
        KEEP(*(.intvectors))
        __intvectors_end = .;
    } :irq

    /* The text section carries the app code and its relocation addr is
    * the first byte of the cart domain in cached, unmapped memory
    */
    .text 0x80000400 : {
        __text_start = .;
        *(.boot)
        . = ALIGN(16);
        __lua_hot_begin = .;
        /* Keep the established hot object groups at stable cache colors even
         * when an optimization shrinks one of them.  On the VR4300, allowing
         * that shrink to slide every later group can cost far more I-cache
         * misses than the removed instructions save.  Profile builds relax
         * the reservations because their instrumentation changes every size
         * and they are not shipping performance candidates. */
        *picoluaapi.o(.text.lua_hot)
        . = DEFINED(__fake08_relax_lua_layout)
            ? ALIGN(., 16) : __text_start + 0x0520;
        *ldo.o(.text.lua_hot)
        . = DEFINED(__fake08_relax_lua_layout)
            ? ALIGN(., 16) : __text_start + 0x0ac0;
        *lpico8lib.o(.text.lua_hot)
        . = DEFINED(__fake08_relax_lua_layout)
            ? ALIGN(., 16) : __text_start + 0x0da0;
        *ltable.o(.text.lua_hot)
        . = DEFINED(__fake08_relax_lua_layout)
            ? ALIGN(., 16) : __text_start + 0x1020;
        *lvm.o(.text.lua_hot)
        . = DEFINED(__fake08_relax_lua_layout)
            ? ALIGN(., 16) : __text_start + 0x12e0;
        *lvm.o(.text.lua_hot_settable)
        /* Numeric array lookup fits in the existing slack before the pinned
         * interpreter. It therefore moves neither established Lua helpers nor
         * any generic/API text after the Lua window. */
        *(.text.lua_hot_array)
        /* Catch a newly marked helper so it cannot silently fall into generic
         * text.  A shipping overflow then fails at the pinned interpreter. */
        *(.text.lua_hot)
        /* Keep the shipping interpreter at its measured VR4300 I-cache color
         * even as out-of-line helpers grow. __text_start is 0x80000400, so
         * +0x1540 preserves luaV_execute at 0x80001940. Profile builds expand
         * those helpers and explicitly relax this placement: they are
         * observers with different code anyway, and must never force ld to
         * move the location counter backwards. */
        . = DEFINED(__fake08_relax_lua_layout)
            ? ALIGN(., 16)
            : __text_start + 0x1540
                + (DEFINED(__fake08_lua_execute_pad)
                    ? __fake08_lua_execute_pad : 0);
        __lua_execute_begin = .;
        *(.text.lua_execute)
        /* The interpreter's integer-conversion cleanup creates useful free
         * space inside its I-cache window.  Do not spend that by recoloring
         * the already replay-swept tail helpers and all generic code. */
        . = DEFINED(__fake08_relax_lua_layout)
            ? ALIGN(., 16) : __text_start + 0x3620;
        *(.text.lua_hot_tail)
        __lua_hot_end = .;
        /* The shipping audio path has replay-swept I-cache colors guarded by
         * audio_icache_layout.ld.  Growing the Lua VM by 0x160 bytes would
         * otherwise recolor every later function.  Shipping builds define
         * __fake08_preserve_audio_layout and consume the rest of one complete
         * 16 KiB VR4300 I-cache period here: generic text then starts at the
         * old address plus 0x4000.  Observer/profile builds omit the symbol so
         * their instrumentation does not pay for or depend on this window. */
        . = DEFINED(__fake08_lock_post_lua_layout)
            /* One complete I-cache period after the current shipping
             * interpreter end at 0x80003a04. This lets Lua helper A/Bs change
             * their own hot window while every later text and data address
             * stays identical between arms. */
            ? __text_start + 0x7604
            : (DEFINED(__fake08_preserve_audio_layout)
                ? __text_start + 0x75a0
                : .);
        *(.text)
        /* LUA_TRACE_JIT calls a handful of handlers on every traced opcode.
         * Do not let unrelated generic-text growth recolor them in the
         * VR4300's direct-mapped I-cache. The live experiment moves the whole
         * JIT object to the next 16 KiB boundary after ordinary text; padding
         * sweeps below one cache period are then absorbed before it. */
        *(EXCLUDE_FILE (*LuaTraceJit.o) .text.*)
        KEEP(*(keep.text.*))
        /* Rare VM/library fallbacks are explicitly kept out of the VR4300
         * hot-loop cache colors above. */
        *(.fake08_cold)
        *(.init)
        *(.fini)
        *(.gnu.linkonce.t.*)
        /* Both print implementations remain present in live and control
         * builds. The full 16 KiB reservation makes offset sweeps invisible
         * to every subsequent VR4300 I-cache color (and to data placement). */
        . = DEFINED(__fake08_print_layout) ? ALIGN(0x4000) : ALIGN(., 16);
        __lua_print_base = .;
        . = DEFINED(__fake08_print_layout)
            ? __lua_print_base + __fake08_print_offset : .;
        KEEP(*picoluaapi.o(.lua_print.ordinary))
        KEEP(*picoluaapi.o(.lua_print.fast))
        __lua_print_end = .;
        . = DEFINED(__fake08_print_layout)
            ? __lua_print_base + 0x4000 : .;
        . = DEFINED(__fake08_lua_trace_layout) ? ALIGN(0x4000) : .;
        __lua_trace_base = .;
        /* Stable colors for the handler/API working set. These offsets are
         * the winning Lemmings replay layout; named input sections prevent a
         * new cold helper from silently recoloring every hot handler. */
        . = DEFINED(__fake08_lua_trace_layout)
            ? __lua_trace_base + 0x04e0 : .;
        *LuaTraceJit.o(.lua_trace.forloop)
        . = DEFINED(__fake08_lua_trace_layout)
            ? __lua_trace_base + 0x0b00 : .;
        *LuaTraceJit.o(.lua_trace.settable)
        . = DEFINED(__fake08_lua_trace_layout)
            ? __lua_trace_base + 0x0ce0 : .;
        *LuaTraceJit.o(.lua_trace.tableread)
        . = DEFINED(__fake08_lua_trace_layout)
            ? __lua_trace_base + 0x0ec0 : .;
        *LuaTraceJit.o(.lua_trace.gettable)
        . = DEFINED(__fake08_lua_trace_layout)
            ? __lua_trace_base + 0x1000 : .;
        *LuaTraceJit.o(.lua_trace.gettabup)
        . = DEFINED(__fake08_lua_trace_layout)
            ? __lua_trace_base + 0x1460 : .;
        *LuaTraceJit.o(.lua_trace.pset)
        . = DEFINED(__fake08_lua_trace_layout)
            ? __lua_trace_base + 0x1660 : .;
        *LuaTraceJit.o(.lua_trace.fastcall)
        . = DEFINED(__fake08_lua_trace_layout)
            ? __lua_trace_base + 0x1900 : .;
        *LuaTraceJit.o(.lua_trace.psetcall)
        . = DEFINED(__fake08_lua_trace_layout)
            ? __lua_trace_base + 0x2000 : .;
        *LuaTraceJit.o(.text.*)
        *LuaTraceJit.o(.lua_trace.*)
        . = ALIGN(16);
        __text_end  = .;
    } :main

   ASSERT(DEFINED(__fake08_relax_lua_layout)
          || DEFINED(__fake08_lua_execute_pad)
          || (__lua_execute_begin & 0x3fff) == 0x1940,
          "Lua interpreter I-cache color changed; re-profile it")
   ASSERT(DEFINED(__fake08_lua_execute_pad)
          ? (__fake08_lua_execute_pad & 31) == 0 : 1,
          "LUA_EXEC_ICACHE_PAD must be a 32-byte I-cache-line multiple")
   /* Detailed PROFILE=2/5 observers add a counter update to every dispatch
    * and are intentionally allowed to exceed the shipping cache window. They
    * are count probes, not timing candidates; keeping the assertion for the
    * normal layout preserves the hard shipping I$ budget while allowing the
    * instrumented ROM to link and report its interval. */
   ASSERT(DEFINED(__fake08_profile_layout)
          || (__lua_hot_end - __lua_hot_begin <= 0x4000),
          "Lua hot region outgrew the VR4300's 16 KiB I-cache")
   ASSERT((__fake08_print_offset & 31) == 0,
          "PRINT_FAST_OFFSET must be a 32-byte I-cache-line multiple")
   ASSERT(__lua_print_end <= __lua_print_base + 0x4000,
          "print entry points overflowed their 16 KiB color window")

   .eh_frame_hdr : { *(.eh_frame_hdr) }
   .eh_frame : { 
        __EH_FRAME_BEGIN__ = .; /* Define symbol for accessing eh_frame section */
        KEEP (*(.eh_frame)) 
    }
   .gcc_except_table : { *(.gcc_except_table*) } 
   .jcr : { KEEP (*(.jcr)) } 

    .rodata : {
        *(.rdata)
        *(.rodata)
        *(.rodata.*)
        KEEP(*(keep.rodata.*))
        *(.gnu.linkonce.r.*)
        . = ALIGN(4);
        __tdata_align = .;
        LONG (ALIGNOF(.tdata));
        . = ALIGN(8);
    }

    /* This is important to keep __CTOR_END__ consistent */
    . = ALIGN(4);

    .ctors : {
        __CTOR_LIST__ = .;
        /* Actually we should place the count here like;

        LONG((__CTOR_END__ - __CTOR_LIST__) / 4 - 2)

        but g++ seem to already do this (though incorrectly placing an 0xFFFFFFFF)
        and that breaks things if we also add it. Ideally this should be parsed
        by the code but we already know the end as well.

        The new build system links everything via g++ by default and should use
        __wrap___do_global_ctors and enables it via the --wrap linker option.
        When linking with ld, we should use __do_global_ctors, which is the default
        if you don't provide the --wrap option. */
        KEEP(*(EXCLUDE_FILE (*crtend.o) .ctors))
        KEEP(*(SORT(.ctors.*)))
        KEEP(*crtend.o(.ctors))
         /* Similarly we should have a;

        LONG(0)

        here, and g++ seem to insert it at __CTOR_END__ */
        __CTOR_END__ = .;
    }

    . = ALIGN(8);

    /* Data section has relocation address at start of RAM in cached,
    * unmapped memory, but is loaded just at the end of the text segment,
    * and must be copied to the correct location at startup
    * Gather all initialised data together.  The memory layout
    * will place the global initialised data at the lowest addrs.
    * The lit8, lit4, sdata and sbss sections have to be placed
    * together in that order from low to high addrs with the _gp symbol
    * positioned (aligned) at the start of the sdata section.
    * We then finish off with the standard bss section
    */
    .data : {
        __data_start = .;
        *(.data)
        *(.data.*)
        KEEP(*(keep.data.*))
        *(.gnu.linkonce.d.*)
        . = ALIGN(8);
    }
    
    .tdata : {
        __tls_base = .;
        __tdata_start = .;
        *(.tdata)
        *(.tdata.*)
        *(.gnu.linkonce.td.*)
        __tdata_end = .;
    }
    
    .tbss : {
        __tbss_start = .;
        *(.tbss)
        *(.tbss.*)
        *(.gnu.linkonce.tb.*)
        . = ALIGN(8);
        __tbss_end = .;
        __tls_end = .;
    }
    
    /* Fix dot for TBSS Sections */
    . = .+(__tbss_end-__tbss_start);
    
    /* Small data START */

    .sdata : {
        _gp = . + 0x8000;
        *(.sdata)
        *(.sdata.*)
        *(.gnu.linkonce.s.*)
        . = ALIGN(8);
    }

    .lit8 : {
        *(.lit8)
        . = ALIGN(8);
    }
    .lit4 : {
        *(.lit4)
        . = ALIGN(8);
    }

    . = ALIGN(8);
    __data_end = .;

    /* Here the ROM is finished. The rest is just in RAM */
    . = ALIGN(8);
    __rom_end = .;

    .sbss : {
         __bss_start = .;
        *(.sbss)
        *(.sbss.*)
        *(.gnu.linkonce.sb.*)
        *(.scommon)
        *(.scommon.*)
    }

    /* Small data END */

    /* Generated traces execute from this BSS arena. Its I-cache color is as
     * important as the static handlers above; ordinary text/data growth must
     * not silently move it onto the VM/API working set. */
    . = DEFINED(__fake08_lua_trace_layout)
        ? ALIGN(0x4000) + 0x2d40 : .;
    .lua_trace_arena (NOLOAD) : {
        *LuaTraceJit.o(.bss.lua_trace_arena)
    }

    . = ALIGN(8);
    .bss : {
        *(.bss)
        *(.bss*)
        *(.gnu.linkonce.b.*)
        *(COMMON)
        . = ALIGN(8);
        __th_tdata_copy = .;
        . = .+(__tdata_end-__tdata_start);
        . = ALIGN(8);
         __bss_end = .;
    }

    . = ALIGN(8);

    /* Deprecated */
    end = .;
}

/* Give an assert for a too huge binary. The maximum allowed size here is 8 MiB,
   minus the space for the stack and the initial low memory section. 
   Notice the exact size doesn't matter much: we want to detect mistakes that
   would be much harder to find at runtime when no heap is available... */
ASSERT(end - __text_start <= 8*1024*1024 - 64*1024 - 1024, "ERROR: the generated ELF is too big for N64 memory")
