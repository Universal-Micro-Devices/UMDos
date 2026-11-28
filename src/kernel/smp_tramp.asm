; ============================================================
; smp_tramp.asm - AP 启动跳板（P15），装入 0x8000 执行
;   BSP 通过 LAPIC INIT-SIPI-SIPI 让 AP 从 0x8000（CS=0x0800, IP=0）开始
;
;   信息块固定在 0x8F00，由 BSP 在发 SIPI 前填好（字段偏移必须和
;   src/kernel/smp.c 的 INFO_* 常量一致）：
;     +0x00  u32 cpu_index    本 CPU 的逻辑槽位（0 = BSP）
;     +0x04  u32 apic_id      LAPIC ID（仅诊断用）
;     +0x08  u64 ap_entry      C 入口 ap_entry(u32 cpu_index)
;     +0x10  u64 stack_top     AP 内核栈顶（BSP 用 kmalloc 分配，16KB）
;     +0x18  u64 pml4          内核 PML4 物理地址（0x1000，head.asm 建立）
;     +0x20  u64 gdt_ptr      内核 GDTR 伪描述符地址（gdt.c）
;     +0x28  u64 idt_ptr      内核 IDTR 伪描述符地址（idt.c）
;
;   为什么必须换内核 GDT/IDT：
;     - 本跳板的临时 GDT 里 0x08 是 32 位代码段、0x10 才是 64 位代码段；
;       而内核的 IDT 门用选择子 0x08（64 位代码），若不换 GDT，AP 一旦
;       进中断/异常就会在兼容模式下解码 64 位入口桩 → 三重故障 → 整机复位。
;     - 加载内核 IDT 后，AP 上的异常走正常 panic 路径（只停 AP），BSP 仍能
;       在超时后继续单核启动；否则 AP 任何异常都会让 -no-reboot 的 QEMU 退出。
; ============================================================
INFO equ 0x8F00

[BITS 16]
org 0x8000

start:
    cli
    cld
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    lgdt [gdtr]
    mov eax, cr0
    or eax, 1                       ; PE
    mov cr0, eax
    jmp 0x08:pm32                   ; 临时 GDT：0x08 = 32 位代码段

[BITS 32]
pm32:
    mov ax, 0x18                    ; 临时 GDT：0x18 = 数据段
    mov ds, ax
    mov es, ax
    mov ss, ax

    mov eax, [INFO + 0x18]          ; pml4 低 32 位（内核 PML4 = 0x1000）
    mov cr3, eax

    mov eax, cr4
    or eax, 0x620                   ; PAE | OSFXSR | OSXMMEXCPT
    mov cr4, eax

    mov ecx, 0xC0000080             ; IA32_EFER
    rdmsr
    or eax, 0x100                   ; LME
    wrmsr

    mov eax, cr0
    and eax, 0x9FFFFFF3             ; 清 CD/NW（复位默认开缓存禁用）+ TS/EM
    or eax, 0x80000023              ; PG | NE | MP | PE
    mov cr0, eax
    jmp 0x10:lm64                   ; 临时 GDT：0x10 = 64 位代码段

[BITS 64]
lm64:
    mov ax, 0x18
    mov ds, ax
    mov es, ax
    mov ss, ax

    mov rsp, [INFO + 0x10]          ; AP 内核栈顶（必须非 0）
    mov rax, [INFO + 0x20]          ; 内核 GDTR
    lgdt [rax]

    ; 换到内核 0x08（64 位代码段），之后 IDT 门/异常入口才有效
    push qword 0x08
    mov rax, kern_cs
    push rax
    lretq

kern_cs:
    mov ax, 0x10                    ; 内核 0x10 = 数据段
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax

    mov rax, [INFO + 0x28]          ; 内核 IDTR
    lidt [rax]

    mov edi, [INFO + 0x00]          ; cpu_index（u32 零扩展，避免读到 apic_id）
    mov rax, [INFO + 0x08]          ; ap_entry
    jmp rax

.hang:
    cli
    hlt
    jmp .hang

; ---- 临时 GDT：仅用于实模式 -> 长模式的切换 ----
align 8
gdt:
    dq 0
    dq 0x00CF9A000000FFFF           ; 0x08: 32 位代码
    dq 0x00AF9A000000FFFF           ; 0x10: 64 位代码（L=1）
    dq 0x00CF92000000FFFF           ; 0x18: 数据
gdtr:
    dw 0x1F                         ; 4 * 8 - 1
    dd 0x8000 + (gdt - start)
