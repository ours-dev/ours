/* The machine's RAM begins at 0x80000000. The firmware occupies the first
   two mebibytes, so this image is linked just past it. QEMU loads an
   ET_EXEC at this address and the firmware jumps to _start. */
ENTRY(_start)

PHDRS {
    load PT_LOAD FLAGS(7);
}

SECTIONS {
    . = 0x80200000;
    .boot.text : {
        *(.boot.text)
    } :load
    .text : {
        *(.text*)
    }
    .data : {
        *(.data*)
    }
    .bss : {
        *(.bss*)
    }
}
