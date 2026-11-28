; ============================================================
; loader.asm - 第二级（LBA 1..8, ORG 0x7E00, 8 扇区 = 4KB）
;
; P2 之后的职责：
;   1. 打开 A20（快端口 + 自检）
;   2. VBE 选模式，填 bootinfo 的 framebuffer 字段
;   3. 读 MBR 分区表（只读，用于 bootinfo）
;   4. 把内核镜像（LBA 50，192 扇区）读到 0x10000
;      把 UMDFS 镜像（LBA 512，256 扇区）读到 0x80000
;      把第三级 head（LBA 9，4 扇区）读到 0x9000
;   5. 建 GDT，进入 32 位保护模式，跳到 head
;
; 旧实现保留在 src/legacy/loader.asm 供审计对照。
; ============================================================
[BITS 16]
[ORG 0x7E00]

KERNEL_LBA      equ 50
KERNEL_SECTORS  equ 448
FS_LBA          equ 512
FS_SECTORS      equ 256
HEAD_LBA        equ 9
HEAD_SECTORS    equ 4
HEAD_SEG        equ 0x0900          ; 0x9000
BOOTINFO        equ 0x7000
KERNEL_SEG      equ 0x1000          ; 0x10000
FS_SEG          equ 0x8000          ; 0x80000

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    sti
    cld
    mov [drive_num], dl

    mov si, m_loader
    call serial_puts

    call disk_init
    call a20_enable
    call vbe_init
    mov si, m_vbe
    call serial_puts

    ; 注意顺序：UMDFS 镜像（128KB）落在 0x80000..0x9FFFF，会覆盖 EBDA
    ;（VBox/SeaBIOS 都把 bios_dsk 磁盘几何放在 0x9F000 起的 EBDA 里）。
    ; 所以所有 INT13 读盘必须在 load_fs 之前完成，否则后续读盘会拿到
    ; 被覆盖成 FS 数据的几何 → "LBA out of range" / "parameters out of range"。
    call load_mbr
    call load_e820
    call load_kernel
    call load_head
    call load_fs                 ; 必须最后：会踩掉 EBDA
    call fill_bootinfo

    mov si, m_ok
    call serial_puts
    call enter_pm

.hang:
    cli
    hlt
    jmp .hang

; ---------------- 几何参数 ----------------
; 软盘 / El Torito 1.44MB 仿真固定 18 扇区/道、2 头、80 柱；
; 硬盘用 INT13 AH=08 读 BIOS 几何（CHS 回退时用），失败才用 18/2 兜底。
disk_init:
    pusha
    cmp byte [drive_num], 0x80
    jae .hdd
    mov byte [spt], 18
    mov byte [heads], 2
    jmp .show
.hdd:
    mov byte [want_dpt], 1
    mov ah, 0x08
    mov dl, [drive_num]
    int 0x13
    jc .def
    and cl, 0x3F
    jz .def
    mov [spt], cl
    inc dh
    jz .def
    mov [heads], dh
    jmp .show
.def:
    mov byte [spt], 18
    mov byte [heads], 2
.show:
    mov si, m_geo
    call serial_puts
    mov al, [drive_num]
    call serial_hex8
    mov si, m_geospt
    call serial_puts
    mov al, [spt]
    call serial_hex8
    mov si, m_geoheads
    call serial_puts
    mov al, [heads]
    call serial_hex8
    mov si, m_crlf
    call serial_puts
    cmp byte [want_dpt], 0
    je .done
    call dump_dpt
.done:
    popa
    ret

; EDD AH=48：打印 BIOS 视角的总扇区数与几何，用来核对 LBA 范围
;（VBox 日志里的 "0x8000 sectors"/LCHS=2/255/63 就是这里读到的同一份数据）
dump_dpt:
    pusha
    mov word [dpt], 0x1A
    mov ah, 0x48
    mov si, dpt
    mov dl, [drive_num]
    int 0x13
    jc .done
    mov si, m_dptsect
    call serial_puts
    mov eax, [dpt+0x10]
    call serial_hex32
    mov si, m_dbg_chs
    call serial_puts
    mov eax, [dpt+4]
    call serial_hex32
    mov si, m_dbg_slash
    call serial_puts
    mov eax, [dpt+8]
    call serial_hex32
    mov si, m_dbg_slash
    call serial_puts
    mov eax, [dpt+12]
    call serial_hex32
    mov si, m_crlf
    call serial_puts
    ; EBDA 段（BDA 0x040E）：bios_dsk 就住在这里，FS 镜像 0x80000..0x9FFFF
    ; 会盖掉它，所以 load_fs 必须放在所有 INT13 之后（见 start 处的注释）
    mov si, m_ebda
    call serial_puts
    mov ax, [0x040E]
    call serial_hex16
    mov si, m_crlf
    call serial_puts
.done:
    popa
    ret

; ---------------- A20 ----------------
; 说明：旧实现比较 0x500 与 0x510，这两个地址都在 1MB 以下，A20 关掉时也不会别名，
; 于是永远"检测到已开"，从不真正开 A20。VirtualBox 的 BIOS 交棒时 A20 是关的，
; 内核堆 0x100000 会别名到 0x000000，写堆就把 0x1000 起的页表踩烂 → 三重故障。
; 正确做法：写 0000:0500，读 FFFF:0510（线性 0x100500），不等才说明 A20 已开。
; 返回 CF=1 表示已开；会破坏 CL。
a20_test:
    push ax
    push bx
    push ds
    push es
    xor ax, ax
    mov ds, ax
    mov ax, 0xFFFF
    mov es, ax
    mov al, [0x0500]
    mov bl, [es:0x0510]
    mov byte [0x0500], 0x00
    mov byte [es:0x0510], 0xFF
    mov cl, [0x0500]
    cmp cl, 0xFF
    mov [es:0x0510], bl             ; 恢复（A20 关时这两条都落到 0x500）
    mov [0x0500], al
    pop es
    pop ds
    pop bx
    pop ax
    je .off
    stc
    ret
.off:
    clc
    ret

a20_enable:
    pusha
    call a20_test
    jc .already
    ; 1) 快速 A20：PS/2 系统控制端口 A（bit1），bit0 保持 0（不复位）
    in al, 0x92
    or al, 0x02
    and al, 0xFE
    out 0x92, al
    call a20_test
    jc .fast
    ; 2) 键盘控制器 8042：读输出端口 -> 置 bit1 -> 写回
    call kbc_a20
    call a20_test
    jc .kbc
    mov si, m_a20_fail
    call serial_puts
    jmp .done
.fast:
    mov si, m_a20_fast
    call serial_puts
    jmp .done
.kbc:
    mov si, m_a20_kbc
    call serial_puts
    jmp .done
.already:
    mov si, m_a20_on
    call serial_puts
.done:
    popa
    ret

; 用 8042 打开 A20（端口 0x92 无效时的兜底）；轮询带超时，不会挂死
kbc_a20:
    pusha
    mov cx, 0xFFFF
    call kbc_wait_in
    mov al, 0xAD                    ; 关键盘
    out 0x64, al
    mov cx, 0xFFFF
    call kbc_wait_in
    mov al, 0xD0                    ; 读输出端口
    out 0x64, al
    mov cx, 0xFFFF
    call kbc_wait_out
    jc .done
    in al, 0x60
    or al, 0x02
    mov ah, al
    mov cx, 0xFFFF
    call kbc_wait_in
    mov al, 0xD1                    ; 写输出端口
    out 0x64, al
    mov cx, 0xFFFF
    call kbc_wait_in
    mov al, ah
    out 0x60, al
    mov cx, 0xFFFF
    call kbc_wait_in
    mov al, 0xAE                    ; 开键盘
    out 0x64, al
.done:
    popa
    ret

kbc_wait_in:                        ; 等输入缓冲空（CX = 超时）
    push ax
.loop:
    in al, 0x64
    test al, 0x02
    jz .ok
    loop .loop
.ok:
    pop ax
    ret

kbc_wait_out:                       ; 等输出缓冲满，CF=1 超时
    push ax
.loop:
    in al, 0x64
    test al, 0x01
    jnz .ok
    loop .loop
    pop ax
    stc
    ret
.ok:
    pop ax
    clc
    ret

; ---------------- VBE ----------------
vbe_init:
    pusha
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov dword [vbe_block], 'VBE2'
    mov ax, 0x4F00
    mov di, vbe_block
    int 0x10
    cmp ax, 0x004F
    jne .fail
    mov eax, [vbe_block]
    cmp eax, 'VESA'
    je .sig_ok
    cmp eax, 'VBE2'
    jne .fail
.sig_ok:

    les si, [vbe_block+0x0E]
    mov word [best_mode], 0xFFFF
.scan:
    mov ax, [es:si]
    cmp ax, 0xFFFF
    je .scan_end
    mov [cur_mode], ax
    push es
    push si
    mov cx, ax
    mov ax, 0x4F01
    mov di, mode_block
    int 0x10
    pop si
    pop es
    cmp ax, 0x004F
    jne .next
    mov dx, [mode_block]
    and dx, 0x0090
    cmp dx, 0x0090
    jne .next

    cmp byte [mode_block+0x19], 32
    jne .next
    cmp word [mode_block+0x12], 800
    jne .try768
    cmp word [mode_block+0x14], 600
    jne .try768
    mov ax, [cur_mode]
    mov [best600], ax
    jmp .next
.try768:
    cmp word [mode_block+0x12], 1024
    jne .fallback
    cmp word [mode_block+0x14], 768
    jne .fallback
    cmp word [best768], 0xFFFF
    jne .next
    mov ax, [cur_mode]
    mov [best768], ax
    jmp .next
.fallback:
    cmp word [best_mode], 0xFFFF
    jne .next
    mov ax, [cur_mode]
    mov [best_mode], ax
.next:
    add si, 2
    jmp .scan
.scan_end:
    mov ax, [best600]
    cmp ax, 0xFFFF
    jne .use_mode
    mov ax, [best768]
    cmp ax, 0xFFFF
    jne .use_mode
    mov ax, [best_mode]
    cmp ax, 0xFFFF
    je .fail
.use_mode:
    mov cx, ax
    mov [cur_mode], cx
    mov ax, 0x4F01
    mov di, mode_block
    int 0x10
    cmp ax, 0x004F
    jne .fail
.take:
    mov bx, [cur_mode]
    or bx, 0x4000
    mov ax, 0x4F02
    int 0x10
    cmp ax, 0x004F
    jne .fail

    mov eax, [mode_block+0x28]
    mov [BOOTINFO], eax
    mov dword [BOOTINFO+4], 0
    movzx eax, word [mode_block+0x10]
    movzx ebx, word [mode_block+0x14]
    mul ebx
    mov [BOOTINFO+8], eax
    mov dword [BOOTINFO+12], 0
    movzx eax, word [mode_block+0x12]
    mov [BOOTINFO+16], eax
    movzx eax, word [mode_block+0x14]
    mov [BOOTINFO+20], eax
    movzx eax, word [mode_block+0x10]
    shr eax, 2
    mov [BOOTINFO+24], eax
    movzx eax, byte [mode_block+0x19]
    mov [BOOTINFO+28], eax
    popa
    ret
.fail:
    inc word [vbe_retry]
    cmp word [vbe_retry], 5
    jae .give_up
    popa
    mov cx, 0x0000
    mov dx, 0xC350
    mov ax, 0x8600
    int 0x15
    mov si, m_vbe_retry
    call serial_puts
    jmp vbe_init
.give_up:
    mov si, m_vbe_fail
    call serial_puts
    cli
.h:
    hlt
    jmp .h

; ---------------- MBR 分区表（只读） ----------------
load_mbr:
    mov ax, 0
    mov cx, 1
    xor bx, bx
    mov dx, 0x0720
    call read_sectors_seg
    jc .done
    cmp word [0x73FE], 0xAA55
    jne .done
    mov si, 0x73BE
    mov bx, BOOTINFO+56
    mov di, BOOTINFO+72
    mov cx, 4
    xor dx, dx
.loop:
    cmp byte [si+4], 0
    je .next
    mov eax, [si+8]
    mov [bx], eax
    mov eax, [si+12]
    mov [di], eax
    inc dx
.next:
    add si, 16
    add bx, 4
    add di, 4
    loop .loop
    mov [BOOTINFO+52], dx
.done:
    ret

MEM_MAP   equ 0x7800
MAX_E820  equ 32

; ---------------- E820 物理内存图（P4 用） ----------------
load_e820:
    pusha
    push es
    xor ax, ax
    mov es, ax                     ; INT 15h 用 ES:DI 写条目，必须确保 ES=0
    mov dword [MEM_MAP], 0
    xor ebx, ebx
    mov di, MEM_MAP + 4
    mov bp, 0
.loop:
    cmp bp, MAX_E820
    jae .done
    mov eax, 0xE820
    mov edx, 0x534D4150             ; 'SMAP'
    mov ecx, 24
    mov dword [di + 20], 1          ; 条目属性，部分 BIOS 需要
    int 0x15
    jc .done
    cmp eax, 0x534D4150
    jne .done
    ; 跳过长度为 0 的条目
    mov eax, [di + 8]
    or eax, [di + 12]
    jz .next
    inc bp
    add di, 24
.next:
    test ebx, ebx
    jz .done
    jmp .loop
.done:
    mov [MEM_MAP], bp
    mov eax, MEM_MAP + 4           ; 条目从 +4 开始（前 4 字节是条目数）
    mov [BOOTINFO+100], eax
    movzx eax, bp
    mov [BOOTINFO+104], eax
    mov si, m_e820
    call serial_puts
    pop es
    popa
    ret

; ---------------- 读内核镜像（192 扇区，分两段不跨 64KB） ----------------
load_kernel:
    ; 448 sectors = 229376B, 4 chunks of <=64KB
    mov ax, KERNEL_LBA
    mov cx, 128
    xor bx, bx
    mov dx, KERNEL_SEG               ; 0x10000
    call read_sectors_seg
    jc disk_error

    mov ax, KERNEL_LBA + 128
    mov cx, 128
    xor bx, bx
    mov dx, KERNEL_SEG + 0x1000      ; 0x20000
    call read_sectors_seg
    jc disk_error

    mov ax, KERNEL_LBA + 256
    mov cx, 128
    xor bx, bx
    mov dx, KERNEL_SEG + 0x2000      ; 0x30000
    call read_sectors_seg
    jc disk_error

    mov ax, KERNEL_LBA + 384
    mov cx, KERNEL_SECTORS - 384     ; 64 sectors
    xor bx, bx
    mov dx, KERNEL_SEG + 0x3000      ; 0x40000
    call read_sectors_seg
    jc disk_error
    ret

; ---------------- 读文件系统镜像（256 扇区） ----------------
load_fs:
    mov ax, FS_LBA
    mov cx, 128
    xor bx, bx
    mov dx, FS_SEG
    call read_sectors_seg
    jc disk_error

    mov ax, FS_LBA + 128
    mov cx, 128
    xor bx, bx
    mov dx, FS_SEG + 0x1000          ; 0x90000
    call read_sectors_seg
    jc disk_error
    ret

; ---------------- 读 head ----------------
load_head:
    mov ax, HEAD_LBA
    mov cx, HEAD_SECTORS
    xor bx, bx
    mov dx, HEAD_SEG
    call read_sectors_seg
    jc disk_error
    ret

; ---------------- bootinfo 扩展字段 ----------------
fill_bootinfo:
    mov dword [BOOTINFO+32], 0x31444D55     ; "UMD1"
    mov dword [BOOTINFO+36], KERNEL_LBA
    mov dword [BOOTINFO+40], KERNEL_SECTORS
    mov dword [BOOTINFO+44], FS_LBA
    mov dword [BOOTINFO+48], FS_SECTORS
    mov dword [BOOTINFO+88], 0              ; 认证改为从 /config/auth 读取
    mov dword [BOOTINFO+92], 3
    mov dword [BOOTINFO+96], 0
    ; EFI 路径才会填 RSDP（+128/+132）；BIOS 路径必须显式清零，
    ; 否则 0x7000+128 附近的残留 RAM 会被内核误当成 RSDP 物理地址。
    mov dword [BOOTINFO+128], 0
    mov dword [BOOTINFO+132], 0
    ret

; ---------------- 读扇区：AX=LBA, CX=数量, DX=段, BX=偏移 ----------------
; VirtualBox 兼容性（7.0.18 实测）：
;   * 软盘 / El Torito 软盘仿真：VBox BIOS 只有 int13_diskette_function，
;     不支持 EDD AH=42 → DL<0x80 直接走 CHS（1.44MB 几何 18/2/80）；
;   * 硬盘：先探测 INT13 扩展（AH=41, BX=55AA），再 EDD AH=42；
;     失败后复位磁盘重试一次；仍失败才退回 CHS（INT13 AH=08 几何）；
;   * CHS 逐扇区读，3 次重试 + 控制器复位；柱面 8..9 位并入 CL。
;   * 失败时串口打印 LBA/计数/段/状态码，便于定位（VBox 下唯一调试手段）。
read_sectors_seg:
    mov [seg_tmp], dx
    pusha
    mov [rd_lba], ax
    mov [rd_cnt], cx
    mov [rd_off], bx
    cmp byte [drive_num], 0x80
    jb .chs
    mov ah, 0x41                   ; INT13 扩展存在？
    mov bx, 0x55AA
    mov dl, [drive_num]
    int 0x13
    jc .chs
    cmp bx, 0xAA55
    jne .chs
    test cl, 1                     ; bit0 = EDD 子集支持
    jz .chs
    mov ax, [rd_lba]
    mov [dap_lba], ax
    mov word [dap_lba+2], 0
    mov word [dap_lba+4], 0        ; LBA 高 32 位必须清零（VBox 会当成越界）
    mov word [dap_lba+6], 0
    mov ax, [rd_cnt]
    mov [dap_cnt], ax
    mov ax, [rd_off]
    mov [dap_off], ax
    mov ax, [seg_tmp]
    mov [dap_seg], ax
    mov bp, 2
.edd:
    mov si, dap
    mov dl, [drive_num]
    mov ah, 0x42
    int 0x13
    jnc .ok
    mov [rd_ah], ah
    mov ah, 0x00                   ; 复位后重试
    mov dl, [drive_num]
    int 0x13
    dec bp
    jnz .edd
    call dump_edd_fail
.chs:
    mov ax, [rd_lba]
    mov cx, [rd_cnt]
    mov bx, [rd_off]
    call read_chs
    jc .fail
.ok:
    popa
    clc
    ret
.fail:
    popa
    stc
    ret

; ---------------- CHS 读（多扇区 + 3 次重试 + 复位） ----------------
; 软盘 / El Torito 仿真每次 INT13 都要等 FDC 一圈（VBox 实测 ~0.2s/次），
; 所以按"道内剩余量 / 64KB DMA 边界 / 最多 16 扇区"切块批量读，
; 把 320+256 扇区的内核/FS 加载从 576 次 INT13 降到 ~40 次。
read_chs:
    pusha
    mov [ch_lba], ax
    mov [ch_cnt], cx
    mov [ch_off], bx
.next:
    cmp word [ch_cnt], 0
    je .ok
    mov ax, [ch_lba]
    xor dx, dx
    movzx bx, byte [spt]
    test bx, bx
    jnz .have_spt
    mov bx, 18
.have_spt:
    div bx                          ; AX = 磁道号, DX = 道内扇区号(0 基)
    mov [ch_track], ax
    mov [ch_rem], dl
    mov ax, [ch_track]
    xor dx, dx
    movzx bx, byte [heads]
    test bx, bx
    jnz .have_heads
    mov bx, 2
.have_heads:
    div bx                          ; AX = 柱面, DX = 磁头
    mov [ch_cyl], al
    shr ax, 8
    shl al, 6
    mov [ch_cylh], al               ; 柱面 bit8..9 -> CL bit6..7
    mov [ch_head], dl
    mov al, [ch_rem]
    inc al
    mov [ch_sec], al
    ; n = min(cnt, 道内剩余, 64KB 边界, 16)
    movzx ax, byte [spt]
    movzx dx, byte [ch_rem]
    sub ax, dx
    mov bx, [ch_cnt]
    cmp ax, bx
    jbe .n1
    mov ax, bx
.n1:
    mov dx, 0x10000
    sub dx, [ch_off]
    shr dx, 9
    cmp ax, dx
    jbe .n2
    mov ax, dx
.n2:
    cmp ax, 16
    jbe .n3
    mov ax, 16
.n3:
    test ax, ax
    jnz .n4
    mov ax, 1
.n4:
    mov [ch_n], ax
    mov bp, 3
.retry:
    mov bx, [ch_off]
    mov ax, [seg_tmp]
    mov es, ax
    mov ch, [ch_cyl]
    mov cl, [ch_sec]
    or cl, [ch_cylh]
    mov dh, [ch_head]
    mov dl, [drive_num]
    mov ax, [ch_n]
    mov ah, 0x02
    int 0x13
    jnc .done
    mov [rd_ah], ah
    mov ah, 0x00                    ; 复位控制器
    mov dl, [drive_num]
    int 0x13
    dec bp
    jnz .retry
    cmp word [ch_n], 1              ; 多扇区失败：退回单扇区再试一轮
    je .give_up
    mov word [ch_n], 1
    mov bp, 3
    jmp .retry
.give_up:
    call dump_chs_fail
    jmp .fail
.done:
    mov ax, [ch_n]
    add [ch_lba], ax
    mov dx, ax
    shl ax, 9
    add [ch_off], ax
    sub [ch_cnt], dx
    jmp .next
.ok:
    popa
    clc
    ret
.fail:
    popa
    stc
    ret

; ---------------- 读失败诊断（串口） ----------------
dump_edd_fail:
    pusha
    mov si, m_edd_fail
    call serial_puts
    mov ax, [rd_lba]
    call serial_hex16
    mov si, m_dbg_cnt
    call serial_puts
    mov ax, [rd_cnt]
    call serial_hex16
    mov si, m_dbg_ah
    call serial_puts
    mov al, [rd_ah]
    call serial_hex8
    mov si, m_dbg_seg
    call serial_puts
    mov ax, [seg_tmp]
    call serial_hex16
    mov si, m_crlf
    call serial_puts
    mov si, m_dbg_dap
    call serial_puts
    mov si, dap
    mov cx, 16
.daploop:
    mov al, [si]
    call serial_hex8
    inc si
    loop .daploop
    mov si, m_crlf
    call serial_puts
    popa
    ret

dump_chs_fail:
    pusha
    mov si, m_chs_fail
    call serial_puts
    mov ax, [ch_lba]
    call serial_hex16
    mov si, m_dbg_chs
    call serial_puts
    mov al, [ch_cyl]
    call serial_hex8
    mov si, m_dbg_slash
    call serial_puts
    mov al, [ch_head]
    call serial_hex8
    mov si, m_dbg_slash
    call serial_puts
    mov al, [ch_sec]
    call serial_hex8
    mov si, m_dbg_ah
    call serial_puts
    mov al, [rd_ah]
    call serial_hex8
    mov si, m_crlf
    call serial_puts
    popa
    ret

disk_error:
    mov si, m_disk
    call serial_puts
    cli
.h:
    hlt
    jmp .h

; ---------------- GDT 与保护模式 ----------------
enter_pm:
    cli
    lgdt [gdtr]
    mov eax, cr0
    or eax, 1
    mov cr0, eax
    jmp 0x08:pm32

[BITS 32]
pm32:
    mov ax, 0x18
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x90000
    jmp 0x08:0x9000             ; 进入第三级 head

[BITS 16]
gdt:
    dq 0
    ; 0x08: 32 位代码段
    dw 0xFFFF, 0x0000
    db 0x00, 0x9A, 0xCF, 0x00
    ; 0x10: 64 位代码段（L=1）
    dw 0xFFFF, 0x0000
    db 0x00, 0x9A, 0xAF, 0x00
    ; 0x18: 数据段
    dw 0xFFFF, 0x0000
    db 0x00, 0x92, 0xCF, 0x00
gdt_end:
gdtr:
    dw gdt_end - gdt - 1
    dd gdt

drive_num  db 0
spt        db 18
heads      db 2
seg_tmp    dw 0
rd_lba     dw 0
rd_cnt     dw 0
rd_off     dw 0
rd_ah      db 0
ch_lba     dw 0
ch_cnt     dw 0
ch_off     dw 0
ch_sec     db 0
ch_cyl     db 0
ch_cylh    db 0
ch_head    db 0
ch_track   dw 0
ch_rem     db 0
ch_n       dw 0
dpt        times 32 db 0
want_dpt   db 0
vbe_retry  dw 0
best_mode  dw 0xFFFF
best600    dw 0xFFFF
best768    dw 0xFFFF
cur_mode   dw 0
vbe_block  times 512 db 0
mode_block times 256 db 0

dap:
    db 0x10, 0
dap_cnt  dw 0
dap_off  dw 0
dap_seg  dw 0
dap_lba  dq 0

m_loader   db '[loader] ', 0
m_e820     db 'e820 ok', 0x0D, 0x0A, 0
m_vbe      db 'vbe ok, A20 ok', 0x0D, 0x0A, 0
m_ok       db 'images loaded, enter protected mode', 0x0D, 0x0A, 0
m_vbe_fail db 'VBE: no linear framebuffer', 0x0D, 0x0A, 0
m_vbe_retry db 'VBE retry', 0x0D, 0x0A, 0
m_a20_on   db 'A20 already on', 0x0D, 0x0A, 0
m_a20_fast db 'A20 on (port 92h)', 0x0D, 0x0A, 0
m_a20_kbc  db 'A20 on (8042)', 0x0D, 0x0A, 0
m_a20_fail db 'A20: enable failed', 0x0D, 0x0A, 0
m_disk     db 'disk read error', 0x0D, 0x0A, 0
m_geo      db 'disk dl=', 0
m_geospt   db ' spt=', 0
m_geoheads db ' heads=', 0
m_edd_fail db '[loader] EDD fail lba=', 0
m_chs_fail db '[loader] CHS fail lba=', 0
m_dbg_cnt  db ' cnt=', 0
m_dbg_ah   db ' ah=', 0
m_dbg_seg  db ' seg=', 0
m_dbg_chs  db ' c/h/s=', 0
m_dbg_dap  db ' dap=', 0
m_dptsect  db '[loader] dpt sectors=', 0
m_ebda     db '[loader] ebda=', 0
m_dbg_slash db '/', 0
m_crlf     db 0x0D, 0x0A, 0

%include "serial16.inc"
%include "hex16.inc"

times (8 * 512) - ($ - $$) db 0
