; ipl.asm - boot sector (IPL) of the PC-98 test floppy (1.25 MB 2HD, 1024-byte sectors).
;
; Assemble with yasm (16-bit flat binary), the values below are passed by tools/mktestdisk.py:
;   yasm -f bin -DPROG_LBA=<n> -DPROG_SECTORS=<n> -o ipl.bin ipl.asm
;   yasm -f bin -DNOBOOT -o ipl.bin ipl.asm          (IPL for a non-bootable data disk)
;
; Boot process (np21w built-in BIOS, bios/bios1b.c boot_fd1()): the BIOS reads the first 1024 bytes
; of cylinder 0 / head 0 / sector 1 (N=3, MFM) to 1FC0:0000 and jumps there with CS=1FC0h, IP=0.
; The boot device (DA/UA, 90h + drive for a 1 MB floppy) is stored at 0000:0584 (DISK_BOOT).
;
; This IPL reads PROG_SECTORS sectors starting at logical sector PROG_LBA (the contiguous file
; PC98TEST.COM on the FAT12 file system of the disk) with INT 1Bh to physical address 20000h and
; starts it like a DOS .COM program: CS=DS=ES=SS=1FF0h, IP=0100h, SP=FFFEh, AX=9898h (boot magic, a
; value that DOS never passes in AX), so the same binary also runs as a .COM file under DOS.

bits 16
cpu 8086
org 0

LOAD_SEG    equ 1FF0h           ; .COM segment: 1FF0:0100 = physical 20000h
SECTOR_SIZE equ 1024
SPT         equ 8               ; sectors per track
BOOT_MAGIC  equ 9898h
DISK_BOOT   equ 0584h           ; BIOS work area: DA/UA of the boot device

; ---------------------------------------------------------------------------------------------
; Header: jump + OEM name + BIOS parameter block of the NEC 1.25 MB format, so DOS can read the
; FAT12 file system on this disk. mktestdisk.py checks that these values match its layout.
; ---------------------------------------------------------------------------------------------
            jmp     short start
            nop
            db      "PC98TEST"          ; 03h OEM name
bpb:        dw      SECTOR_SIZE         ; 0Bh bytes per sector
            db      1                   ; 0Dh sectors per cluster
            dw      1                   ; 0Eh reserved sectors (this IPL)
            db      2                   ; 10h number of FATs
            dw      192                 ; 11h root directory entries
            dw      1232                ; 13h total sectors (77 x 2 x 8)
            db      0FEh                ; 15h media descriptor (1.25 MB 2HD)
            dw      2                   ; 16h sectors per FAT
            dw      SPT                 ; 18h sectors per track
            dw      2                   ; 1Ah heads
            dd      0                   ; 1Ch hidden sectors
            dd      0                   ; 20h total sectors (32-bit, unused)
            db      0                   ; 24h drive number
            db      0                   ; 25h reserved
            db      29h                 ; 26h extended boot signature
            dd      19981224h           ; 27h volume serial number
            db      "PC98 TEST  "       ; 2Bh volume label
            db      "FAT12   "          ; 36h file system type

start:
            cli
            mov     ax, 1000h           ; private stack below the IPL (1000:F000 = 1F000h)
            mov     ss, ax
            mov     sp, 0F000h
            sti
            cld
            push    cs
            pop     ds

%ifdef NOBOOT
            mov     si, msg_noboot
            call    print
            jmp     halt
%else
            mov     si, msg_loading
            call    print

            xor     ax, ax
            mov     es, ax
            mov     al, [es:DISK_BOOT]
            mov     [daua], al

.next:      cmp     word [count], 0
            je      .done
            mov     byte [retries], 4
.retry:     ; logical sector -> cylinder / head / sector
            mov     ax, [lba]
            xor     dx, dx
            mov     bx, SPT
            div     bx                  ; AX = track (cyl * 2 + head), DX = sector index 0..7
            inc     dl
            mov     cl, al
            shr     cl, 1               ; CL = cylinder
            mov     dh, al
            and     dh, 1               ; DH = head
                                        ; DL = sector number (1-based)
            mov     ch, 3               ; CH = sector length code N (3 = 1024 bytes)
            mov     bx, SECTOR_SIZE     ; BX = bytes to read
            mov     es, [dest]
            xor     bp, bp              ; ES:BP = buffer (1 KB never crosses a 64 KB DMA boundary)
            mov     al, [daua]          ; AL = DA/UA
            mov     ah, 56h             ; READ DATA, MFM, with seek
            int     1Bh
            jnc     .ok
            mov     al, [daua]          ; error: recalibrate and retry
            mov     ah, 07h
            int     1Bh
            dec     byte [retries]
            jnz     .retry
            mov     si, msg_error
            call    print
            jmp     halt

.ok:        inc     word [lba]
            add     word [dest], SECTOR_SIZE / 16
            dec     word [count]
            mov     al, '.'             ; progress indicator
            call    putc
            jmp     .next

.done:      mov     ax, LOAD_SEG
            cli
            mov     ss, ax
            mov     sp, 0FFFEh
            sti
            mov     ds, ax
            mov     es, ax
            mov     ax, BOOT_MAGIC
            jmp     LOAD_SEG:0100h
%endif

halt:       sti
            hlt
            jmp     halt

; Print the zero-terminated string DS:SI to text VRAM at the current position.
print:      lodsb
            or      al, al
            jz      .ret
            call    putc
            jmp     print
.ret:       ret

; Write character AL to text VRAM (A000:pos, attribute A200:pos = white) and advance.
putc:       push    es
            push    di
            push    ax
            mov     di, 0A000h
            mov     es, di
            mov     di, [pos]
            xor     ah, ah
            stosw
            mov     word [es:di + 2000h - 2], 00E1h
            mov     [pos], di
            pop     ax
            pop     di
            pop     es
            ret

pos:        dw      0
%ifdef NOBOOT
msg_noboot: db      "This is a data disk (FAT12), not a boot disk. Insert a system disk and reset.", 0
%else
msg_loading: db     "PC-98 test disk: loading ", 0
msg_error:  db      " DISK READ ERROR - system halted.", 0
daua:       db      0
retries:    db      0
lba:        dw      PROG_LBA
count:      dw      PROG_SECTORS
dest:       dw      LOAD_SEG + 10h      ; segment of physical 20000h
%endif

            times   SECTOR_SIZE - ($ - $$) db 0
