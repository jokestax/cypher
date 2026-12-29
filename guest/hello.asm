; Milestone 1 guest: 16-bit real mode, no BIOS, no OS.
; The VMM loads this flat binary at guest physical address 0x1000
; and starts the vCPU with CS=0, IP=0x1000.
;
; It writes a string, byte by byte, to I/O port 0x3f8 (COM1 data register).
; Each `out` causes a VM exit (KVM_EXIT_IO) that the VMM handles.
; Then `hlt` causes KVM_EXIT_HLT and the VMM stops.

bits 16
org 0x1000

start:
    mov si, msg         ; DS:SI -> string (DS = 0, set by the VMM)
    mov dx, 0x3f8       ; COM1

.next:
    lodsb               ; al = [ds:si], si++
    test al, al
    jz .done
    out dx, al          ; -> VM exit, VMM prints the byte
    jmp .next

.done:
    hlt                 ; -> KVM_EXIT_HLT
    jmp .done

msg: db "Hello from the guest, via port 0x3f8!", 10, 0
