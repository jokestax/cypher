; Same output as hello.asm, but one `rep outsb` instead of a loop of `out`s.
bits 16
org 0x1000

start:
    mov si, msg
    mov dx, 0x3f8
    mov cx, msg_len
    rep outsb           ; one instruction, many bytes
    hlt

msg: db "Hello from the guest, via rep outsb!", 10
msg_len equ $ - msg
