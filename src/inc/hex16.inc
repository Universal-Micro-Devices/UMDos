; ============================================================
; hex16.inc - 16 位串口十六进制输出（只有 loader 用，boot 扇区装不下）
;   提供 serial_nib / serial_hex8 / serial_hex16
;   依赖 serial16.inc 里的 serial_putc
;   serial_hex16 会破坏 CX
; ============================================================

; AL = 低 4 位 -> 一个十六进制字符
serial_nib:
    and al, 0x0F
    cmp al, 10
    jb .dig
    add al, 'a' - 10
    jmp .out
.dig:
    add al, '0'
.out:
    call serial_putc
    ret

; AL = 两位十六进制
serial_hex8:
    push ax
    push cx
    mov ah, al
    mov cl, 4
    shr al, cl
    call serial_nib
    mov al, ah
    call serial_nib
    pop cx
    pop ax
    ret

; AX = 四位十六进制
serial_hex16:
    push ax
    mov al, ah
    call serial_hex8
    pop ax
    jmp serial_hex8

; EAX = 八位十六进制
serial_hex32:
    push eax
    shr eax, 16
    call serial_hex16
    pop eax
    jmp serial_hex16
