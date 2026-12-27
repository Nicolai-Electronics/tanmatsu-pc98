; pc98test.asm - interactive PC-98 hardware/emulator test program (PC98TEST.COM).
;
; Build: yasm -f bin -o PC98TEST.COM pc98test.asm      (done by tools/mktestdisk.py)
;
; The program runs in two ways:
;   - booted from the test floppy: ipl.asm loads it to 1FF0:0100 and starts it with AX = 9898h,
;   - as a normal DOS .COM program (e.g. under FreeDOS(98)): DOS never passes 9898h in AX.
; It only uses the PC-98 BIOS (INT 18h keyboard/CRT, INT 1Ch calendar) and direct hardware access,
; so it works with the built-in BIOS of np21w (no BIOS.ROM needed). 8086 instructions only.
;
; One dashboard screen (80x25 text on top of 640x400x16 graphics) shows:
;   row 0-5   machine info, sound board, text attributes/colours, font (kana), hidden attribute
;   row 6-9   frame counter (GDC VSYNC, port 60h bit 5), VSYNC per RTC second, emulation speed,
;             emulated time, idle polls per frame, CPU benchmark result (timed by the VSYNC
;             interrupt), VSYNC polling and interrupt status
;   row 10-12 keyboard: last key (INT 18h AH=00h), shift state (AH=02h), held keys and the raw
;             key state map (AH=04h groups 0-F)
;   row 13-14 help and status line
;   graphics  16 colour bars (palette 0-F, labels in row 18), a white 1-pixel frame around the
;             whole 640x400 screen and a white bar bouncing over a blue strip (smoothness/tearing)
; Keys: B beep, T beep tune, F FM tune, S SSG tune, G graphics mode (dashboard / fine patterns /
;       graphics off), V bar speed (1/2/4/8 px per frame), C CPU benchmark, Ctrl+Q quit/reboot.

bits 16
cpu 8086
org 100h

BOOT_MAGIC      equ 9898h

; text attributes (bit 0 = visible, 1 = blink, 2 = reverse, 3 = underline, 4 = vertical line,
; bits 5-7 = colour B/R/G)
A_BLUE          equ 21h
A_RED           equ 41h
A_MAGENTA       equ 61h
A_GREEN         equ 81h
A_CYAN          equ 0A1h
A_YELLOW        equ 0C1h
A_WHITE         equ 0E1h
A_BLINK         equ 02h
A_REVERSE       equ 04h
A_ULINE         equ 08h
A_VLINE         equ 10h
A_SECRET        equ 0E0h            ; white but not visible (bit 0 clear)

TVRAM_SEG       equ 0A000h          ; text codes; attributes at +2000h (segment A200h)

; graphics: moving bar inside the blue strip (pixel rows 304-398)
ZONE_Y0         equ 304
ZONE_H          equ 95
BAR_Y0          equ 308
BAR_H           equ 87
BAR_XMIN        equ 8               ; keeps the 4-byte update window inside bytes 1..78, away
BAR_XMAX        equ 600             ; from the frame pixels in bytes 0 and 79

VSYNC_TIMEOUT   equ 32              ; x 65536 polls without a VSYNC edge -> "not detected"
BENCH_FRAMES    equ 16
BENCH_LOOPS     equ 256             ; LOOP iterations per benchmark block
BLOCK_CYCLES    equ 8 * BENCH_LOOPS + 17    ; i286c cycles of one benchmark block (see cmd_bench)
BENCH_ISR_CYCLES equ 70             ; approximate cost of the VSYNC interrupt per frame
VSYNC_VECTOR    equ 0Ah             ; INT 0Ah = IRQ2 (CRT VSYNC) on the master PIC

; BIOS work area (segment 0)
BIOS_EXPMMSZ    equ 0401h           ; extended memory in 128 KB units
BIOS_FLAG1      equ 0501h           ; bit 7: 8 MHz system clock, bits 0-2: main memory size
BIOS_PRXCRT     equ 054Ch           ; bit 1: GRCG, bit 2: 16-colour board
BIOS_PRXDUPD    equ 054Dh           ; bit 6: EGC
BIOS_DISK_BOOT  equ 0584h           ; DA/UA of the boot device

; ---------------------------------------------------------------------------------------------
; macros
; ---------------------------------------------------------------------------------------------
%macro AT 2                         ; set the text position: row, column
            mov     ax, ((%2) << 8) | (%1)
            call    txt_at
%endmacro

%macro ATTR 1
            mov     byte [txt_attr], %1
%endmacro

%macro PRINT 1                      ; print a zero-terminated string
            mov     si, %1
            call    txt_puts
%endmacro

%macro FILL 7                       ; planes, byte x0, byte width, y0, height, even row, odd row
            mov     byte [f_planes], %1
            mov     word [f_x0], %2
            mov     word [f_w], %3
            mov     word [f_y0], %4
            mov     word [f_h], %5
            mov     byte [f_even], %6
            mov     byte [f_odd], %7
            call    fill_rect
%endmacro

%macro KEYNAME 1                    ; 5-character key name, padded with spaces
%strlen _len %1
            db      %1
            times   5 - _len db ' '
%endmacro

; =============================================================================================
; entry
; =============================================================================================
start:
            cld
            cmp     ax, BOOT_MAGIC
            jne     .dos
            mov     byte [boot_mode], 1
.dos:
            call    detect_machine
            call    sound_detect
            call    sound_init
            call    text_init
            call    gfx_init
            call    draw_static
            call    set_gmode

main_loop:
            call    wait_vsync
            add     word [frames], 1
            adc     word [frames + 2], 0
            cmp     byte [gfx_mode], 0
            jne     .no_bar
            call    bar_update
.no_bar:    call    seq_tick_all
            call    rtc_update
            call    kbd_poll
            call    draw_dynamic
            jmp     main_loop

; =============================================================================================
; machine detection
; =============================================================================================
detect_machine:
            push    es
            ; CPU: the 8086/V30 pushes the already decremented SP, the 286 and later the old one
            mov     word [cpu_name], str_8086
            push    sp
            pop     ax
            cmp     ax, sp
            jne     .cpu_done
            ; 286 vs 386+: in real mode the 286 keeps FLAGS bits 12-14 (IOPL/NT) at zero
            mov     word [cpu_name], str_286
            pushf
            pushf
            pop     ax
            or      ax, 7000h
            push    ax
            popf
            pushf
            pop     ax
            popf                            ; restore the original flags
            test    ax, 7000h
            jz      .cpu_done
            mov     word [cpu_name], str_386
.cpu_done:
            xor     ax, ax
            mov     es, ax
            ; PIT input clock: 1.9968 MHz on 8 MHz-family machines, 2.4576 MHz otherwise
            mov     word [pit_clock], 8000h         ; 2457600 = 258000h
            mov     word [pit_clock + 2], 0025h
            mov     word [pit_name], str_pit5
            test    byte [es:BIOS_FLAG1], 80h
            jz      .pit_done
            mov     word [pit_clock], 7800h         ; 1996800 = 1E7800h
            mov     word [pit_clock + 2], 001Eh
            mov     word [pit_name], str_pit8
.pit_done:
            mov     al, [es:BIOS_FLAG1]             ; main memory = (n + 1) * 128 KB
            and     ax, 7
            inc     ax
            mov     cl, 7
            shl     ax, cl
            mov     [mem_main], ax
            mov     al, [es:BIOS_EXPMMSZ]           ; extended memory in 128 KB units
            xor     ah, ah
            shl     ax, cl
            mov     [mem_ext], ax
            mov     al, [es:BIOS_PRXCRT]
            mov     [prxcrt], al
            mov     al, [es:BIOS_PRXDUPD]
            mov     [prxdupd], al
            mov     al, [es:BIOS_DISK_BOOT]
            mov     [boot_daua], al
            pop     es
            ret

; =============================================================================================
; text output (text VRAM A000:0000 codes, A200:0000 attributes, 80x25, 2 bytes per cell)
; =============================================================================================
text_init:
            mov     ah, 0Ah                 ; CRT mode: 80 columns, 25 lines, vertical-line attr
            mov     al, 00h
            int     18h
            mov     ah, 16h                 ; clear text VRAM: space, white
            mov     dx, 0E120h
            int     18h
            mov     ah, 0Ch                 ; text display on
            int     18h
            mov     ah, 12h                 ; cursor off
            int     18h
            ret

; AL = row, AH = column -> txt_pos
txt_at:
            push    ax
            push    bx
            mov     bl, ah
            xor     bh, bh
            mov     ah, 80
            mul     ah                      ; AX = row * 80
            add     ax, bx
            shl     ax, 1
            mov     [txt_pos], ax
            pop     bx
            pop     ax
            ret

; AL = character, written with txt_attr at txt_pos; advances one cell
txt_putc:
            push    es
            push    di
            push    ax
            mov     di, TVRAM_SEG
            mov     es, di
            mov     di, [txt_pos]
            xor     ah, ah
            mov     [es:di], ax             ; ANK code (high byte 0)
            mov     al, [txt_attr]
            mov     [es:di + 2000h], ax     ; attribute
            add     word [txt_pos], 2
            pop     ax
            pop     di
            pop     es
            ret

; DS:SI = zero-terminated string
txt_puts:
            push    ax
            push    si
.next:      lodsb
            or      al, al
            jz      .done
            call    txt_putc
            jmp     .next
.done:      pop     si
            pop     ax
            ret

; CL = number of spaces to write at txt_pos
txt_spaces:
            push    ax
            push    cx
            xor     ch, ch
            mov     al, ' '
.next:      jcxz    .done
            call    txt_putc
            dec     cx
            jmp     .next
.done:      pop     cx
            pop     ax
            ret

; AL = value, printed as two hex digits
txt_hex8:
            push    ax
            push    cx
            push    ax
            mov     cl, 4
            shr     al, cl
            call    .digit
            pop     ax
            and     al, 0Fh
            call    .digit
            pop     cx
            pop     ax
            ret
.digit:     add     al, '0'
            cmp     al, '9'
            jbe     .out
            add     al, 'A' - '0' - 10
.out:       jmp     txt_putc

; AL = value 0..99, printed as two decimal digits
txt_dec2:
            push    ax
            aam                             ; AH = AL / 10, AL = AL % 10
            xchg    al, ah
            add     al, '0'
            call    txt_putc
            mov     al, ah
            add     al, '0'
            call    txt_putc
            pop     ax
            ret

; AL = packed BCD value, printed as two digits
txt_bcd:
            push    ax
            push    cx
            push    ax
            mov     cl, 4
            shr     al, cl
            add     al, '0'
            call    txt_putc
            pop     ax
            and     al, 0Fh
            add     al, '0'
            call    txt_putc
            pop     cx
            pop     ax
            ret

; DX:AX = unsigned value, CL = minimum width, CH = padding character
txt_dec32:
            push    ax
            push    bx
            push    cx
            push    dx
            push    si
            push    di
            mov     di, numbuf_end
            mov     byte [di], 0
            push    cx
            mov     cx, 10
.digit:     call    udiv32                  ; DX:AX /= 10, BX = remainder
            add     bl, '0'
            dec     di
            mov     [di], bl
            mov     bx, ax
            or      bx, dx
            jnz     .digit
            pop     cx
.pad:       mov     ax, numbuf_end
            sub     ax, di
            cmp     al, cl
            jae     .print
            dec     di
            mov     [di], ch
            jmp     .pad
.print:     mov     si, di
            call    txt_puts
            pop     di
            pop     si
            pop     dx
            pop     cx
            pop     bx
            pop     ax
            ret

; AX = unsigned value, CL = width (padded with spaces)
txt_dec16:
            push    cx
            push    dx
            xor     dx, dx
            mov     ch, ' '
            call    txt_dec32
            pop     dx
            pop     cx
            ret

; AX = value x 100, printed as "iii.ff" (CL = width of the integer part)
txt_fixed2:
            push    ax
            push    bx
            push    cx
            push    dx
            xor     dx, dx
            mov     bx, 100
            div     bx                      ; AX = integer part, DX = hundredths
            call    txt_dec16
            mov     al, '.'
            call    txt_putc
            mov     al, dl
            call    txt_dec2
            pop     dx
            pop     cx
            pop     bx
            pop     ax
            ret

; DX:AX = seconds, printed as hh:mm:ss (hours modulo 100)
txt_hms:
            push    ax
            push    bx
            push    cx
            push    dx
            mov     cx, 3600
            call    udiv32                  ; DX:AX = hours, BX = seconds within the hour
            push    bx
            mov     cx, 100
            call    udiv32                  ; BX = hours % 100
            mov     al, bl
            call    txt_dec2
            mov     al, ':'
            call    txt_putc
            pop     ax                      ; seconds within the hour (< 3600)
            mov     bl, 60
            div     bl                      ; AL = minutes, AH = seconds
            call    txt_dec2
            mov     al, ':'
            call    txt_putc
            mov     al, ah
            call    txt_dec2
            pop     dx
            pop     cx
            pop     bx
            pop     ax
            ret

; SI = message for the status line (row 14, from column 23)
status_msg:
            push    ax
            push    cx
            AT      14, 23
            mov     cl, 57
            call    txt_spaces
            AT      14, 23
            ATTR    A_CYAN
            call    txt_puts
            pop     cx
            pop     ax
            ret

; =============================================================================================
; 32-bit arithmetic helpers
; =============================================================================================
; DX:AX = DX:AX / CX (unsigned), BX = remainder
udiv32:
            push    ax
            mov     ax, dx
            xor     dx, dx
            div     cx                      ; AX = high quotient, DX = high remainder
            mov     bx, ax
            pop     ax
            div     cx                      ; AX = low quotient, DX = remainder
            xchg    bx, dx                  ; DX = high quotient, BX = remainder
            ret

; DX:AX = DX:AX * CX (low 32 bits of the product)
mul32:
            push    bx
            push    si
            mov     bx, dx
            mul     cx                      ; DX:AX = low * CX
            mov     si, ax
            xchg    bx, dx                  ; BX = high word of low * CX, DX = original high
            mov     ax, dx
            mul     cx                      ; AX = low word of high * CX
            add     ax, bx
            mov     dx, ax
            mov     ax, si
            pop     si
            pop     bx
            ret

; =============================================================================================
; static screen content
; =============================================================================================
draw_static:
            AT      0, 0
            ATTR    A_YELLOW
            PRINT   str_title
            AT      0, 56
            ATTR    A_CYAN
            cmp     byte [boot_mode], 0
            je      .from_dos
            PRINT   str_boot_ipl
            mov     al, [boot_daua]
            call    txt_hex8
            mov     al, 'h'
            call    txt_putc
            mov     al, ']'
            call    txt_putc
            jmp     .machine
.from_dos:  PRINT   str_boot_dos

.machine:   ; row 1: CPU, memory, PIT clock, graphics hardware
            AT      1, 0
            ATTR    A_WHITE
            PRINT   str_cpu
            mov     si, [cpu_name]
            call    txt_puts
            PRINT   str_mem
            mov     ax, [mem_main]
            mov     cl, 1
            call    txt_dec16
            PRINT   str_kplus
            mov     ax, [mem_ext]
            call    txt_dec16
            PRINT   str_kext
            mov     si, [pit_name]
            call    txt_puts
            PRINT   str_grcg
            test    byte [prxcrt], 02h
            call    print_yesno
            PRINT   str_egc
            test    byte [prxdupd], 40h
            call    print_yesno
            PRINT   str_16col
            test    byte [prxcrt], 04h
            call    print_yesno

            ; row 2: sound board
            AT      2, 0
            PRINT   str_sound
            mov     si, str_snd_none
            cmp     byte [snd_type], 1
            jb      .snd
            mov     si, str_snd_26k
            je      .snd
            mov     si, str_snd_86
.snd:       call    txt_puts

            ; row 3: text colours and attributes
            AT      3, 0
            PRINT   str_attr
            mov     si, attr_demo
.attr:      lodsb                           ; attribute byte, 0 = end
            or      al, al
            jz      .attr_done
            mov     [txt_attr], al
            call    txt_puts
            ATTR    A_WHITE
            mov     al, ' '
            call    txt_putc
.skip:      lodsb                           ; skip to the end of the string
            or      al, al
            jnz     .skip
            jmp     .attr
.attr_done:
            ; row 4: half-width kana from the ANK font
            AT      4, 0
            ATTR    A_WHITE
            PRINT   str_font
            mov     al, 0A0h
.kana:      call    txt_putc
            inc     al
            cmp     al, 0E0h
            jb      .kana

            ; row 5: secret attribute
            AT      5, 0
            PRINT   str_secret
            ATTR    A_SECRET
            PRINT   str_secret_text
            ATTR    A_WHITE
            mov     al, ']'
            call    txt_putc

            ; rows 6-12: labels of the live values
            mov     si, labels
.label:     lodsw                           ; row, column (0FFFFh = end)
            cmp     ax, 0FFFFh
            je      .labels_done
            call    txt_at
            call    txt_puts
.lskip:     lodsb
            or      al, al
            jnz     .lskip
            jmp     .label
.labels_done:
            AT      8, 15
            ATTR    A_CYAN
            PRINT   str_bench_none

            ; rows 13-14: help
            AT      13, 0
            ATTR    A_GREEN
            PRINT   str_help
            AT      14, 0
            mov     si, str_quit_dos
            cmp     byte [boot_mode], 0
            je      .quit
            mov     si, str_quit_boot
.quit:      call    txt_puts
            mov     si, str_ready
            call    status_msg

            ; row 18: colour numbers under the colour bars
            ATTR    A_WHITE
            xor     bl, bl
.num:       mov     al, 5                   ; column = colour * 5 + 2 (middle of the bar)
            mul     bl
            add     al, 2
            mov     ah, al
            mov     al, 18
            call    txt_at
            mov     al, bl
            call    txt_hex8.digit          ; single hex digit
            inc     bl
            cmp     bl, 16
            jb      .num
            ret

; ZF clear -> "yes", ZF set -> "no"
print_yesno:
            push    si
            mov     si, str_yes
            jnz     .p
            mov     si, str_no
.p:         call    txt_puts
            pop     si
            ret

; =============================================================================================
; live values (called once per frame)
; =============================================================================================
draw_dynamic:
            ATTR    A_WHITE
            ; frame counter
            AT      6, 8
            mov     ax, [frames]
            mov     dx, [frames + 2]
            mov     cx, (' ' << 8) | 9
            call    txt_dec32
            ; VSYNC edges counted during the last full RTC second
            AT      6, 32
            mov     ax, [fps_last]
            mov     cl, 3
            call    txt_dec16
            ; average over the last (up to) 10 RTC seconds, and the speed relative to 56.42 Hz
            call    calc_avg                ; AX = average x 10
            push    ax
            AT      6, 45
            pop     ax
            push    ax
            xor     dx, dx
            mov     bx, 10
            div     bx
            mov     cl, 3
            call    txt_dec16
            mov     al, '.'
            call    txt_putc
            mov     al, dl
            add     al, '0'
            call    txt_putc
            AT      6, 58
            pop     ax
            mov     cx, 1000
            mul     cx
            add     ax, 2821                ; rounding (5642 / 2)
            adc     dx, 0
            mov     cx, 5642
            div     cx
            mov     cl, 4
            call    txt_dec16
            mov     al, '%'
            call    txt_putc
            ; RTC (INT 1Ch) time
            AT      6, 69
            mov     al, [rtc_buf + 3]
            call    txt_bcd
            mov     al, ':'
            call    txt_putc
            mov     al, [rtc_buf + 4]
            call    txt_bcd
            mov     al, ':'
            call    txt_putc
            mov     al, [rtc_buf + 5]
            call    txt_bcd
            ; emulated time = frames / 56.42
            AT      7, 30
            mov     ax, [frames]
            mov     dx, [frames + 2]
            mov     cx, 100
            call    mul32
            mov     cx, 5642
            call    udiv32
            call    txt_hms
            ; VSYNC polls while waiting for the next frame (idle time)
            AT      7, 58
            mov     ax, [idle_polls]
            mov     dx, [idle_polls + 2]
            mov     cx, (' ' << 8) | 8
            call    txt_dec32
            ; VSYNC status
            AT      9, 23
            mov     si, str_vsync_ok
            cmp     byte [no_vsync], 0
            je      .vs
            ATTR    A_RED | A_BLINK
            mov     si, str_vsync_bad
.vs:        call    txt_puts
            ; VSYNC interrupt status (set by the benchmark)
            AT      9, 60
            ATTR    A_WHITE
            mov     bl, [bench_irq]
            cmp     bl, 2
            jne     .irq
            ATTR    A_RED | A_BLINK
.irq:       xor     bh, bh
            shl     bx, 1
            mov     si, [irq_msgs + bx]
            call    txt_puts
            ATTR    A_WHITE

            ; last key
            AT      10, 16
            mov     ax, [last_key]
            mov     al, ah
            call    txt_hex8
            AT      10, 27
            mov     ax, [last_key]
            call    txt_hex8
            AT      10, 33
            mov     al, [last_key]
            cmp     al, 20h
            jb      .nochar
            cmp     al, 7Fh
            jb      .char
            cmp     al, 0A1h
            jb      .nochar
            cmp     al, 0DFh
            jbe     .char
.nochar:    mov     al, ' '
.char:      call    txt_putc
            AT      10, 38
            mov     ax, [key_count]
            mov     cl, 5
            call    txt_dec16
            ; shift state flags (yellow = active, blue = inactive)
            AT      10, 50
            mov     si, str_shift_names
            mov     bl, [shift_sts]
            mov     cx, 5
.flag:      mov     al, ' '
            call    txt_putc
            ATTR    A_BLUE
            test    bl, 1
            jz      .flag_off
            ATTR    A_YELLOW
.flag_off:  call    txt_puts
            ATTR    A_WHITE
.fskip:     lodsb
            or      al, al
            jnz     .fskip
            shr     bl, 1
            loop    .flag
            ATTR    A_WHITE

            ; held keys (from the key state map)
            AT      11, 6
            mov     cl, 74
            call    txt_spaces
            AT      11, 6
            xor     bx, bx                  ; key code 0..127
.held:      mov     si, bx
            mov     cl, 3
            shr     si, cl
            mov     al, [keymap + si]
            mov     cl, bl
            and     cl, 7
            shr     al, cl
            test    al, 1
            jz      .held_next
            cmp     word [txt_pos], (11 * 80 + 74) * 2
            jae     .held_done              ; row full
            call    print_keyname
            mov     al, ' '
            call    txt_putc
.held_next: inc     bx
            cmp     bx, 128
            jb      .held
.held_done:
            ; raw key state map, groups 0-F
            AT      12, 25
            xor     bx, bx
.map:       mov     al, [keymap + bx]
            call    txt_hex8
            mov     al, ' '
            call    txt_putc
            inc     bx
            cmp     bx, 16
            jb      .map
            ret

; BX = PC-98 key code -> print its name (or the hex code if it has none)
print_keyname:
            push    ax
            push    bx
            push    cx
            push    si
            mov     ax, bx
            mov     cx, 5
            mul     cx
            mov     si, ax
            add     si, key_names
            cmp     byte [si], ' '
            je      .hex
.chr:       lodsb
            cmp     al, ' '
            je      .done
            call    txt_putc
            loop    .chr
            jmp     .done
.hex:       mov     al, bl
            call    txt_hex8
            mov     al, 'h'
            call    txt_putc
.done:      pop     si
            pop     cx
            pop     bx
            pop     ax
            ret

; AX = average number of VSYNC edges per RTC second x 10 (0 = no complete second yet)
calc_avg:
            push    bx
            push    cx
            push    dx
            push    si
            mov     cl, [ring_count]
            xor     ch, ch
            xor     ax, ax
            jcxz    .done
            mov     bx, cx
            xor     dx, dx
            mov     si, ring
.sum:       add     ax, [si]
            adc     dx, 0
            add     si, 2
            loop    .sum
            mov     cx, 10
            call    mul32
            mov     cx, bx
            call    udiv32
.done:      pop     si
            pop     dx
            pop     cx
            pop     bx
            ret

; =============================================================================================
; VSYNC and RTC
; =============================================================================================
; Wait for the next rising edge of the GDC VSYNC flag (port 60h bit 5); the number of status
; polls is stored in idle_polls. Gives up after VSYNC_TIMEOUT * 65536 polls (sets no_vsync).
wait_vsync:
            push    ax
            push    bx
            push    cx
            xor     cx, cx
            xor     bx, bx
.in_vsync:  in      al, 60h                 ; still inside the previous VSYNC: wait for its end
            test    al, 20h
            jz      .display
            add     cx, 1
            adc     bx, 0
            cmp     bx, VSYNC_TIMEOUT
            jb      .in_vsync
            jmp     .timeout
.display:   in      al, 60h                 ; wait for the start of the next VSYNC
            test    al, 20h
            jnz     .edge
            add     cx, 1
            adc     bx, 0
            cmp     bx, VSYNC_TIMEOUT
            jb      .display
.timeout:   mov     byte [no_vsync], 1
            jmp     .store
.edge:      mov     byte [no_vsync], 0
.store:     mov     [idle_polls], cx
            mov     [idle_polls + 2], bx
            pop     cx
            pop     bx
            pop     ax
            ret

; Read the calendar (INT 1Ch AH=00h: BCD year, month/weekday, day, hour, minute, second) and count
; the VSYNC edges between changes of the seconds value.
rtc_update:
            push    ax
            push    bx
            push    dx
            push    es
            push    cs
            pop     es
            mov     bx, rtc_buf
            mov     ah, 00h
            int     1Ch
            pop     es
            mov     al, [rtc_buf + 5]
            cmp     al, [rtc_last_sec]
            je      .done
            mov     [rtc_last_sec], al
            mov     ax, [frames]
            mov     dx, ax
            sub     ax, [rtc_mark]          ; frames since the previous change
            mov     [rtc_mark], dx
            cmp     byte [rtc_valid], 2     ; skip two changes after a (re)start: the first one is
            jae     .store                  ; the 0FFh start value, the second ends a partial second
            inc     byte [rtc_valid]
            jmp     .done
.store:     mov     [fps_last], ax
            mov     bl, [ring_pos]
            xor     bh, bh
            shl     bx, 1
            mov     [ring + bx], ax
            inc     byte [ring_pos]
            cmp     byte [ring_pos], 10
            jb      .count
            mov     byte [ring_pos], 0
.count:     cmp     byte [ring_count], 10
            jae     .done
            inc     byte [ring_count]
.done:      pop     dx
            pop     bx
            pop     ax
            ret

; =============================================================================================
; keyboard
; =============================================================================================
kbd_poll:
            push    ax
            push    bx
.buffer:    mov     ah, 01h                 ; key buffer sense: BH = 1 when a key is waiting
            int     18h
            or      bh, bh
            jz      .state
            mov     ah, 00h                 ; read key data: AH = scan code, AL = character
            int     18h
            mov     [last_key], ax
            inc     word [key_count]
            call    handle_key
            jmp     .buffer
.state:     mov     ah, 02h                 ; shift key state
            int     18h
            mov     [shift_sts], al
            xor     bx, bx
.group:     push    bx
            mov     al, bl
            mov     ah, 04h                 ; key state of group AL (8 key codes per group)
            int     18h
            pop     bx
            mov     [keymap + bx], ah
            inc     bx
            cmp     bx, 16
            jb      .group
            pop     bx
            pop     ax
            ret

; AH = scan code of a pressed key -> run the command bound to it (table key_cmds)
handle_key:
            mov     si, key_cmds
.next:      mov     al, [si]
            cmp     al, 0FFh
            je      .none
            cmp     al, ah
            je      .found
            add     si, 3
            jmp     .next
.found:     jmp     word [si + 1]
.none:      ret

cmd_beep:
            mov     bx, 0
            mov     si, tune_beep
            call    seq_start
            mov     si, str_st_beep
            jmp     status_msg

cmd_beep_tune:
            mov     bx, 0
            mov     si, tune_twinkle
            call    seq_start
            mov     si, str_st_beeptune
            jmp     status_msg

cmd_fm:
            mov     bx, 1
            mov     si, str_st_fm
            jmp     start_board_tune

cmd_ssg:
            mov     bx, 2
            mov     si, str_st_ssg
            ; fall through

; BX = voice on the sound board, SI = status message
start_board_tune:
            cmp     byte [snd_type], 0
            jne     .play
            mov     si, str_st_nosound
            jmp     status_msg
.play:      push    si
            mov     si, tune_twinkle
            call    seq_start
            pop     si
            jmp     status_msg

cmd_gmode:
            inc     byte [gfx_mode]
            cmp     byte [gfx_mode], 3
            jb      .set
            mov     byte [gfx_mode], 0
.set:       call    set_gmode
            mov     bl, [gfx_mode]
            xor     bh, bh
            shl     bx, 1
            mov     si, [gmode_msgs + bx]
            jmp     status_msg

cmd_speed:
            mov     bl, [bar_speed_idx]
            inc     bl
            and     bl, 3
            mov     [bar_speed_idx], bl
            xor     bh, bh
            mov     al, [bar_speeds + bx]
            xor     ah, ah
            cmp     word [bar_v], 0         ; keep the direction
            jge     .pos
            neg     ax
.pos:       mov     [bar_v], ax
            mov     si, str_st_speed
            call    status_msg
            mov     al, [bar_speeds + bx]
            xor     ah, ah
            mov     cl, 1
            call    txt_dec16
            mov     si, str_st_speed2
            jmp     txt_puts

; CPU benchmark: count fixed-length blocks of code over BENCH_FRAMES frames, timed by the VSYNC
; interrupt (IRQ2 = INT 0Ah, a one-shot request re-armed by writing port 64h). The interrupt
; latches every VSYNC edge, so the timed loop needs no I/O (np21w adds the clock multiplier as wait
; cycles to each port access) and cannot miss the short VSYNC pulse. One block = mov cx,L (2) +
; (L - 1) x loop taken (8) + loop not taken (4) + add si,1 (3) + jc not taken (3) + cmp [mem],bx
; (6) + jb taken (7) = 8 L + 17 cycles in the i286c timing tables. The interrupt handler takes
; about BENCH_ISR_CYCLES per frame. All other interrupts are masked while measuring.
cmd_bench:
            mov     si, str_st_bench
            call    status_msg
            push    bp
            push    es
            cli
            xor     ax, ax
            mov     es, ax
            push    word [es:VSYNC_VECTOR * 4]       ; old INT 0Ah vector
            push    word [es:VSYNC_VECTOR * 4 + 2]
            mov     word [es:VSYNC_VECTOR * 4], bench_isr
            mov     [es:VSYNC_VECTOR * 4 + 2], cs
            in      al, 02h                 ; old master PIC mask
            push    ax
            mov     al, 0FBh                ; only IRQ2 (VSYNC) unmasked
            out     02h, al
            mov     word [vsync_irqs], 0
            out     64h, al                 ; arm the VSYNC interrupt
            sti
            ; The first interrupt may come from a stale request; the second one is surely a VSYNC
            ; edge. Wait for it, using polled VSYNC frames as the time-out.
            mov     bp, 4
.sync:      call    wait_vsync
            cmp     word [vsync_irqs], 2
            jae     .synced
            dec     bp
            jnz     .sync
            mov     byte [bench_irq], 2     ; no VSYNC interrupt
            jmp     .restore
.synced:    mov     bx, [vsync_irqs]
            inc     bx
.align:     cmp     [vsync_irqs], bx        ; start right after the next interrupt
            jb      .align
            add     bx, BENCH_FRAMES
            xor     si, si
            xor     di, di
.block:     mov     cx, BENCH_LOOPS
.loop:      loop    .loop
            add     si, 1
            jc      .carry
.next:      cmp     [vsync_irqs], bx
            jb      .block
            mov     byte [bench_irq], 1
            jmp     .restore
.carry:     inc     di                      ; once per 65536 blocks
            jmp     .next
.restore:   cli
            pop     ax
            out     02h, al
            pop     word [es:VSYNC_VECTOR * 4 + 2]
            pop     word [es:VSYNC_VECTOR * 4]
            sti
            pop     es
            pop     bp
            mov     ax, [vsync_irqs]        ; frames that passed while measuring
            add     [frames], ax
            adc     word [frames + 2], 0
            mov     byte [rtc_last_sec], 0FFh   ; restart the VSYNC-per-second measurement: a second
            mov     byte [rtc_valid], 0         ; change during the benchmark was seen late
            cmp     byte [bench_irq], 1
            je      .result
            AT      8, 15
            ATTR    A_RED
            PRINT   str_bench_noirq
            mov     si, str_st_benchfail
            jmp     status_msg
.result:    ; cycles per frame = blocks * BLOCK_CYCLES / BENCH_FRAMES + BENCH_ISR_CYCLES
            mov     [bench_blocks], si
            mov     [bench_blocks + 2], di
            mov     ax, si
            mov     dx, di
            mov     cx, BLOCK_CYCLES
            call    mul32
            mov     cx, BENCH_FRAMES
            call    udiv32
            add     ax, BENCH_ISR_CYCLES
            adc     dx, 0
            mov     [bench_cpf], ax
            mov     [bench_cpf + 2], dx
            ; MHz x 100 = cycles per frame * 56.42 / 10000 = cycles per frame * 25 / 4431
            mov     cx, 25
            call    mul32
            mov     cx, 4431
            call    udiv32
            mov     [bench_mhz], ax
            ; result line
            AT      8, 15
            mov     cl, 65
            call    txt_spaces
            AT      8, 15
            ATTR    A_WHITE
            mov     ax, [bench_blocks]
            mov     dx, [bench_blocks + 2]
            mov     cx, (' ' << 8) | 6
            call    txt_dec32
            PRINT   str_bench1
            mov     ax, [bench_cpf]
            mov     dx, [bench_cpf + 2]
            mov     cx, (' ' << 8) | 8
            call    txt_dec32
            PRINT   str_bench2
            mov     ax, [bench_mhz]
            mov     cl, 3
            call    txt_fixed2
            PRINT   str_bench3
            mov     si, str_st_benchdone
            jmp     status_msg

; VSYNC interrupt handler used by the benchmark
bench_isr:
            push    ax
            inc     word [cs:vsync_irqs]
            out     64h, al                 ; re-arm the one-shot VSYNC interrupt
            mov     al, 20h
            out     00h, al                 ; non-specific EOI to the master PIC
            pop     ax
            iret

; Ctrl+Q: back to DOS (restoring the screen) or, when booted, restart via the reset vector
cmd_quit:
            mov     ah, 02h
            int     18h
            test    al, 10h                 ; CTRL held?
            jz      .ret
            call    sound_off
            cmp     byte [boot_mode], 0
            jne     .reboot
            mov     ah, 41h                 ; graphics off
            int     18h
            xor     al, al                  ; back to 8-colour mode
            out     6Ah, al
            mov     ah, 16h                 ; clear text
            mov     dx, 0E120h
            int     18h
            mov     ah, 0Ch                 ; text on, cursor on
            int     18h
            mov     ah, 11h
            int     18h
            mov     dx, str_cls             ; let DOS clear the screen and home its cursor
            mov     ah, 09h
            int     21h
            mov     ax, 4C00h
            int     21h
.reboot:    jmp     0FFFFh:0000h
.ret:       ret

; =============================================================================================
; graphics (640x400, 4 planes: A800 = blue, B000 = red, B800 = green, E000 = intensity)
; =============================================================================================
gfx_init:
            mov     ah, 42h                 ; display area: 640x400, colour, bank 0
            mov     ch, 0C0h
            int     18h
            xor     al, al
            out     7Ch, al                 ; GRCG off
            out     0A4h, al                ; display bank 0
            out     0A6h, al                ; drawing bank 0
            test    byte [prxcrt], 04h      ; 16-colour (analog) board present?
            jz      .digital
            mov     al, 01h                 ; 16-colour mode
            out     6Ah, al
            mov     si, palette16
            xor     bl, bl
.pal:       mov     al, bl
            out     0A8h, al                ; palette number
            lodsb
            out     0AAh, al                ; green 0-15
            lodsb
            out     0ACh, al                ; red 0-15
            lodsb
            out     0AEh, al                ; blue 0-15
            inc     bl
            cmp     bl, 16
            jb      .pal
            ret
.digital:   mov     al, 37h                 ; standard 8-colour palette (colours 7/5, 3/1, 6/4, 2/0)
            out     0A8h, al
            mov     al, 15h
            out     0AAh, al
            mov     al, 26h
            out     0ACh, al
            mov     al, 04h
            out     0AEh, al
            ret

; apply gfx_mode: 0 = dashboard graphics + text, 1 = fine patterns without text, 2 = text only
set_gmode:
            mov     al, [gfx_mode]
            cmp     al, 1
            je      .patterns
            ja      .text_only
            call    gfx_clear
            call    draw_dashboard
            mov     ah, 40h                 ; graphics on
            int     18h
            mov     ah, 0Ch                 ; text on
            int     18h
            ret
.patterns:  call    gfx_clear
            call    draw_patterns
            mov     ah, 40h
            int     18h
            mov     ah, 0Dh                 ; text off
            int     18h
            ret
.text_only: mov     ah, 41h                 ; graphics off
            int     18h
            mov     ah, 0Ch
            int     18h
            ret

gfx_clear:
            push    es
            mov     si, plane_segs
            mov     dx, 4
.plane:     mov     es, [si]
            xor     di, di
            xor     ax, ax
            mov     cx, 16000               ; 640 x 400 / 8 / 2 words
            rep     stosw
            add     si, 2
            dec     dx
            jnz     .plane
            pop     es
            ret

; Fill a byte-aligned rectangle. Parameters in memory: f_planes (bit n = plane n), f_x0 / f_w
; (byte columns 0-79), f_y0 / f_h (pixel rows), f_even / f_odd (byte value for even/odd rows).
fill_rect:
            push    ax
            push    bx
            push    cx
            push    dx
            push    si
            push    di
            push    bp
            push    es
            xor     bx, bx                  ; plane number
.plane:     mov     al, [f_planes]
            mov     cl, bl
            shr     al, cl
            test    al, 1
            jz      .next_plane
            mov     si, bx
            shl     si, 1
            mov     es, [plane_segs + si]
            mov     ax, [f_y0]
            mov     dx, 80
            mul     dx
            add     ax, [f_x0]
            mov     di, ax
            mov     dx, [f_y0]              ; row number (for the even/odd pattern)
            mov     bp, [f_h]
.row:       mov     al, [f_even]
            test    dl, 1
            jz      .even
            mov     al, [f_odd]
.even:      mov     cx, [f_w]
            push    di
            rep     stosb
            pop     di
            add     di, 80
            inc     dx
            dec     bp
            jnz     .row
.next_plane:
            inc     bx
            cmp     bx, 4
            jb      .plane
            pop     es
            pop     bp
            pop     di
            pop     si
            pop     dx
            pop     cx
            pop     bx
            pop     ax
            ret

; Fill a byte-aligned rectangle with colour AL (f_x0, f_w, f_y0, f_h already set)
fill_color:
            push    ax
            mov     [f_planes], al
            mov     byte [f_even], 0FFh
            mov     byte [f_odd], 0FFh
            call    fill_rect
            not     al
            and     al, 0Fh
            mov     [f_planes], al
            mov     byte [f_even], 0
            mov     byte [f_odd], 0
            call    fill_rect
            pop     ax
            ret

; white 1-pixel frame around the whole 640x400 screen
draw_frame:
            push    es
            FILL    0Fh, 0, 80, 0, 1, 0FFh, 0FFh
            FILL    0Fh, 0, 80, 399, 1, 0FFh, 0FFh
            mov     si, plane_segs
            mov     dx, 4
.plane:     mov     es, [si]
            xor     di, di
            mov     cx, 400
.row:       or      byte [es:di], 80h       ; x = 0
            or      byte [es:di + 79], 01h  ; x = 639
            add     di, 80
            loop    .row
            add     si, 2
            dec     dx
            jnz     .plane
            pop     es
            ret

draw_dashboard:
            ; 16 colour bars (40 pixels wide) in pixel rows 240-287
            mov     word [f_w], 5
            mov     word [f_y0], 240
            mov     word [f_h], 48
            xor     bl, bl                  ; colour
.bar:       mov     al, 5
            mul     bl                      ; AX = colour * 5
            mov     [f_x0], ax
            mov     al, bl
            call    fill_color
            inc     bl
            cmp     bl, 16
            jb      .bar
            ; blue strip for the moving bar
            mov     word [f_x0], 0
            mov     word [f_w], 80
            mov     word [f_y0], ZONE_Y0
            mov     word [f_h], ZONE_H
            mov     al, 1
            call    fill_color
            call    draw_frame
            mov     ax, [bar_x]             ; draw the bar at its current position
            mov     cl, 3
            shr     ax, cl
            mov     [bar_byte], ax
            jmp     bar_draw

; fine test patterns for judging the scaler (text display is switched off in this mode)
draw_patterns:
            FILL    0Fh, 0, 40, 0, 200, 0AAh, 0AAh      ; vertical 1-pixel lines
            FILL    0Fh, 40, 40, 0, 200, 0FFh, 00h      ; horizontal 1-pixel lines
            FILL    0Fh, 0, 40, 200, 200, 0AAh, 55h     ; 1-pixel checkerboard
            FILL    01h, 40, 40, 200, 200, 0FFh, 0FFh   ; 8x8 grid: blue background ...
            FILL    0Eh, 40, 40, 200, 200, 80h, 80h     ; ... white vertical lines
            mov     cx, 25
            mov     bx, 200
.grid:      push    cx
            FILL    0Eh, 40, 40, bx, 1, 0FFh, 0FFh      ; ... white horizontal lines
            pop     cx
            add     bx, 8
            loop    .grid
            jmp     draw_frame

; Move the bar by bar_v pixels (bouncing between BAR_XMIN and BAR_XMAX) and redraw it.
bar_update:
            mov     ax, [bar_x]
            mov     cl, 3
            shr     ax, cl
            mov     [bar_byte], ax          ; byte column of the old position
            mov     ax, [bar_x]
            add     ax, [bar_v]
            cmp     ax, BAR_XMIN
            jge     .min_ok
            mov     ax, BAR_XMIN
            neg     word [bar_v]
.min_ok:    cmp     ax, BAR_XMAX
            jle     .max_ok
            mov     ax, BAR_XMAX
            neg     word [bar_v]
.max_ok:    mov     [bar_x], ax
            ; fall through

; Redraw the 16-pixel white bar at bar_x. The old bar started in byte bar_byte; the bar moves at
; most 8 pixels per frame, so a 4-byte window starting at min(old byte, new byte) covers both the
; old and the new position. Plane 0 (blue) stays set in the whole strip, planes 1-3 get the bar
; mask: white over blue.
bar_draw:
            push    es
            mov     ax, [bar_x]
            mov     bx, ax
            mov     cl, 3
            shr     bx, cl                  ; BX = new byte column
            and     al, 7
            mov     cl, al                  ; CL = pixel shift inside the first byte
            mov     dx, bx                  ; DX = window start = min(old, new)
            cmp     dx, [bar_byte]
            jbe     .start
            mov     dx, [bar_byte]
.start:     mov     word [bar_pat], 0
            mov     word [bar_pat + 2], 0
            sub     bx, dx                  ; offset of the bar inside the window (0 or 1)
            mov     al, 0FFh
            shr     al, cl
            mov     [bar_pat + bx], al      ; left edge
            mov     byte [bar_pat + bx + 1], 0FFh
            mov     ax, 0FF00h
            shr     ax, cl
            mov     [bar_pat + bx + 2], al  ; right edge
            mov     di, BAR_Y0 * 80
            add     di, dx
            mov     bx, di
            mov     si, 2                   ; planes 1..3
.plane:     mov     es, [plane_segs + si]
            mov     di, bx
            mov     ax, [bar_pat]
            mov     dx, [bar_pat + 2]
            mov     cx, BAR_H
.row:       mov     [es:di], ax
            mov     [es:di + 2], dx
            add     di, 80
            loop    .row
            add     si, 2
            cmp     si, 8
            jb      .plane
            pop     es
            ret

; =============================================================================================
; sound: beeper (PIT counter 1 + port 37h), OPN/OPNA FM channel 1 and SSG channel A
; =============================================================================================
; snd_type: 0 = no board at 188h, 1 = YM2203 (PC-9801-26K), 2 = YM2608 (PC-9801-86)
sound_detect:
            mov     dx, 188h
            in      al, dx                  ; status register, FFh = nothing there
            cmp     al, 0FFh
            je      .done
            mov     byte [snd_type], 1
            mov     al, 0FFh                ; register FFh reads 01h on the YM2608 (ID)
            out     dx, al
            mov     dx, 18Ah
            in      al, dx
            cmp     al, 01h
            jne     .done
            mov     byte [snd_type], 2
.done:      ret

sound_init:
            cmp     byte [snd_type], 0
            je      .done
            mov     si, fm_patch
.next:      lodsb
            cmp     al, 0FFh
            je      .done
            mov     ah, [si]
            inc     si
            call    fm_write
            jmp     .next
.done:      ret

; AL = register, AH = data (waits for the busy flag of the chip first)
fm_write:
            push    ax
            push    cx
            push    dx
            mov     dx, 188h
            mov     cx, 1000
            push    ax
.busy:      in      al, dx
            test    al, 80h
            loopnz  .busy
            pop     ax
            out     dx, al
            mov     dx, 18Ah
            mov     al, ah
            out     dx, al
            pop     dx
            pop     cx
            pop     ax
            ret

; voice dispatch: BX = voice (0 = beep, 1 = FM, 2 = SSG), AL = MIDI note (48..95)
voice_on:
            cmp     bx, 1
            jb      .beep
            je      .fm
            jmp     ssg_on
.beep:      jmp     beep_on
.fm:        jmp     fm_on

voice_off:
            cmp     bx, 1
            jb      .beep
            je      .fm
            jmp     ssg_off
.beep:      jmp     beep_off
.fm:        jmp     fm_off

beep_on:
            push    ax
            push    bx
            push    cx
            push    dx
            sub     al, 48
            xor     ah, ah
            shl     ax, 1
            mov     bx, ax
            mov     cx, [note_hz + bx]
            mov     ax, [pit_clock]
            mov     dx, [pit_clock + 2]
            div     cx                      ; AX = PIT count for the note frequency
            call    pit_beep_count
            mov     al, 06h                 ; port C bit 3 = 0: buzzer on
            out     37h, al
            pop     dx
            pop     cx
            pop     bx
            pop     ax
            ret

beep_off:
            push    ax
            mov     al, 07h                 ; port C bit 3 = 1: buzzer off
            out     37h, al
            pop     ax
            ret

; AX = count for PIT counter 1 (beeper), mode 3 (square wave)
pit_beep_count:
            push    ax
            push    dx
            push    ax
            mov     dx, 3FDFh
            mov     al, 76h                 ; counter 1, LSB then MSB, mode 3, binary
            out     dx, al
            mov     dx, 3FDBh
            pop     ax
            out     dx, al
            mov     al, ah
            out     dx, al
            pop     dx
            pop     ax
            ret

fm_on:
            cmp     byte [snd_type], 0
            je      .ret
            push    ax
            push    bx
            push    cx
            push    dx
            xor     ah, ah
            mov     cl, 12
            div     cl                      ; AL = octave + 1, AH = semitone
            dec     al                      ; block = octave (C4 = MIDI 60 = block 4)
            mov     bl, ah
            xor     bh, bh
            shl     bx, 1
            mov     dx, [fm_fnum + bx]
            mov     cl, 3
            shl     al, cl
            or      al, dh
            mov     ah, al
            mov     al, 0A4h                ; block / F-number high (must be written first)
            call    fm_write
            mov     ah, dl
            mov     al, 0A0h                ; F-number low
            call    fm_write
            mov     ax, 0028h               ; key off channel 1 (restart the envelope)
            call    fm_write
            mov     ax, 0F028h              ; key on: all four operators of channel 1
            call    fm_write
            pop     dx
            pop     cx
            pop     bx
            pop     ax
.ret:       ret

fm_off:
            cmp     byte [snd_type], 0
            je      .ret
            push    ax
            mov     ax, 0028h
            call    fm_write
            pop     ax
.ret:       ret

ssg_on:
            cmp     byte [snd_type], 0
            je      .ret
            push    ax
            push    bx
            push    dx
            sub     al, 48
            xor     ah, ah
            shl     ax, 1
            mov     bx, ax
            mov     dx, [ssg_period + bx]
            mov     al, 00h                 ; channel A tone period, fine
            mov     ah, dl
            call    fm_write
            mov     al, 01h                 ; coarse
            mov     ah, dh
            call    fm_write
            mov     ax, 0C08h               ; channel A volume 12
            call    fm_write
            pop     dx
            pop     bx
            pop     ax
.ret:       ret

ssg_off:
            cmp     byte [snd_type], 0
            je      .ret
            push    ax
            mov     ax, 0008h               ; channel A volume 0
            call    fm_write
            pop     ax
.ret:       ret

; silence everything and restore the standard 2 kHz beep frequency
sound_off:
            push    ax
            push    bx
            push    cx
            push    dx
            xor     bx, bx
.voice:     mov     byte [seq_rem + bx], 0
            call    voice_off
            inc     bx
            cmp     bx, 3
            jb      .voice
            mov     ax, [pit_clock]
            mov     dx, [pit_clock + 2]
            mov     cx, 2000
            div     cx
            call    pit_beep_count
            pop     dx
            pop     cx
            pop     bx
            pop     ax
            ret

; ---- tune sequencer: one tune per voice, stepped once per frame ----
; BX = voice, SI = tune (pairs of MIDI note and duration in frames, note 0 = rest, 0FFh = end)
seq_start:
            call    voice_off
            mov     byte [seq_rem + bx], 1  ; fetch the first note on the next tick
            shl     bx, 1
            mov     [seq_ptr + bx], si
            shr     bx, 1
            ret

seq_tick_all:
            push    bx
            xor     bx, bx
.voice:     call    seq_tick
            inc     bx
            cmp     bx, 3
            jb      .voice
            pop     bx
            ret

; BX = voice
seq_tick:
            push    ax
            push    si
            cmp     byte [seq_rem + bx], 0
            je      .done                   ; idle
            dec     byte [seq_rem + bx]
            cmp     byte [seq_rem + bx], 2  ; the last two frames of a note are silent
            jne     .no_gap
            call    voice_off
.no_gap:    cmp     byte [seq_rem + bx], 0
            jne     .done
            shl     bx, 1
            mov     si, [seq_ptr + bx]
            lodsb                           ; note
            cmp     al, 0FFh
            je      .end
            mov     ah, al
            lodsb                           ; duration
            mov     [seq_ptr + bx], si
            shr     bx, 1
            mov     [seq_rem + bx], al
            mov     al, ah
            or      al, al
            jz      .done                   ; rest
            add     al, [voice_transpose + bx]
            call    voice_on
            jmp     .done
.end:       shr     bx, 1
            call    voice_off
.done:      pop     si
            pop     ax
            ret

; =============================================================================================
; data
; =============================================================================================
boot_mode:      db  0
boot_daua:      db  0
cpu_name:       dw  0
pit_name:       dw  0
pit_clock:      dd  0
mem_main:       dw  0
mem_ext:        dw  0
prxcrt:         db  0
prxdupd:        db  0
snd_type:       db  0

txt_pos:        dw  0
txt_attr:       db  A_WHITE
numbuf:         times 11 db 0
numbuf_end:     db  0

frames:         dd  0
idle_polls:     dd  0
no_vsync:       db  0
rtc_buf:        times 6 db 0
rtc_last_sec:   db  0FFh
rtc_valid:      db  0
rtc_mark:       dw  0
fps_last:       dw  0
ring:           times 10 dw 0
ring_pos:       db  0
ring_count:     db  0

last_key:       dw  0
key_count:      dw  0
shift_sts:      db  0
keymap:         times 16 db 0

bench_blocks:   dd  0
bench_cpf:      dd  0
bench_irq:      db  0               ; VSYNC interrupt: 0 = not tested, 1 = ok, 2 = not received
vsync_irqs:     dw  0               ; VSYNC interrupts counted by bench_isr
bench_mhz:      dw  0

gfx_mode:       db  0
bar_x:          dw  BAR_XMIN
bar_v:          dw  4
bar_byte:       dw  0
bar_pat:        times 4 db 0
bar_speed_idx:  db  2
bar_speeds:     db  1, 2, 4, 8

f_planes:       db  0
f_x0:           dw  0
f_w:            dw  0
f_y0:           dw  0
f_h:            dw  0
f_even:         db  0
f_odd:          db  0

plane_segs:     dw  0A800h, 0B000h, 0B800h, 0E000h

; key commands: PC-98 scan code, handler (0FFh = end)
key_cmds:       db  2Dh                 ; B
                dw  cmd_beep
                db  14h                 ; T
                dw  cmd_beep_tune
                db  20h                 ; F
                dw  cmd_fm
                db  1Eh                 ; S
                dw  cmd_ssg
                db  21h                 ; G
                dw  cmd_gmode
                db  2Ch                 ; V
                dw  cmd_speed
                db  2Bh                 ; C
                dw  cmd_bench
                db  10h                 ; Q (only with CTRL, checked by cmd_quit)
                dw  cmd_quit
                db  0FFh

; 16-colour palette: green, red, blue (0-15) for colours 0-F
; (bit 0 = blue, bit 1 = red, bit 2 = green, bit 3 = intensity)
palette16:      db  0,0,0,   0,0,10,  0,10,0,  0,10,10
                db  10,0,0,  10,0,10, 10,10,0, 10,10,10
                db  5,5,5,   0,0,15,  0,15,0,  0,15,15
                db  15,0,0,  15,0,15, 15,15,0, 15,15,15

seq_ptr:        dw  0, 0, 0
seq_rem:        db  0, 0, 0
voice_transpose: db 12, 0, 12           ; beep and SSG one octave higher than FM

; Tunes: MIDI note (C4 = 60), duration in frames (56.4 frames per second).
tune_beep:      db  83, 28, 0FFh        ; B6 (transposed): ~1976 Hz for half a second
tune_twinkle:   ; "Twinkle, Twinkle, Little Star" (traditional melody)
                db  60,14, 60,14, 67,14, 67,14, 69,14, 69,14, 67,28
                db  65,14, 65,14, 64,14, 64,14, 62,14, 62,14, 60,28
                db  0FFh

; FM F-numbers for C..B with block = octave (YM2203 at 3.9936 MHz, FM sample rate fM / 72; the
; YM2608 of the -86 board runs at 7.9872 MHz with rate fM / 144, so the values are the same):
; fnum = f * 72 * 2^20 / 3993600 / 2^(block - 1)
fm_fnum:        dw  618, 655, 694, 735, 779, 825, 874, 926, 981, 1040, 1102, 1167
; SSG tone periods for MIDI notes 48..95: TP = 1996800 / (16 * f)
ssg_period:     dw  954, 900, 850, 802, 757, 715, 675, 637, 601, 567, 535, 505
                dw  477, 450, 425, 401, 379, 357, 337, 318, 301, 284, 268, 253
                dw  239, 225, 212, 201, 189, 179, 169, 159, 150, 142, 134, 126
                dw  119, 113, 106, 100, 95, 89, 84, 80, 75, 71, 67, 63
; note frequencies in Hz for MIDI notes 48..95 (beeper: count = PIT clock / f)
note_hz:        dw  131, 139, 147, 156, 165, 175, 185, 196, 208, 220, 233, 247
                dw  262, 277, 294, 311, 330, 349, 370, 392, 415, 440, 466, 494
                dw  523, 554, 587, 622, 659, 698, 740, 784, 831, 880, 932, 988
                dw  1047, 1109, 1175, 1245, 1319, 1397, 1480, 1568, 1661, 1760, 1865, 1976

; FM channel 1 patch (2-operator FM, "electric piano"-like) and SSG setup: register, value
fm_patch:       db  30h,01h, 34h,01h, 38h,01h, 3Ch,01h  ; DT/MUL: all operators MUL=1
                db  40h,22h, 44h,7Fh, 48h,00h, 4Ch,7Fh  ; TL: OP1 modulator, OP2 carrier, OP3/4 off
                db  50h,1Fh, 54h,1Fh, 58h,1Fh, 5Ch,1Fh  ; KS/AR: fastest attack
                db  60h,08h, 64h,08h, 68h,05h, 6Ch,05h  ; DR
                db  70h,02h, 74h,02h, 78h,01h, 7Ch,01h  ; SR
                db  80h,37h, 84h,37h, 88h,27h, 8Ch,27h  ; SL/RR
                db  90h,00h, 94h,00h, 98h,00h, 9Ch,00h  ; SSG-EG off
                db  0B0h,14h                            ; feedback 2, algorithm 4 (OP1->OP2)
                db  0B4h,0C0h                           ; YM2608: output left + right
                db  28h,00h                             ; key off
                db  07h,0BEh        ; SSG mixer: tone A only; I/O port A in, B out (joystick)
                db  08h,00h         ; SSG channel A volume 0
                db  0FFh

; ---- strings ----
str_title:      db  "PC-98 TEST DISK 1.0 - np21w / Tanmatsu emulator check", 0
str_boot_ipl:   db  "[booted, DA/UA ", 0
str_boot_dos:   db  "[started from DOS]", 0
str_cpu:        db  "CPU:", 0
str_8086:       db  "8086/V30", 0
str_286:        db  "80286", 0
str_386:        db  "386+", 0
str_mem:        db  "  Mem:", 0
str_kplus:      db  "K+", 0
str_kext:       db  "K  PIT:", 0
str_pit5:       db  "2.4576MHz", 0
str_pit8:       db  "1.9968MHz", 0
str_grcg:       db  "  GRCG:", 0
str_egc:        db  " EGC:", 0
str_16col:      db  " 16col:", 0
str_yes:        db  "yes", 0
str_no:         db  "no", 0
str_sound:      db  "Sound: ", 0
str_snd_none:   db  "no OPN/OPNA at 188h (FM/SSG tests disabled)", 0
str_snd_26k:    db  "PC-9801-26K (YM2203 OPN) at 188h", 0
str_snd_86:     db  "PC-9801-86 (YM2608 OPNA) at 188h", 0
str_attr:       db  "Attr ", 0
attr_demo:      db  A_BLUE, "BLUE", 0, A_RED, "RED", 0, A_MAGENTA, "MAGENTA", 0
                db  A_GREEN, "GREEN", 0, A_CYAN, "CYAN", 0, A_YELLOW, "YELLOW", 0
                db  A_WHITE, "WHITE", 0, A_WHITE | A_REVERSE, "REVERSE", 0
                db  A_WHITE | A_BLINK, "BLINK", 0, A_WHITE | A_ULINE, "UNDERLINE", 0
                db  A_WHITE | A_VLINE, "VLINE", 0, 0
str_font:       db  "Font A0-DF: ", 0
str_secret:     db  "Secret attribute, must be invisible: [", 0
str_secret_text: db "SECRET", 0
labels:         db  6, 0, "Frames:", 0
                db  6, 18, "VSYNC/s(RTC):", 0
                db  6, 37, "avg10s:", 0
                db  6, 51, "speed:", 0
                db  6, 64, "RTC:", 0
                db  7, 0, "Emulated time (frames/56.42):", 0
                db  7, 40, "Idle polls/frame:", 0
                db  8, 0, "CPU bench [C]:", 0
                db  9, 0, "VSYNC (GDC 60h bit 5):", 0
                db  9, 38, "VSYNC IRQ2 (INT 0Ah):", 0
                db  10, 0, "Last key:  scan   h  ascii   h  '", 0
                db  10, 34, "'  #", 0
                db  10, 44, "Shift:", 0
                db  11, 0, "Held:", 0
                db  12, 0, "Key map (INT18h AH=04h):", 0
                dw  0FFFFh
str_bench_none: db  "not run yet (press C; measures 16 frames)", 0
str_bench1:     db  " blocks/16 frames ", 0
str_bench2:     db  " cycles/frame = ", 0
str_bench3:     db  " MHz (est.)", 0
str_vsync_ok:   db  "ok          ", 0
str_vsync_bad:  db  "NOT DETECTED", 0
irq_msgs:       dw  str_irq_untested, str_irq_ok, str_irq_bad
str_irq_untested: db "not tested (C)", 0
str_irq_ok:     db  "ok            ", 0
str_irq_bad:    db  "NOT RECEIVED  ", 0
str_bench_noirq: db "failed: no VSYNC interrupt (IRQ2) within 4 frames", 0
str_shift_names: db "SHIFT", 0, "CAPS", 0, "KANA", 0, "GRPH", 0, "CTRL", 0
str_help:       db  "[B]eep  [T]une(beep)  [F]M tune  [S]SG tune  [G]fx mode  [V] speed  [C]PU bench", 0
str_quit_dos:   db  "[Ctrl+Q] quit to DOS", 0
str_quit_boot:  db  "[Ctrl+Q] reboot", 0
str_ready:      db  "ready - press a key", 0
str_st_beep:    db  "beep: ~1976 Hz via PIT counter 1 (3FDBh) + port 37h", 0
str_st_beeptune: db "beep tune via PIT counter 1", 0
str_st_fm:      db  "FM tune: OPN channel 1, 2-operator FM (algorithm 4)", 0
str_st_ssg:     db  "SSG tune: PSG channel A", 0
str_st_nosound: db  "no sound board found at 188h", 0
str_st_speed:   db  "bar speed: ", 0
str_st_speed2:  db  " pixel(s) per frame", 0
str_st_bench:   db  "CPU benchmark running...", 0
str_st_benchdone: db "CPU benchmark done", 0
str_st_benchfail: db "CPU benchmark failed", 0
gmode_msgs:     dw  str_gm0, str_gm1, str_gm2
str_gm0:        db  "graphics: dashboard (colour bars, frame, moving bar)", 0
str_gm1:        db  "graphics: fine patterns, text off", 0
str_gm2:        db  "graphics: off (text only)", 0
str_cls:        db  1Bh, "[2J$"

; PC-98 key names for key codes 00h-7Fh (blank = unnamed, shown as hex)
key_names:
            KEYNAME "ESC"
            KEYNAME "1"
            KEYNAME "2"
            KEYNAME "3"
            KEYNAME "4"
            KEYNAME "5"
            KEYNAME "6"
            KEYNAME "7"
            KEYNAME "8"
            KEYNAME "9"
            KEYNAME "0"
            KEYNAME "-"
            KEYNAME "^"
            KEYNAME "YEN"
            KEYNAME "BS"
            KEYNAME "TAB"
            KEYNAME "Q"                 ; 10h
            KEYNAME "W"
            KEYNAME "E"
            KEYNAME "R"
            KEYNAME "T"
            KEYNAME "Y"
            KEYNAME "U"
            KEYNAME "I"
            KEYNAME "O"
            KEYNAME "P"
            KEYNAME "@"
            KEYNAME "["
            KEYNAME "RET"
            KEYNAME "A"
            KEYNAME "S"
            KEYNAME "D"
            KEYNAME "F"                 ; 20h
            KEYNAME "G"
            KEYNAME "H"
            KEYNAME "J"
            KEYNAME "K"
            KEYNAME "L"
            KEYNAME ";"
            KEYNAME ":"
            KEYNAME "]"
            KEYNAME "Z"
            KEYNAME "X"
            KEYNAME "C"
            KEYNAME "V"
            KEYNAME "B"
            KEYNAME "N"
            KEYNAME "M"
            KEYNAME ","                 ; 30h
            KEYNAME "."
            KEYNAME "/"
            KEYNAME "_"
            KEYNAME "SPACE"
            KEYNAME "XFER"
            KEYNAME "RUP"
            KEYNAME "RDOWN"
            KEYNAME "INS"
            KEYNAME "DEL"
            KEYNAME "UP"
            KEYNAME "LEFT"
            KEYNAME "RIGHT"
            KEYNAME "DOWN"
            KEYNAME "HOME"
            KEYNAME "HELP"
            KEYNAME "K-"                ; 40h
            KEYNAME "K/"
            KEYNAME "K7"
            KEYNAME "K8"
            KEYNAME "K9"
            KEYNAME "K*"
            KEYNAME "K4"
            KEYNAME "K5"
            KEYNAME "K6"
            KEYNAME "K+"
            KEYNAME "K1"
            KEYNAME "K2"
            KEYNAME "K3"
            KEYNAME "K="
            KEYNAME "K0"
            KEYNAME "K,"
            KEYNAME "K."                ; 50h
            KEYNAME "NFER"
            KEYNAME "VF1"
            KEYNAME "VF2"
            KEYNAME "VF3"
            KEYNAME "VF4"
            KEYNAME "VF5"
            times   9 * 5 db ' '        ; 57h-5Fh
            KEYNAME "STOP"              ; 60h
            KEYNAME "COPY"
            KEYNAME "F1"
            KEYNAME "F2"
            KEYNAME "F3"
            KEYNAME "F4"
            KEYNAME "F5"
            KEYNAME "F6"
            KEYNAME "F7"
            KEYNAME "F8"
            KEYNAME "F9"
            KEYNAME "F10"
            times   4 * 5 db ' '        ; 6Ch-6Fh
            KEYNAME "SHIFT"             ; 70h
            KEYNAME "CAPS"
            KEYNAME "KANA"
            KEYNAME "GRPH"
            KEYNAME "CTRL"
            times   8 * 5 db ' '        ; 75h-7Ch
            KEYNAME "RSHFT"             ; 7Dh (right shift on newer keyboards)
            times   2 * 5 db ' '        ; 7Eh-7Fh
key_names_end:

; assembly-time check that the table has exactly 128 entries (a negative count does not assemble)
            times   (key_names_end - key_names) - 128 * 5 db 0
            times   128 * 5 - (key_names_end - key_names) db 0
