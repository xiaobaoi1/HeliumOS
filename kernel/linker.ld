ENTRY(_start)

/*
 * 高半核布局：
 *   低端 0x00100000：multiboot2 header + 启动入口 + 临时栈
 *   高半核 .text 起：VMA = KERNEL_VIRT_BASE + 物理 LMA
 *
 * 所有高半核 section 都用 AT(ADDR(...) - 0x80000000) 指定物理加载地址，
 * 保证 GRUB 把代码放到低端物理内存，同时 CPU 通过 0x80000000 直接映射执行。
 */
SECTIONS
{
    . = 0x00100000;
    _boot_start = .;

    .boot ALIGN(4K) :
    {
        *(.multiboot)
        *(.boot.text)
        *(.boot.data)
        *(.boot.bss)
    }
    _boot_end = .;

    . = 0x80000000 + _boot_end;
    _kernel_start = .;

    .text ALIGN(4K) : AT(ADDR(.text) - 0x80000000)
    {
        *(.text)
    }

    .rodata ALIGN(4K) : AT(ADDR(.rodata) - 0x80000000)
    {
        *(.rodata)
    }

    /* 异常表：用于内核访问用户指针 fault 恢复 */
    . = ALIGN(4);
    __ex_table_start = .;
    .ex_table : AT(ADDR(.ex_table) - 0x80000000) { *(__ex_table) }
    __ex_table_end = .;

    .data ALIGN(4K) : AT(ADDR(.data) - 0x80000000)
    {
        *(.data)
    }

    .bss ALIGN(4K) : AT(ADDR(.bss) - 0x80000000)
    {
        *(COMMON)
        *(.bss)
    }

    _kernel_end = .;
}