; hello.asm - 16-bit real-mode guest for the toy VMM
; Build: nasm -f bin hello.asm -o hello.bin
bits 16
org 0x1000                  ; VMM loads us at guest physical 0x1000

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x8000

    ; ---- part 1: hello over COM1 ----
    mov dx, 0x3f8
    mov si, msg
.print:
    lodsb
    test al, al
    jz .bench
    out dx, al              ; -> KVM_EXIT_IO (0x3f8)
    jmp .print

    ; ---- part 2: exit-cost benchmark ----
.bench:
    mov ecx, 100000
    mov al, 0x42
.spin:
    out 0x80, al            ; -> KVM_EXIT_IO (0x80), no work
    dec ecx
    jnz .spin

    ; ---- part 3: done ----
    mov si, bye
    mov dx, 0x3f8
.print2:
    lodsb
    test al, al
    jz .halt
    out dx, al
    jmp .print2

.halt:
    hlt                     ; -> KVM_EXIT_HLT
    jmp .halt

msg: db "Hello from hello.asm, running in real mode!", 10, 0
bye: db "Benchmark done, halting.", 10, 0
