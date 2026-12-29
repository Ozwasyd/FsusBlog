.section .boot,"ax"
.code16
.globl _start
_start:
    cli
    cld
    mov $0xf000,%ax
    mov %ax,%ds
    xor %ax,%ax
    mov %ax,%ss
    mov $0x7c00,%sp
    lgdtl gdtr-_start
    mov %cr0,%eax
    or $1,%eax
    mov %eax,%cr0
    ljmpl $8,$pm
.balign 8
gdt:
    .quad 0,0x00cf9a000000ffff,0x00cf92000000ffff,0x00af9a000000ffff
gdtr:
    .word 31
    .long gdt
.code32
pm:
    mov $16,%ax
    mov %ax,%ss
    mov %ax,%ds
    mov %ax,%es
    xor %eax,%eax
    mov $0x1000,%edi
    mov $0x20000,%ecx
    rep stosl
    movl $0x2003,0x1000
    movl $0x3003,0x2000
    movl $0x83,0x3000
    mov $0x1000,%eax
    mov %eax,%cr3
    mov $0x620,%eax
    mov %eax,%cr4
    mov $1,%eax
    cpuid
    test $(1<<26),%ecx
    jz .Lnoavx
    mov $0x40620,%eax
    mov %eax,%cr4
    xor %ecx,%ecx
    xor %edx,%edx
    mov $XCR,%eax
    xsetbv
.Lnoavx:
    mov $0xc0000080,%ecx
    rdmsr
    or $0x100,%eax
    wrmsr
    mov %cr0,%eax
    and $~4,%eax
    or $0x80000002,%eax
    mov %eax,%cr0
    ljmp $24,$entry64
.code64
entry64:
    mov $0x80000,%rsp
    call __cpu_indicator_init
    call run
    mov $0x8900,%dx
    mov $shutdown,%esi
    mov $8,%ecx
    rep outsb
    hlt
shutdown:
    .ascii "Shutdown"
.section .reset,"ax"
    .byte 0xea
    .word 0,0xf000
    .fill 11,1,0x90
.section .note.GNU-stack,"",@progbits
