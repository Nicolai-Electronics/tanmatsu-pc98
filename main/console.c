/*
 * console.c - remote control / debug console on the USB-Serial-JTAG port.
 *
 * A developer or a test script (tools/pc98ctl.py) drives and inspects the emulator over the USB
 * serial port that also carries the log output of the firmware.
 *
 * Protocol
 *  - Host -> device: one command per line ("\n" or "\r" terminated), words separated by spaces.
 *    A word may be put in double quotes to include spaces (inside quotes \" and \\ stand for " and \).
 *    Commands with one trailing path or text argument take the rest of the line.
 *    Relative paths are relative to the SD card root (/sd).
 *  - Device -> host: every protocol line starts with "@@" and is queued atomically while holding the
 *    stdout lock, so log output of other tasks never ends up inside a protocol line. Lines without
 *    "@@" are log output; the host ignores them.
 *    Every command ends with "@@ok <cmd> [info]" or "@@err <cmd>: <message>".
 *  - Binary data (get, shot) is sent as "@@d <base64>" lines of DATA_RAW bytes each, followed by
 *    "@@end <bytes> <crc32 hex>" (CRC-32 as computed by zlib.crc32).
 *  - Uploads (put) use numbered, checksummed chunks with acknowledgements, see cmd_put().
 *
 * USB-Serial-JTAG has no flow control towards the device: data that arrives while the RX ring
 * buffer is full is lost. The host therefore never sends more than PUT_WINDOW upload chunks ahead.
 * Writes time out (TX_TIMEOUT_MS) when the host stops reading, the rest of that command's output is
 * then dropped.
 */
#include "console.h"
#include "prof.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "bsp/device.h"
#include "bsp/input.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "soc/cache_reg.h"
#include "soc/soc.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "np2emu.h"
#include "np2kbd.h"

static const char* TAG = "console";

#define FW_VERSION "tanmatsu-pc98 built " __DATE__ " " __TIME__ " (ESP-IDF " IDF_VER ")"

#define CONSOLE_STACK    16384 /* the IA-32 engine's pccore_reset() needs more than 10 KB */
#define CONSOLE_PRIORITY 2 /* below the emulator, audio and video tasks */
#define CONSOLE_CORE     0

#define RX_RING_SIZE  (16 * 1024)
#define TX_RING_SIZE  (8 * 1024)
#define LINE_MAX_LEN  (6 * 1024) /* longest input line: an upload chunk is ~5.5 KB */
#define DATA_RAW      3072       /* bytes per "@@d" line (4096 base64 characters) */
#define OUT_MAX_LEN   (DATA_RAW / 3 * 4 + 16)
#define PUT_CHUNK     4096  /* largest upload chunk (decoded bytes) */
#define PUT_WINDOW    2     /* chunks the host may send before waiting for an ack */
#define PUT_IDLE_MS   15000 /* upload aborted when the host sends nothing for this long */
#define PUT_MAX_BAD   32    /* upload aborted after this many unusable lines in a row */
#define TX_TIMEOUT_MS 1000  /* a host that does not read for this long is considered gone */
#define POLL_MS       100   /* idle poll interval (periodic log) */
#define PATH_LEN      256
#define SHOT_W        800 /* logical screen size delivered by video_read_screen() */
#define SHOT_H        480

#define TAP_MS        80 /* default hold time for tap and nav */
#define TYPE_DOWN_MS  60 /* type: key held down */
#define TYPE_UP_MS    40 /* type: pause after a key release */
#define TYPE_SHIFT_MS 30 /* type: pause after pressing/releasing SHIFT */
#define NAV_MOD_MS    20 /* nav: pause between modifier and key events */
#define KBD_CHAR_MS   30 /* kbd: pause between characters */
#define MAX_HOLD_MS   10000

#define LINE_TIMEOUT  (-1)
#define LINE_OVERFLOW (-2)

_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "RLE pixel output assumes a little-endian CPU");
_Static_assert(DATA_RAW <= PUT_CHUNK, "s_bin is shared by downloads and uploads");

/* Buffers (allocated once, preferably in PSRAM) */
static char*    s_line;     /* input line being received, LINE_MAX_LEN */
static char*    s_cmd_line; /* copy of the line being executed (s_line keeps receiving), LINE_MAX_LEN */
static char*    s_out;      /* output line, OUT_MAX_LEN */
static uint8_t* s_bin;      /* binary data: upload chunk, download block, screenshot stream, text dump */
static char     s_path[PATH_LEN];
static char     s_path2[PATH_LEN];

/* Input state: bytes received but not consumed yet, partial line */
static uint8_t s_rx[256];
static size_t  s_rx_pos, s_rx_len;
static size_t  s_line_len;
static bool    s_line_overflow;
static int     s_pending = LINE_TIMEOUT; /* line received while a command was running (host_interrupt) */

static volatile bool s_ready;    /* emulator initialised (console_set_ready) */
static bool          s_tx_ok;    /* false after a write timeout, until the next command */
static bool          s_paused;   /* the console holds an emu_pause() */
static const char*   s_cmd = ""; /* name of the command being executed (for replies) */
static int           s_inject_errors;

static uint32_t s_log_period_ms; /* periodic stats log, 0 = off */
static bool     s_log_text;
static int64_t  s_log_last_us;

/* ------------------------------------------------------------------------------------------------
 * Output
 * --------------------------------------------------------------------------------------------- */

/* Queue one complete line for transmission. All or nothing: the driver copies the data into its
 * ring buffer in one piece. Holding the stdout lock guarantees that no other task is half-way through
 * printing a log line (the VFS writes log output one character at a time). */
static bool tx_write(const void* data, size_t len) {
    if (!s_tx_ok) return false;
    /* No usb_serial_jtag_is_connected() check here: it samples start-of-frame activity and can report
     * "disconnected" for a moment while the host is attached, which silently dropped whole replies.
     * A host that really stopped reading is detected by the write timeout below. */
    flockfile(stdout);
    int written = usb_serial_jtag_write_bytes(data, len, pdMS_TO_TICKS(TX_TIMEOUT_MS));
    funlockfile(stdout);
    if (written != (int)len) s_tx_ok = false;
    return s_tx_ok;
}

/* Format and send one protocol line (a "\n" is appended, embedded line breaks become spaces). */
static bool out(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static bool out(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(s_out, OUT_MAX_LEN - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return false;
    if (n > OUT_MAX_LEN - 2) n = OUT_MAX_LEN - 2;
    for (int i = 0; i < n; i++) {
        if (s_out[i] == '\n' || s_out[i] == '\r') s_out[i] = ' ';
    }
    s_out[n++] = '\n';
    return tx_write(s_out, (size_t)n);
}

/* Final reply of a successful command: "@@ok <cmd> [info]" */
static void done(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void done(const char* fmt, ...) {
    char    info[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(info, sizeof(info), fmt, ap);
    va_end(ap);
    out("@@ok %s%s%s", s_cmd, info[0] ? " " : "", info);
}

/* Final reply of a failed command: "@@err <cmd>: <message>" */
static void fail(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void fail(const char* fmt, ...) {
    char    msg[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    out("@@err %s: %s", s_cmd, msg);
}

static void fail_errno(const char* what) {
    fail("%s: %s", what, strerror(errno));
}

/* ------------------------------------------------------------------------------------------------
 * Base64 and binary data streams
 * --------------------------------------------------------------------------------------------- */

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static size_t b64_encode(char* out_buf, const uint8_t* in, size_t len) {
    size_t o = 0, i = 0;
    for (; i + 2 < len; i += 3) {
        uint32_t v   = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
        out_buf[o++] = B64[v >> 18];
        out_buf[o++] = B64[(v >> 12) & 63];
        out_buf[o++] = B64[(v >> 6) & 63];
        out_buf[o++] = B64[v & 63];
    }
    if (i < len) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < len) v |= (uint32_t)in[i + 1] << 8;
        out_buf[o++] = B64[v >> 18];
        out_buf[o++] = B64[(v >> 12) & 63];
        out_buf[o++] = (i + 1 < len) ? B64[(v >> 6) & 63] : '=';
        out_buf[o++] = '=';
    }
    return o;
}

static int b64_value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/* Strict decoder: returns the number of bytes, or -1 for a malformed input or more than cap bytes. */
static int b64_decode(uint8_t* out_buf, size_t cap, const char* in, size_t len) {
    if (len % 4) return -1;
    size_t o = 0;
    for (size_t i = 0; i < len; i += 4) {
        int v[4];
        int pad = 0;
        for (int k = 0; k < 4; k++) {
            char c = in[i + k];
            if (c == '=' && k >= 2 && i + 4 == len) {
                v[k] = 0;
                pad++;
                continue;
            }
            if (pad) return -1; /* data after padding */
            v[k] = b64_value(c);
            if (v[k] < 0) return -1;
        }
        uint32_t w = ((uint32_t)v[0] << 18) | ((uint32_t)v[1] << 12) | ((uint32_t)v[2] << 6) | (uint32_t)v[3];
        size_t   n = 3 - (size_t)pad;
        if (o + n > cap) return -1;
        out_buf[o++] = (uint8_t)(w >> 16);
        if (n > 1) out_buf[o++] = (uint8_t)(w >> 8);
        if (n > 2) out_buf[o++] = (uint8_t)w;
    }
    return (int)o;
}

/* Binary stream: data collected in s_bin, sent as "@@d" lines, closed with "@@end <bytes> <crc>". */
static struct {
    size_t   len; /* bytes buffered in s_bin */
    uint32_t total;
    uint32_t crc;
} s_stream;

static void stream_begin(void) {
    memset(&s_stream, 0, sizeof(s_stream));
}

static bool stream_flush(void) {
    if (s_stream.len == 0) return s_tx_ok;
    s_stream.crc    = esp_rom_crc32_le(s_stream.crc, s_bin, s_stream.len);
    s_stream.total += s_stream.len;
    memcpy(s_out, "@@d ", 4);
    size_t n     = 4 + b64_encode(s_out + 4, s_bin, s_stream.len);
    s_out[n++]   = '\n';
    s_stream.len = 0;
    return tx_write(s_out, n);
}

static bool stream_put(const void* data, size_t len) {
    const uint8_t* p = data;
    while (len > 0) {
        size_t k = DATA_RAW - s_stream.len;
        if (k > len) k = len;
        memcpy(s_bin + s_stream.len, p, k);
        s_stream.len += k;
        p            += k;
        len          -= k;
        if (s_stream.len == DATA_RAW && !stream_flush()) return false;
    }
    return s_tx_ok;
}

static bool stream_end(void) {
    if (!stream_flush()) return false;
    return out("@@end %" PRIu32 " %08" PRIx32, s_stream.total, s_stream.crc);
}

/* "rle16" screenshot encoding of RGB565 pixels: packets of a header byte h with n = (h & 0x7f) + 1;
 * h & 0x80: one pixel (2 bytes, little endian) repeated n times, otherwise n literal pixels follow. */
static bool rle16_encode(const uint16_t* px, size_t count) {
    size_t i = 0;
    while (i < count) {
        size_t run = 1;
        while (i + run < count && run < 128 && px[i + run] == px[i]) run++;
        if (run >= 2) {
            uint8_t pkt[3] = {(uint8_t)(0x80 | (run - 1)), (uint8_t)(px[i] & 0xff), (uint8_t)(px[i] >> 8)};
            if (!stream_put(pkt, sizeof(pkt))) return false;
            i += run;
            continue;
        }
        /* literal pixels up to the start of the next run */
        size_t lit = 1;
        while (i + lit < count && lit < 128 && !(i + lit + 1 < count && px[i + lit] == px[i + lit + 1])) lit++;
        uint8_t hdr = (uint8_t)(lit - 1);
        if (!stream_put(&hdr, 1) || !stream_put(&px[i], lit * sizeof(uint16_t))) return false;
        i += lit;
    }
    return true;
}

/* ------------------------------------------------------------------------------------------------
 * Input
 * --------------------------------------------------------------------------------------------- */

/* Read one line into s_line (without the terminator). Returns its length, LINE_TIMEOUT when no complete
 * line arrived within timeout_ms (a partial line is kept for the next call) or LINE_OVERFLOW for a line
 * that did not fit (it is discarded). Empty lines are skipped. */
static int read_line(uint32_t timeout_ms) {
    TickType_t start   = xTaskGetTickCount();
    TickType_t timeout = pdMS_TO_TICKS(timeout_ms);
    for (;;) {
        while (s_rx_pos < s_rx_len) {
            char c = (char)s_rx[s_rx_pos++];
            if (c == '\n' || c == '\r') {
                if (s_line_len == 0 && !s_line_overflow) continue;
                bool overflow   = s_line_overflow;
                int  len        = (int)s_line_len;
                s_line[len]     = '\0';
                s_line_len      = 0;
                s_line_overflow = false;
                return overflow ? LINE_OVERFLOW : len;
            }
            if (s_line_len < LINE_MAX_LEN - 1) {
                s_line[s_line_len++] = c;
            } else {
                s_line_overflow = true;
            }
        }
        TickType_t elapsed = xTaskGetTickCount() - start;
        TickType_t wait    = elapsed < timeout ? timeout - elapsed : 0;
        int        n       = usb_serial_jtag_read_bytes(s_rx, sizeof(s_rx), wait);
        s_rx_pos           = 0;
        s_rx_len           = n > 0 ? (size_t)n : 0;
        if (s_rx_len == 0 && wait == 0) return LINE_TIMEOUT;
    }
}

/* Long running commands (get, type, kbd) stop when the host sends a new line, e.g. because a new
 * session resynchronises after an interrupted one. The line is executed when the command returns. */
static bool host_interrupt(void) {
    if (s_pending == LINE_TIMEOUT) s_pending = read_line(0);
    return s_pending != LINE_TIMEOUT;
}

/* Next word of *p (NULL at the end of the line); the word is terminated in place and *p advanced past
 * one separator. A word in double quotes may contain blanks; \" and \\ inside quotes are unescaped. */
static char* next_word(char** p) {
    char* s = *p;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '\0') {
        *p = s;
        return NULL;
    }
    char* word = s;
    if (*s == '"') {
        char* d = word;
        s++;
        while (*s && *s != '"') {
            if (*s == '\\' && (s[1] == '"' || s[1] == '\\')) s++;
            *d++ = *s++;
        }
        if (*s == '"') s++;
        if (*s == ' ' || *s == '\t') s++;
        *d = '\0'; /* d trails s by at least one character */
    } else {
        while (*s && *s != ' ' && *s != '\t') s++;
        if (*s) *s++ = '\0';
    }
    *p = s;
    return word;
}

/* The rest of the line as one argument: surrounding blanks removed, a fully quoted argument is
 * unquoted. NULL when empty. */
static char* rest_arg(char* p) {
    while (*p == ' ' || *p == '\t') p++;
    size_t n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t')) p[--n] = '\0';
    if (n == 0) return NULL;
    if (n >= 2 && p[0] == '"' && p[n - 1] == '"') return next_word(&p);
    return p;
}

/* Split the last blank separated word off s (in place). NULL when s has fewer than two words. */
static char* split_last_word(char* s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = '\0';
    char* sp = strrchr(s, ' ');
    if (!sp || sp == s) return NULL;
    *sp = '\0';
    return sp + 1;
}

/* Decode the escapes \n \r \t \b \e \\ and \xHH in place; other backslashes are kept literally.
 * Returns the new length (the result may contain NUL characters). */
static size_t unescape(char* s) {
    char*       d = s;
    const char* p = s;
    while (*p) {
        if (*p != '\\' || p[1] == '\0') {
            *d++ = *p++;
            continue;
        }
        char c = 0;
        switch (p[1]) {
            case 'n':
                c = '\n';
                break;
            case 'r':
                c = '\r';
                break;
            case 't':
                c = '\t';
                break;
            case 'b':
                c = '\b';
                break;
            case 'e':
                c = 0x1b;
                break;
            case '\\':
                c = '\\';
                break;
            case 'x':
                if (isxdigit((unsigned char)p[2]) && isxdigit((unsigned char)p[3])) {
                    char hex[3]  = {p[2], p[3], 0};
                    *d++         = (char)strtoul(hex, NULL, 16);
                    p           += 4;
                    continue;
                }
                break;
            default:
                break;
        }
        if (c) {
            *d++  = c;
            p    += 2;
        } else {
            *d++ = *p++; /* keep the backslash; the next character is copied normally */
        }
    }
    *d = '\0';
    return (size_t)(d - s);
}

static bool parse_u32(const char* s, int base, uint32_t* out_value) {
    if (!s || !*s || *s == '-' || *s == '+') return false;
    char* end;
    errno                = 0;
    unsigned long long v = strtoull(s, &end, base);
    if (*end || errno || v > UINT32_MAX) return false;
    *out_value = (uint32_t)v;
    return true;
}

static bool parse_range(const char* s, int lo, int hi, int* out_value) {
    uint32_t v;
    if (!parse_u32(s, 10, &v) || (int64_t)v < lo || (int64_t)v > hi) return false;
    *out_value = (int)v;
    return true;
}

/* Absolute paths are used as they are, relative paths are relative to the SD card root. */
static bool make_path(char* out_path, const char* in) {
    int n =
        (in[0] == '/') ? snprintf(out_path, PATH_LEN, "%s", in) : snprintf(out_path, PATH_LEN, NP2_SD_ROOT "/%s", in);
    if (n <= 0 || n >= PATH_LEN) return false;
    while (n > 1 && out_path[n - 1] == '/') out_path[--n] = '\0';
    return true;
}

static void delay_ms(uint32_t ms) {
    if (ms) vTaskDelay(pdMS_TO_TICKS(ms) ? pdMS_TO_TICKS(ms) : 1);
}

/* ------------------------------------------------------------------------------------------------
 * PC-98 keyboard (JIS layout) for "type"
 * --------------------------------------------------------------------------------------------- */

static const uint8_t PC98_LETTERS[26] = {
    PC98_KEY_A, PC98_KEY_B, PC98_KEY_C, PC98_KEY_D, PC98_KEY_E, PC98_KEY_F, PC98_KEY_G, PC98_KEY_H, PC98_KEY_I,
    PC98_KEY_J, PC98_KEY_K, PC98_KEY_L, PC98_KEY_M, PC98_KEY_N, PC98_KEY_O, PC98_KEY_P, PC98_KEY_Q, PC98_KEY_R,
    PC98_KEY_S, PC98_KEY_T, PC98_KEY_U, PC98_KEY_V, PC98_KEY_W, PC98_KEY_X, PC98_KEY_Y, PC98_KEY_Z,
};

static const struct {
    char    c;
    uint8_t code;
    bool    shift;
} PC98_SYMBOLS[] = {
    {' ', PC98_KEY_SPACE, false},    {'!', PC98_KEY_1, true},        {'"', PC98_KEY_2, true},
    {'#', PC98_KEY_3, true},         {'$', PC98_KEY_4, true},        {'%', PC98_KEY_5, true},
    {'&', PC98_KEY_6, true},         {'\'', PC98_KEY_7, true},       {'(', PC98_KEY_8, true},
    {')', PC98_KEY_9, true},         {'-', PC98_KEY_MINUS, false},   {'=', PC98_KEY_MINUS, true},
    {'^', PC98_KEY_CARET, false},    {'`', PC98_KEY_CARET, true},    {'\\', PC98_KEY_YEN, false},
    {'|', PC98_KEY_YEN, true},       {'@', PC98_KEY_AT, false},      {'~', PC98_KEY_AT, true},
    {'[', PC98_KEY_LBRACKET, false}, {'{', PC98_KEY_LBRACKET, true}, {';', PC98_KEY_SEMICOLON, false},
    {'+', PC98_KEY_SEMICOLON, true}, {':', PC98_KEY_COLON, false},   {'*', PC98_KEY_COLON, true},
    {']', PC98_KEY_RBRACKET, false}, {'}', PC98_KEY_RBRACKET, true}, {',', PC98_KEY_COMMA, false},
    {'<', PC98_KEY_COMMA, true},     {'.', PC98_KEY_DOT, false},     {'>', PC98_KEY_DOT, true},
    {'/', PC98_KEY_SLASH, false},    {'?', PC98_KEY_SLASH, true},    {'_', PC98_KEY_UNDERSCORE, true},
    {'\n', PC98_KEY_RETURN, false},  {'\r', PC98_KEY_RETURN, false}, {'\t', PC98_KEY_TAB, false},
    {'\b', PC98_KEY_BS, false},      {0x1b, PC98_KEY_ESC, false},
};

static bool pc98_from_ascii(char c, uint8_t* code, bool* shift) {
    if (c >= 'a' && c <= 'z') {
        *code  = PC98_LETTERS[c - 'a'];
        *shift = false;
        return true;
    }
    if (c >= 'A' && c <= 'Z') {
        *code  = PC98_LETTERS[c - 'A'];
        *shift = true;
        return true;
    }
    if (c >= '1' && c <= '9') {
        *code  = (uint8_t)(PC98_KEY_1 + (c - '1'));
        *shift = false;
        return true;
    }
    if (c == '0') {
        *code  = PC98_KEY_0;
        *shift = false;
        return true;
    }
    for (size_t i = 0; i < sizeof(PC98_SYMBOLS) / sizeof(PC98_SYMBOLS[0]); i++) {
        if (PC98_SYMBOLS[i].c == c) {
            *code  = PC98_SYMBOLS[i].code;
            *shift = PC98_SYMBOLS[i].shift;
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------------------------------------------
 * Tanmatsu keys for "nav"/"kbd": events are injected in the same order as the BSP sends them for the
 * physical keys (scancode, navigation, character), so both the GUI and the emulator keyboard mapping
 * see exactly what a real key press produces.
 * --------------------------------------------------------------------------------------------- */

typedef struct {
    const char* name;
    uint16_t    scancode;    /* BSP_INPUT_SCANCODE_* */
    uint8_t     nav;         /* BSP_INPUT_NAVIGATION_KEY_*, 0 = none */
    char        ascii;       /* character of the KEYBOARD event, 0 = none */
    char        ascii_shift; /* ... with SHIFT */
} phys_key_t;

static const phys_key_t PHYS_KEYS[] = {
    {"esc", BSP_INPUT_SCANCODE_ESC, BSP_INPUT_NAVIGATION_KEY_ESC, 0, 0},
    {"f1", BSP_INPUT_SCANCODE_F1, BSP_INPUT_NAVIGATION_KEY_F1, 0, 0},
    {"f2", BSP_INPUT_SCANCODE_F2, BSP_INPUT_NAVIGATION_KEY_F2, 0, 0},
    {"f3", BSP_INPUT_SCANCODE_F3, BSP_INPUT_NAVIGATION_KEY_F3, 0, 0},
    {"f4", BSP_INPUT_SCANCODE_F4, BSP_INPUT_NAVIGATION_KEY_F4, 0, 0},
    {"f5", BSP_INPUT_SCANCODE_F5, BSP_INPUT_NAVIGATION_KEY_F5, 0, 0},
    {"f6", BSP_INPUT_SCANCODE_F6, BSP_INPUT_NAVIGATION_KEY_F6, 0, 0},
    {"grave", BSP_INPUT_SCANCODE_GRAVE, 0, '`', '~'},
    {"1", BSP_INPUT_SCANCODE_1, 0, '1', '!'},
    {"2", BSP_INPUT_SCANCODE_2, 0, '2', '@'},
    {"3", BSP_INPUT_SCANCODE_3, 0, '3', '#'},
    {"4", BSP_INPUT_SCANCODE_4, 0, '4', '$'},
    {"5", BSP_INPUT_SCANCODE_5, 0, '5', '%'},
    {"6", BSP_INPUT_SCANCODE_6, 0, '6', '^'},
    {"7", BSP_INPUT_SCANCODE_7, 0, '7', '&'},
    {"8", BSP_INPUT_SCANCODE_8, 0, '8', '*'},
    {"9", BSP_INPUT_SCANCODE_9, 0, '9', '('},
    {"0", BSP_INPUT_SCANCODE_0, 0, '0', ')'},
    {"minus", BSP_INPUT_SCANCODE_MINUS, 0, '-', '_'},
    {"equal", BSP_INPUT_SCANCODE_EQUAL, 0, '=', '+'},
    {"backspace", BSP_INPUT_SCANCODE_BACKSPACE, BSP_INPUT_NAVIGATION_KEY_BACKSPACE, '\b', '\b'},
    {"tab", BSP_INPUT_SCANCODE_TAB, BSP_INPUT_NAVIGATION_KEY_TAB, '\t', '\t'},
    {"q", BSP_INPUT_SCANCODE_Q, 0, 'q', 'Q'},
    {"w", BSP_INPUT_SCANCODE_W, 0, 'w', 'W'},
    {"e", BSP_INPUT_SCANCODE_E, 0, 'e', 'E'},
    {"r", BSP_INPUT_SCANCODE_R, 0, 'r', 'R'},
    {"t", BSP_INPUT_SCANCODE_T, 0, 't', 'T'},
    {"y", BSP_INPUT_SCANCODE_Y, 0, 'y', 'Y'},
    {"u", BSP_INPUT_SCANCODE_U, 0, 'u', 'U'},
    {"i", BSP_INPUT_SCANCODE_I, 0, 'i', 'I'},
    {"o", BSP_INPUT_SCANCODE_O, 0, 'o', 'O'},
    {"p", BSP_INPUT_SCANCODE_P, 0, 'p', 'P'},
    {"lbracket", BSP_INPUT_SCANCODE_LEFTBRACE, 0, '[', '{'},
    {"rbracket", BSP_INPUT_SCANCODE_RIGHTBRACE, 0, ']', '}'},
    {"return", BSP_INPUT_SCANCODE_ENTER, BSP_INPUT_NAVIGATION_KEY_RETURN, 0, 0},
    {"a", BSP_INPUT_SCANCODE_A, 0, 'a', 'A'},
    {"s", BSP_INPUT_SCANCODE_S, 0, 's', 'S'},
    {"d", BSP_INPUT_SCANCODE_D, 0, 'd', 'D'},
    {"f", BSP_INPUT_SCANCODE_F, 0, 'f', 'F'},
    {"g", BSP_INPUT_SCANCODE_G, 0, 'g', 'G'},
    {"h", BSP_INPUT_SCANCODE_H, 0, 'h', 'H'},
    {"j", BSP_INPUT_SCANCODE_J, 0, 'j', 'J'},
    {"k", BSP_INPUT_SCANCODE_K, 0, 'k', 'K'},
    {"l", BSP_INPUT_SCANCODE_L, 0, 'l', 'L'},
    {"semicolon", BSP_INPUT_SCANCODE_SEMICOLON, 0, ';', ':'},
    {"quote", BSP_INPUT_SCANCODE_APOSTROPHE, 0, '\'', '"'},
    {"backslash", BSP_INPUT_SCANCODE_BACKSLASH, 0, '\\', '|'},
    {"z", BSP_INPUT_SCANCODE_Z, 0, 'z', 'Z'},
    {"x", BSP_INPUT_SCANCODE_X, 0, 'x', 'X'},
    {"c", BSP_INPUT_SCANCODE_C, 0, 'c', 'C'},
    {"v", BSP_INPUT_SCANCODE_V, 0, 'v', 'V'},
    {"b", BSP_INPUT_SCANCODE_B, 0, 'b', 'B'},
    {"n", BSP_INPUT_SCANCODE_N, 0, 'n', 'N'},
    {"m", BSP_INPUT_SCANCODE_M, 0, 'm', 'M'},
    {"comma", BSP_INPUT_SCANCODE_COMMA, 0, ',', '<'},
    {"dot", BSP_INPUT_SCANCODE_DOT, 0, '.', '>'},
    {"slash", BSP_INPUT_SCANCODE_SLASH, 0, '/', '?'},
    {"space", BSP_INPUT_SCANCODE_SPACE, BSP_INPUT_NAVIGATION_KEY_SPACE_M, ' ', ' '},
    {"space_l", BSP_INPUT_SCANCODE_SPACE, BSP_INPUT_NAVIGATION_KEY_SPACE_L, ' ', ' '},
    {"space_r", BSP_INPUT_SCANCODE_SPACE, BSP_INPUT_NAVIGATION_KEY_SPACE_R, ' ', ' '},
    {"up", BSP_INPUT_SCANCODE_ESCAPED_GREY_UP, BSP_INPUT_NAVIGATION_KEY_UP, 0, 0},
    {"down", BSP_INPUT_SCANCODE_ESCAPED_GREY_DOWN, BSP_INPUT_NAVIGATION_KEY_DOWN, 0, 0},
    {"left", BSP_INPUT_SCANCODE_ESCAPED_GREY_LEFT, BSP_INPUT_NAVIGATION_KEY_LEFT, 0, 0},
    {"right", BSP_INPUT_SCANCODE_ESCAPED_GREY_RIGHT, BSP_INPUT_NAVIGATION_KEY_RIGHT, 0, 0},
    {"vol_up", BSP_INPUT_SCANCODE_ESCAPED_VOLUME_UP, BSP_INPUT_NAVIGATION_KEY_VOLUME_UP, 0, 0},
    {"vol_down", BSP_INPUT_SCANCODE_ESCAPED_VOLUME_DOWN, BSP_INPUT_NAVIGATION_KEY_VOLUME_DOWN, 0, 0},
};

typedef struct {
    const char* name;
    uint16_t    scancode;
    uint32_t    mask; /* BSP_INPUT_MODIFIER_* */
} phys_mod_t;

static const phys_mod_t PHYS_MODS[] = {
    {"shift", BSP_INPUT_SCANCODE_LEFTSHIFT, BSP_INPUT_MODIFIER_SHIFT_L},
    {"rshift", BSP_INPUT_SCANCODE_RIGHTSHIFT, BSP_INPUT_MODIFIER_SHIFT_R},
    {"ctrl", BSP_INPUT_SCANCODE_LEFTCTRL, BSP_INPUT_MODIFIER_CTRL_L},
    {"alt", BSP_INPUT_SCANCODE_LEFTALT, BSP_INPUT_MODIFIER_ALT_L},
    {"altgr", BSP_INPUT_SCANCODE_ESCAPED_RALT, BSP_INPUT_MODIFIER_ALT_R},
    {"fn", BSP_INPUT_SCANCODE_FN, BSP_INPUT_MODIFIER_FUNCTION},
    {"meta", BSP_INPUT_SCANCODE_ESCAPED_LEFTMETA, BSP_INPUT_MODIFIER_SUPER_L},
};

#define NAV_MAX_MODS (sizeof(PHYS_MODS) / sizeof(PHYS_MODS[0]))

static const phys_key_t* find_key(const char* name) {
    static const struct {
        const char* alias;
        const char* name;
    } aliases[] = {
        {"enter", "return"}, {"escape", "esc"}, {"bs", "backspace"}, {"`", "grave"},     {"-", "minus"},
        {"=", "equal"},      {"[", "lbracket"}, {"]", "rbracket"},   {";", "semicolon"}, {"'", "quote"},
        {"\\", "backslash"}, {",", "comma"},    {".", "dot"},        {"/", "slash"},
    };
    for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++) {
        if (!strcasecmp(name, aliases[i].alias)) name = aliases[i].name;
    }
    for (size_t i = 0; i < sizeof(PHYS_KEYS) / sizeof(PHYS_KEYS[0]); i++) {
        if (!strcasecmp(name, PHYS_KEYS[i].name)) return &PHYS_KEYS[i];
    }
    return NULL;
}

static const phys_mod_t* find_mod(const char* name) {
    for (size_t i = 0; i < sizeof(PHYS_MODS) / sizeof(PHYS_MODS[0]); i++) {
        if (!strcasecmp(name, PHYS_MODS[i].name)) return &PHYS_MODS[i];
    }
    return NULL;
}

static void inject(bsp_input_event_t* ev) {
    if (bsp_input_inject_event(ev) != ESP_OK) s_inject_errors++;
}

static void inject_scancode(uint16_t scancode, bool pressed) {
    bsp_input_event_t ev      = {.type = INPUT_EVENT_TYPE_SCANCODE};
    ev.args_scancode.scancode = scancode | (pressed ? 0 : BSP_INPUT_SCANCODE_RELEASE_MODIFIER);
    inject(&ev);
}

static void inject_nav(uint8_t key, bool pressed, uint32_t modifiers) {
    bsp_input_event_t ev         = {.type = INPUT_EVENT_TYPE_NAVIGATION};
    ev.args_navigation.key       = key;
    ev.args_navigation.state     = pressed;
    ev.args_navigation.modifiers = modifiers;
    inject(&ev);
}

static void inject_char(char c, uint32_t modifiers) {
    bsp_input_event_t ev       = {.type = INPUT_EVENT_TYPE_KEYBOARD};
    ev.args_keyboard.ascii     = c;
    ev.args_keyboard.utf8[0]   = c;
    ev.args_keyboard.modifiers = modifiers;
    inject(&ev);
}

static void phys_key_event(const phys_key_t* k, bool pressed, uint32_t modifiers) {
    bool space = k->nav == BSP_INPUT_NAVIGATION_KEY_SPACE_L || k->nav == BSP_INPUT_NAVIGATION_KEY_SPACE_M ||
                 k->nav == BSP_INPUT_NAVIGATION_KEY_SPACE_R;
    if (space) inject_nav(k->nav, pressed, modifiers); /* the BSP reports the space bar segments first */
    inject_scancode(k->scancode, pressed);
    if (!space && k->nav) inject_nav(k->nav, pressed, modifiers);
    if (pressed && k->ascii) inject_char((modifiers & BSP_INPUT_MODIFIER_SHIFT) ? k->ascii_shift : k->ascii, modifiers);
}

static void phys_key_tap(const phys_key_t* k, uint32_t hold_ms, uint32_t modifiers) {
    phys_key_event(k, true, modifiers);
    delay_ms(hold_ms);
    phys_key_event(k, false, modifiers);
}

/* ------------------------------------------------------------------------------------------------
 * Commands: status
 * --------------------------------------------------------------------------------------------- */

static void cmd_help(char* args);

static void cmd_ping(char* args) {
    char* nonce = next_word(&args);
    out("@@ok pong %s%s%s", nonce ? nonce : "", nonce ? " " : "", FW_VERSION);
}

static void cmd_stats(char* args) {
    if (s_ready) {
        emu_stats_t st;
        emu_get_stats(&st);
        out("@@stats ready=1 running=%d console_pause=%d fps=%.1f drawn=%.1f speed=%.0f load=%.2f cpu_mhz=%.2f "
            "frames=%" PRIu32 " underruns=%" PRIu32 " fdd=%x hdd=%x draw=%.2f sound=%.2f audio=%.2f peak=%d "
            "gfps=%.1f mips=%.2f skip=%.2f",
            emu_is_running(), s_paused, st.fps_emulated, st.fps_drawn, st.speed_percent, st.core_load, st.cpu_mhz,
            st.frames, st.audio_underruns, st.fdd_access, st.hdd_access, st.draw_load, st.sound_load,
            st.audio_load, st.audio_peak, st.game_fps, st.mips, st.skip_mips);
    } else {
        out("@@stats ready=0");
    }
    out("@@mem int_free=%u int_min=%u int_largest=%u psram_free=%u psram_min=%u uptime=%.1f",
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
        (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM), esp_timer_get_time() / 1e6);
    /* minimum free stack (bytes) of the tasks that run emulator code */
    static const char* const tasks[] = {"main", "emu", "console", "present", "sdraw", "audio"};
    char line[160];
    int  n = snprintf(line, sizeof(line), "@@stack");
    for (int i = 0; i < (int)(sizeof(tasks) / sizeof(tasks[0])) && n < (int)sizeof(line); i++) {
        TaskHandle_t t = xTaskGetHandle(tasks[i]);
        if (t) n += snprintf(line + n, sizeof(line) - n, " %s=%u", tasks[i], (unsigned)uxTaskGetStackHighWaterMark(t));
    }
    out("%s", line);
    done("%s", "");
}

static void cmd_info(char* args) {
    char desc[128];
    emu_describe(desc, sizeof(desc));
    out("@@info machine %s", desc);
    for (int d = 0; d < NP2_FDD_DRIVES; d++) {
        const char* p = emu_fdd_path(d);
        out("@@info fdd%d %s", d, p[0] ? p : "-");
    }
    for (int u = 0; u < NP2_HDD_UNITS; u++) {
        const char* p = emu_hdd_path(u);
        out("@@info hdd%d %s", u, p[0] ? p : "-");
    }
    if (emu_engine_id() == 386) {
        const char* p = emu_cd_path();
        out("@@info cd %s", p[0] ? p : "-");
    }
    out("@@info engine=%d running=%d console_pause=%d reset_pending=%d restart_pending=%d", emu_engine_id(),
        emu_is_running(), s_paused, cfg_reset_pending(), cfg_restart_pending());
    done("%s", "");
}

static void cmd_text(char* args) {
    char* text = (char*)s_bin;
    emu_dump_text(text, PUT_CHUNK);
    int lines = 0;
    for (char* line = text; *line;) {
        char*  nl  = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        out("@@t %.*s", (int)len, line);
        lines++;
        line += len + (nl ? 1 : 0);
    }
    done("%d", lines);
}

typedef struct {
    uint16_t* px;
    int       w, h;
} shot_t;

static void shot_row(int y, const uint16_t* row, int width, void* ctx) {
    shot_t* s = ctx;
    if (y == 0 && width > 0 && width <= SHOT_W) s->w = width;
    if (y < 0 || y >= SHOT_H || width != s->w || s->w == 0) return;
    memcpy(s->px + (size_t)y * (size_t)s->w, row, (size_t)width * sizeof(uint16_t));
    if (y + 1 > s->h) s->h = y + 1;
}

static void cmd_shot(char* args) {
    /* copy the screen first: video_read_screen() blocks the display pipeline while it runs */
    shot_t s = {.px = heap_caps_malloc(SHOT_W * SHOT_H * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)};
    if (!s.px) {
        fail("out of memory");
        return;
    }
    video_read_screen(shot_row, &s);
    if (s.w == 0 || s.h == 0) {
        free(s.px);
        fail("no screen data");
        return;
    }
    bool ok = out("@@shot %d %d rle16", s.w, s.h);
    stream_begin();
    ok = ok && rle16_encode(s.px, (size_t)s.w * (size_t)s.h) && stream_end();
    free(s.px);
    if (ok) done("%dx%d %" PRIu32, s.w, s.h, s_stream.total);
}

/* ------------------------------------------------------------------------------------------------
 * Commands: keyboard and input injection
 * --------------------------------------------------------------------------------------------- */

static bool parse_key_code(const char* s, uint8_t* code) {
    uint32_t v;
    if (!parse_u32(s, 16, &v) || v >= 0x80) return false;
    *code = (uint8_t)v;
    return true;
}

static bool parse_hold(const char* s, uint32_t* ms) {
    *ms = TAP_MS;
    if (!s) return true;
    return parse_u32(s, 10, ms) && *ms <= MAX_HOLD_MS;
}

static void cmd_key(char* args) {
    uint8_t code;
    char*   code_s  = next_word(&args);
    char*   state_s = next_word(&args);
    if (!parse_key_code(code_s, &code) || !state_s || (strcmp(state_s, "0") && strcmp(state_s, "1"))) {
        fail("usage: key <hex code 00-7f> <0|1>");
        return;
    }
    emu_key(code, state_s[0] == '1');
    done("%02x %c", code, state_s[0]);
}

static void cmd_tap(char* args) {
    uint8_t  code;
    uint32_t hold;
    char*    code_s = next_word(&args);
    if (!parse_key_code(code_s, &code) || !parse_hold(next_word(&args), &hold)) {
        fail("usage: tap <hex code 00-7f> [ms]");
        return;
    }
    emu_key(code, true);
    delay_ms(hold);
    emu_key(code, false);
    done("%02x", code);
}

static void cmd_type(char* args) {
    size_t len = unescape(args); /* args is the raw text after "type " */
    if (len == 0) {
        fail("usage: type <text>");
        return;
    }
    if (!emu_is_running()) {
        fail("emulator is paused");
        return;
    }
    bool shift   = false;
    int  typed   = 0;
    int  skipped = 0;
    for (size_t i = 0; i < len && !host_interrupt(); i++) {
        uint8_t code;
        bool    need_shift;
        if (!pc98_from_ascii(args[i], &code, &need_shift)) {
            skipped++;
            continue;
        }
        if (need_shift != shift) {
            emu_key(PC98_KEY_SHIFT, need_shift);
            shift = need_shift;
            delay_ms(TYPE_SHIFT_MS);
        }
        emu_key(code, true);
        delay_ms(TYPE_DOWN_MS);
        emu_key(code, false);
        delay_ms(TYPE_UP_MS);
        typed++;
    }
    if (shift) {
        emu_key(PC98_KEY_SHIFT, false);
        delay_ms(TYPE_SHIFT_MS);
    }
    if (s_pending != LINE_TIMEOUT) {
        fail("interrupted by the host after %d characters", typed);
        return;
    }
    done("%d skipped=%d", typed, skipped);
}

/* nav [mod+...]<key> [ms]: press and release a Tanmatsu key, e.g. "nav down", "nav fn+up 200" */
static void cmd_nav(char* args) {
    char*    combo = next_word(&args);
    uint32_t hold;
    if (!combo || !parse_hold(next_word(&args), &hold)) {
        fail("usage: nav [mod+...]<key> [ms]");
        return;
    }
    const phys_mod_t* mods[NAV_MAX_MODS];
    size_t            nmods   = 0;
    const phys_key_t* key     = NULL;
    const phys_mod_t* mod_key = NULL; /* a modifier pressed on its own */
    bool              super   = false;
    for (char* part = combo;;) {
        char* plus = strchr(part, '+');
        if (!plus) {
            if (!strcasecmp(part, "super") || !strcasecmp(part, "meta")) {
                super = true;
            } else if (!(key = find_key(part)) && !(mod_key = find_mod(part))) {
                fail("unknown key: %s", part);
                return;
            }
            break;
        }
        *plus                 = '\0';
        const phys_mod_t* mod = find_mod(part);
        if (!mod) {
            fail("unknown modifier: %s", part);
            return;
        }
        if (nmods == NAV_MAX_MODS) {
            fail("too many modifiers");
            return;
        }
        mods[nmods++] = mod;
        part          = plus + 1;
    }

    s_inject_errors = 0;
    uint32_t mask   = 0;
    for (size_t i = 0; i < nmods; i++) {
        inject_scancode(mods[i]->scancode, true);
        mask |= mods[i]->mask;
        delay_ms(NAV_MOD_MS);
    }
    if (super) {
        /* a lone tap of the Meta key produces the SUPER navigation key on release (the menu key) */
        inject_scancode(BSP_INPUT_SCANCODE_ESCAPED_LEFTMETA, true);
        delay_ms(hold);
        if (nmods == 0) {
            inject_nav(BSP_INPUT_NAVIGATION_KEY_SUPER, true, mask);
            inject_nav(BSP_INPUT_NAVIGATION_KEY_SUPER, false, mask);
        }
        inject_scancode(BSP_INPUT_SCANCODE_ESCAPED_LEFTMETA, false);
    } else if (mod_key) {
        inject_scancode(mod_key->scancode, true);
        delay_ms(hold);
        inject_scancode(mod_key->scancode, false);
    } else {
        phys_key_tap(key, hold, mask);
    }
    delay_ms(NAV_MOD_MS);
    for (size_t i = nmods; i-- > 0;) {
        inject_scancode(mods[i]->scancode, false);
        delay_ms(NAV_MOD_MS);
    }
    if (s_inject_errors) {
        fail("%d input events could not be queued", s_inject_errors);
    } else {
        done("%s", "");
    }
}

/* kbd <text>: character (KEYBOARD) events for text entry in the GUI; \n presses the Return key */
static void cmd_kbd(char* args) {
    size_t len = unescape(args);
    if (len == 0) {
        fail("usage: kbd <text>");
        return;
    }
    const phys_key_t* ret = find_key("return");
    s_inject_errors       = 0;
    for (size_t i = 0; i < len && !host_interrupt(); i++) {
        char c = args[i];
        if (c == '\n' || c == '\r') {
            phys_key_tap(ret, TAP_MS, 0);
        } else {
            bool shifted = (c >= 'A' && c <= 'Z') || (c && strchr("~!@#$%^&*()_+{}|:\"<>?", c));
            inject_char(c, shifted ? BSP_INPUT_MODIFIER_SHIFT_L : 0);
        }
        delay_ms(KBD_CHAR_MS);
    }
    if (s_pending != LINE_TIMEOUT) {
        fail("interrupted by the host");
    } else if (s_inject_errors) {
        fail("%d input events could not be queued", s_inject_errors);
    } else {
        done("%u", (unsigned)len);
    }
}

/* ------------------------------------------------------------------------------------------------
 * Commands: files
 * --------------------------------------------------------------------------------------------- */

static bool path_arg(char* args, char* out_path, const char* usage) {
    char* arg = rest_arg(args);
    if (!arg) {
        fail("usage: %s", usage);
        return false;
    }
    if (!make_path(out_path, arg)) {
        fail("path too long");
        return false;
    }
    return true;
}

static void cmd_ls(char* args) {
    char* arg = rest_arg(args);
    if (!make_path(s_path, arg ? arg : "")) {
        fail("path too long");
        return;
    }
    DIR* dir = opendir(s_path);
    if (!dir) {
        fail_errno(s_path);
        return;
    }
    int            count = 0;
    struct dirent* e;
    while ((e = readdir(dir)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        bool        is_dir = e->d_type == DT_DIR;
        long long   size   = -1;
        struct stat st;
        int         n = snprintf(s_path2, PATH_LEN, "%s/%s", s_path, e->d_name);
        if (n > 0 && n < PATH_LEN && stat(s_path2, &st) == 0) {
            is_dir = S_ISDIR(st.st_mode);
            size   = is_dir ? 0 : (long long)st.st_size;
        }
        if (!out("@@f %c %lld %s", is_dir ? 'd' : 'f', size, e->d_name)) break;
        count++;
    }
    closedir(dir);
    done("%d", count);
}

static void cmd_df(char* args) {
    uint64_t  total = 0, free_bytes = 0;
    esp_err_t res = esp_vfs_fat_info(NP2_SD_ROOT, &total, &free_bytes);
    if (res != ESP_OK) {
        fail("%s", esp_err_to_name(res));
        return;
    }
    out("@@df total=%llu free=%llu", (unsigned long long)total, (unsigned long long)free_bytes);
    done("%s", "");
}

static void cmd_get(char* args) {
    if (!path_arg(args, s_path, "get <path>")) return;
    struct stat st;
    if (stat(s_path, &st) != 0) {
        fail_errno(s_path);
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        fail("%s is a directory", s_path);
        return;
    }
    FILE* f = fopen(s_path, "rb");
    if (!f) {
        fail_errno(s_path);
        return;
    }
    out("@@size %lld", (long long)st.st_size);
    stream_begin();
    size_t n;
    bool   interrupted = false;
    while ((n = fread(s_bin, 1, DATA_RAW, f)) > 0) {
        s_stream.len = n;
        if (!stream_flush()) break;
        if (host_interrupt()) {
            interrupted = true;
            break;
        }
    }
    bool read_error = ferror(f);
    fclose(f);
    if (read_error || interrupted) {
        fail("%s", interrupted ? "interrupted by the host" : "read error");
        return;
    }
    if (stream_end()) done("%" PRIu32, s_stream.total);
}

typedef enum {
    CHUNK_OK,      /* the expected chunk, decoded into s_bin */
    CHUNK_DUP,     /* an already acknowledged chunk (host retransmission) */
    CHUNK_AHEAD,   /* a later chunk: an earlier one was lost or rejected */
    CHUNK_BAD,     /* the expected chunk, but damaged */
    CHUNK_GARBLED, /* not a chunk line at all */
} chunk_status_t;

/* Parse an upload chunk line "c <seq> <crc32 hex> <base64>" */
static chunk_status_t parse_chunk(int line_len, uint32_t expected, int* out_len) {
    if (line_len < 0) return CHUNK_GARBLED;
    char*    p     = s_line;
    char*    tag   = next_word(&p);
    char*    seq_s = next_word(&p);
    char*    crc_s = next_word(&p);
    char*    data  = next_word(&p);
    uint32_t seq, crc;
    if (!tag || strcmp(tag, "c") || !parse_u32(seq_s, 10, &seq) || !parse_u32(crc_s, 16, &crc) || !data) {
        return CHUNK_GARBLED;
    }
    if (seq < expected) return CHUNK_DUP;
    if (seq > expected) return CHUNK_AHEAD;
    int len = b64_decode(s_bin, PUT_CHUNK, data, strlen(data));
    if (len <= 0 || esp_rom_crc32_le(0, s_bin, (uint32_t)len) != crc) return CHUNK_BAD;
    *out_len = len;
    return CHUNK_OK;
}

/*
 * put <path> <size> <crc32 hex>: upload a file (the path may contain spaces or be quoted).
 *
 *   device: "@@ready <max chunk bytes> <window>"
 *   host:   "c <seq> <crc32 of chunk> <base64 chunk>" for seq = 0, 1, ...; at most <window> unacknowledged
 *   device: "@@ack <seq>" (cumulative: all chunks up to seq are written)
 *           "@@nak <seq> <reason>" (resend starting at seq; later chunks in flight are dropped)
 *   host:   "abort" cancels the transfer
 *   device: after <size> bytes "@@ok put <size>" or "@@err put: ..." (e.g. crc mismatch).
 *
 * The data goes to <path>.part, which replaces <path> after the total CRC has been verified.
 */
static void cmd_put(char* args) {
    char* p = args;
    while (*p == ' ' || *p == '\t') p++;
    char *path, *size_s, *crc_s;
    if (*p == '"') {
        path   = next_word(&p);
        size_s = next_word(&p);
        crc_s  = next_word(&p);
    } else {
        crc_s  = split_last_word(p);
        size_s = crc_s ? split_last_word(p) : NULL;
        path   = rest_arg(p);
    }
    uint32_t size, crc_expected;
    if (!path || !parse_u32(size_s, 10, &size) || !parse_u32(crc_s, 16, &crc_expected)) {
        fail("usage: put <path> <size> <crc32 hex>");
        return;
    }
    if (!make_path(s_path, path)) {
        fail("path too long");
        return;
    }
    int n = snprintf(s_path2, PATH_LEN, "%s.part", s_path);
    if (n <= 0 || n >= PATH_LEN) {
        fail("path too long");
        return;
    }
    FILE* f = fopen(s_path2, "wb");
    if (!f) {
        fail_errno(s_path2);
        return;
    }

    out("@@ready %d %d", PUT_CHUNK, PUT_WINDOW);
    uint32_t    received = 0, crc = 0, expected = 0;
    bool        nak_sent = false; /* a nak for 'expected' is outstanding: drop later chunks silently */
    int         bad      = 0;
    const char* error    = NULL;
    while (received < size && !error) {
        int len = read_line(PUT_IDLE_MS);
        if (len == LINE_TIMEOUT) {
            error = "timeout";
            break;
        }
        if (len >= 0 && !strcmp(s_line, "abort")) {
            error = "aborted by host";
            break;
        }
        /* the host is sending: a lost acknowledgement (transient TX stall) is recovered by its
         * retransmission, so never give up writing during an upload */
        s_tx_ok = true;
        int            chunk_len = 0;
        chunk_status_t status    = parse_chunk(len, expected, &chunk_len);
        if (status != CHUNK_OK && status != CHUNK_DUP && ++bad > PUT_MAX_BAD) {
            error = "too many bad chunks";
            break;
        }
        switch (status) {
            case CHUNK_OK:
                if ((uint32_t)chunk_len > size - received) {
                    error = "more data than announced";
                    break;
                }
                if (fwrite(s_bin, 1, (size_t)chunk_len, f) != (size_t)chunk_len) {
                    error = "write error";
                    break;
                }
                crc       = esp_rom_crc32_le(crc, s_bin, (uint32_t)chunk_len);
                received += (uint32_t)chunk_len;
                expected++;
                nak_sent = false;
                bad      = 0;
                out("@@ack %" PRIu32, expected - 1);
                break;
            case CHUNK_DUP:
                out("@@ack %" PRIu32, expected - 1);
                break;
            case CHUNK_BAD:
                out("@@nak %" PRIu32 " bad chunk", expected);
                nak_sent = true;
                break;
            case CHUNK_AHEAD:
            case CHUNK_GARBLED:
                if (!nak_sent) {
                    out("@@nak %" PRIu32 " %s", expected, status == CHUNK_AHEAD ? "sequence" : "garbled line");
                    nak_sent = true;
                }
                break;
        }
    }
    if (fclose(f) != 0 && !error) error = "write error";
    if (!error && crc != crc_expected) error = "crc mismatch";
    if (error) {
        unlink(s_path2);
        fail("%s", error);
        return;
    }
    struct stat st;
    if (stat(s_path, &st) == 0 && unlink(s_path) != 0) {
        fail_errno(s_path);
        unlink(s_path2);
        return;
    }
    if (rename(s_path2, s_path) != 0) {
        fail_errno(s_path2); /* the data is kept in the .part file */
        return;
    }
    done("%" PRIu32, size);
}

static void cmd_rm(char* args) {
    if (!path_arg(args, s_path, "rm <path>")) return;
    struct stat st;
    if (stat(s_path, &st) != 0) {
        fail_errno(s_path);
        return;
    }
    if ((S_ISDIR(st.st_mode) ? rmdir(s_path) : unlink(s_path)) != 0) {
        fail_errno(s_path);
        return;
    }
    done("%s", "");
}

static void cmd_mkdir(char* args) {
    if (!path_arg(args, s_path, "mkdir <path>")) return;
    if (mkdir(s_path, 0777) != 0) {
        fail_errno(s_path);
        return;
    }
    done("%s", "");
}

static void cmd_mv(char* args) {
    char* from = next_word(&args);
    char* to   = next_word(&args);
    if (!from || !to || next_word(&args)) {
        fail("usage: mv <from> <to> (quote paths with spaces)");
        return;
    }
    if (!make_path(s_path, from) || !make_path(s_path2, to)) {
        fail("path too long");
        return;
    }
    if (rename(s_path, s_path2) != 0) {
        fail_errno(s_path);
        return;
    }
    done("%s", "");
}

/* ------------------------------------------------------------------------------------------------
 * Commands: emulator control
 * --------------------------------------------------------------------------------------------- */

static void cmd_fdd(char* args) {
    char* drive_s = next_word(&args);
    if (!drive_s) {
        for (int d = 0; d < NP2_FDD_DRIVES; d++) {
            const char* p = emu_fdd_path(d);
            out("@@fdd %d %s", d, p[0] ? p : "-");
        }
        done("%s", "");
        return;
    }
    int   drive;
    char* path = rest_arg(args);
    if (!parse_range(drive_s, 0, 3, &drive) || !path) {
        fail("usage: fdd [<drive 0-3> <path|->]");
        return;
    }
    bool eject = !strcmp(path, "-");
    if (!eject && !make_path(s_path, path)) {
        fail("path too long");
        return;
    }
    esp_err_t res = ESP_OK;
    emu_pause();
    if (eject) {
        emu_fdd_eject(drive);
    } else {
        res = emu_fdd_insert(drive, s_path, false);
    }
    emu_resume();
    if (res != ESP_OK) {
        fail("%s", esp_err_to_name(res));
        return;
    }
    cfg_save(); /* remembered for the next start, like a change made in the menu */
    done("%d %s", drive, eject ? "-" : s_path);
}

static void cmd_hdd(char* args) {
    char* unit_s = next_word(&args);
    if (!unit_s) {
        for (int u = 0; u < NP2_HDD_UNITS; u++) {
            const char* p = emu_hdd_path(u);
            out("@@hdd %d %s", u, p[0] ? p : "-");
        }
        done("%s", "");
        return;
    }
    int   unit;
    char* path = rest_arg(args);
    if (!parse_range(unit_s, 0, NP2_HDD_UNITS - 1, &unit) || !path) {
        fail("usage: hdd [<unit 0-%d> <path|->]", NP2_HDD_UNITS - 1);
        return;
    }
    bool eject = !strcmp(path, "-");
    if (!eject && !make_path(s_path, path)) {
        fail("path too long");
        return;
    }
    emu_pause();
    esp_err_t res = emu_hdd_set(unit, eject ? "" : s_path);
    emu_resume();
    if (res != ESP_OK) {
        fail("%s", esp_err_to_name(res));
        return;
    }
    cfg_save();
    done("%d %s (takes effect at the next reset)", unit, eject ? "-" : s_path);
}

/* cd [path|-]: show, insert or eject the CD-ROM image (386 engine) */
static void cmd_cd(char* args) {
    char* path = rest_arg(args);
    if (!path) {
        const char* p = emu_cd_path();
        out("@@cd %s", p[0] ? p : "-");
        done("%s", "");
        return;
    }
    bool eject = !strcmp(path, "-");
    if (!eject && !make_path(s_path, path)) {
        fail("path too long");
        return;
    }
    emu_pause();
    esp_err_t res = ESP_OK;
    if (eject) {
        emu_cd_eject();
    } else {
        res = emu_cd_insert(s_path);
    }
    emu_resume();
    if (res == ESP_FAIL) {
        fail("cannot open the image%s", emu_cd_path()[0] ? " (the previous disc stays in the drive)" : "");
        return;
    }
    if (res != ESP_OK) {
        fail("%s", esp_err_to_name(res));
        return;
    }
    cfg_save();
    done("%s", eject ? "-" : s_path);
}

static void cmd_reset(char* args) {
    emu_pause();
    emu_reset();
    emu_resume();
    done("%s", "");
}

static void cmd_pause(char* args) {
    if (!s_paused) {
        emu_pause();
        s_paused = true;
    }
    done("%s", "");
}

static void cmd_resume(char* args) {
    if (s_paused) {
        emu_resume();
        s_paused = false;
    }
    done("running=%d", emu_is_running());
}

static void cfg_print(const cfg_item_t* item) {
    char label[64];
    char spec[320];
    int  value = cfg_get(item->key);
    cfg_value_label(item, value, label, sizeof(label));
    switch (item->type) {
        case CFG_TYPE_ENUM: {
            size_t pos = (size_t)snprintf(spec, sizeof(spec), "type=enum options=\"");
            for (int i = 0; i < item->count && pos < sizeof(spec); i++) {
                pos += (size_t)snprintf(spec + pos, sizeof(spec) - pos, "%s%d=%s", i ? ";" : "", item->values[i],
                                        item->labels[i]);
            }
            if (pos < sizeof(spec)) snprintf(spec + pos, sizeof(spec) - pos, "\"");
            break;
        }
        case CFG_TYPE_INT:
            snprintf(spec, sizeof(spec), "type=int range=%d..%d step=%d", item->min, item->max, item->step);
            break;
        default:
            snprintf(spec, sizeof(spec), "type=bool");
            break;
    }
    out("@@cfg %s=%d label=\"%s\" %s default=%d apply=%s page=\"%s\" name=\"%s\"", item->key, value, label, spec,
        item->def, item->apply == CFG_APPLY_RESTART ? "restart" : item->apply == CFG_APPLY_RESET ? "reset" : "live", item->page ? item->page : "",
        item->label ? item->label : "");
}

static bool cfg_parse_value(const cfg_item_t* item, const char* s, int* value) {
    char* end;
    errno  = 0;
    long v = strtol(s, &end, 0);
    if (*s && !*end && !errno && v >= INT32_MIN && v <= INT32_MAX) {
        *value = (int)v;
        return true;
    }
    if (item->type == CFG_TYPE_BOOL) {
        if (!strcasecmp(s, "on") || !strcasecmp(s, "true") || !strcasecmp(s, "yes")) {
            *value = 1;
            return true;
        }
        if (!strcasecmp(s, "off") || !strcasecmp(s, "false") || !strcasecmp(s, "no")) {
            *value = 0;
            return true;
        }
    }
    if (item->type == CFG_TYPE_ENUM) {
        for (int i = 0; i < item->count; i++) {
            if (!strcasecmp(s, item->labels[i])) {
                *value = item->values[i];
                return true;
            }
        }
    }
    return false;
}

static void cmd_cfg(char* args) {
    char* sub = next_word(&args);
    if (!sub || !strcmp(sub, "list")) {
        size_t            count;
        const cfg_item_t* items = cfg_items(&count);
        for (size_t i = 0; i < count; i++) cfg_print(&items[i]);
        done("%u", (unsigned)count);
    } else if (!strcmp(sub, "get")) {
        char*             key  = next_word(&args);
        const cfg_item_t* item = key ? cfg_find(key) : NULL;
        if (!item) {
            fail("unknown setting");
            return;
        }
        cfg_print(item);
        done("%s=%d", item->key, cfg_get(item->key));
    } else if (!strcmp(sub, "set")) {
        char*             key   = next_word(&args);
        const cfg_item_t* item  = key ? cfg_find(key) : NULL;
        char*             val_s = rest_arg(args);
        int               value;
        if (!item || !val_s) {
            fail("usage: cfg set <key> <value or option label>");
            return;
        }
        if (!cfg_parse_value(item, val_s, &value)) {
            fail("invalid value for %s: %s", item->key, val_s);
            return;
        }
        emu_pause();
        cfg_set(item->key, value);
        emu_resume();
        if (!strcmp(item->key, "volume")) audio_set_volume(cfg_get("volume"));
        video_invalidate();
        cfg_print(item);
        done("%s=%d%s", item->key, cfg_get(item->key), cfg_reset_pending() ? " (reset pending)" : "");
    } else if (!strcmp(sub, "save")) {
        emu_pause();
        esp_err_t res = cfg_save();
        emu_resume();
        if (res != ESP_OK) {
            fail("%s", esp_err_to_name(res));
            return;
        }
        done("%s", "");
    } else {
        fail("usage: cfg list | get <key> | set <key> <value> | save");
    }
}

static void cmd_state(char* args) {
    char* sub = next_word(&args);
    if (!sub || !strcmp(sub, "list")) {
        for (int slot = 0; slot < NP2_STATE_SLOTS; slot++) {
            char desc[64];
            bool exists = emu_state_exists(slot, desc, sizeof(desc));
            out("@@state %d %s", slot, exists ? desc : "-");
        }
        done("%s", "");
        return;
    }
    int  slot;
    bool save = !strcmp(sub, "save");
    if ((!save && strcmp(sub, "load")) || !parse_range(next_word(&args), 0, NP2_STATE_SLOTS - 1, &slot)) {
        fail("usage: state list | save <slot 0-%d> | load <slot 0-%d>", NP2_STATE_SLOTS - 1, NP2_STATE_SLOTS - 1);
        return;
    }
    emu_pause();
    esp_err_t res = save ? emu_state_save(slot) : emu_state_load(slot);
    emu_resume();
    if (res != ESP_OK) {
        fail("%s", esp_err_to_name(res));
        return;
    }
    done("%s %d", sub, slot);
}

/* ------------------------------------------------------------------------------------------------
 * Commands: system
 * --------------------------------------------------------------------------------------------- */

static void cmd_log(char* args) {
    uint32_t seconds;
    char*    flag = NULL;
    if (!parse_u32(next_word(&args), 10, &seconds) || seconds > 3600 ||
        ((flag = next_word(&args)) != NULL && strcmp(flag, "text"))) {
        fail("usage: log <seconds, 0 = off> [text]");
        return;
    }
    s_log_period_ms = seconds * 1000;
    s_log_text      = flag != NULL;
    s_log_last_us   = esp_timer_get_time();
    done("%" PRIu32 "%s", seconds, s_log_text ? " text" : "");
}

/* Periodic stats log (as ordinary log output, ignored by the host tool unless --verbose) */
static void log_tick(void) {
    if (!s_log_period_ms) return;
    int64_t now = esp_timer_get_time();
    if (now - s_log_last_us < (int64_t)s_log_period_ms * 1000) return;
    s_log_last_us = now;
    if (s_ready) {
        emu_stats_t st;
        emu_get_stats(&st);
        ESP_LOGI(TAG, "emu %.1f fps, drawn %.1f fps, speed %.0f%%, load %.2f, cpu %.2f MHz, underruns %" PRIu32,
                 st.fps_emulated, st.fps_drawn, st.speed_percent, st.core_load, st.cpu_mhz, st.audio_underruns);
    }
    ESP_LOGI(TAG, "free internal %u (min %u), psram %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    if (s_log_text && s_ready) {
        emu_dump_text((char*)s_bin, PUT_CHUNK);
        printf("---- text vram ----\n%s-------------------\n", (char*)s_bin);
    }
}

/* Stop disk activity and let the reply reach the host before restarting */
static void prepare_restart(void) {
    done("%s", "");
    usb_serial_jtag_wait_tx_done(pdMS_TO_TICKS(200));
    if (s_ready) emu_pause();
}

static void cmd_restart(char* args) {
    prepare_restart();
    esp_restart();
}

static void cmd_launcher(char* args) {
    prepare_restart();
    bsp_device_restart_to_launcher();
}

/* ------------------------------------------------------------------------------------------------
 * Dispatcher and task
 * --------------------------------------------------------------------------------------------- */

typedef struct {
    const char* name;
    void (*fn)(char* args);
    bool        needs_emu;
    const char* help;
} command_t;

/* prof <ms> [hz] [core]: PC sampling profile of a CPU core (default 1, the emulator core), written to
 * /sd/pc98/prof.bin (tools/prof.py) */
static void cmd_prof(char* args) {
    char*    ms_s   = next_word(&args);
    char*    hz_s   = next_word(&args);
    char*    core_s = next_word(&args);
    uint32_t ms = 5000, hz = 5000, core = 1;
    if ((ms_s && !parse_u32(ms_s, 10, &ms)) || (hz_s && !parse_u32(hz_s, 10, &hz)) ||
        (core_s && (!parse_u32(core_s, 10, &core) || core > 1))) {
        fail("usage: prof <ms> [hz] [core 0|1]");
        return;
    }
    uint32_t  n   = 0;
    esp_err_t res = prof_run(ms, hz, (int)core, "/sd/pc98/prof.bin", "/sd/pc98/gprof.bin", &n);
    if (res != ESP_OK) {
        fail("%s", esp_err_to_name(res));
        return;
    }
    done("%" PRIu32 " samples in /sd/pc98/prof.bin%s", n, core == 1 ? " and /sd/pc98/gprof.bin" : "");
}

/* peek <hex address> [length]: guest physical memory (plain RAM only), for looking at the guest's code */
static void cmd_peek(char* args) {
    char*    addr_s = next_word(&args);
    char*    len_s  = next_word(&args);
    uint32_t addr = 0, len = 64;
    if (!addr_s || !parse_u32(addr_s, 16, &addr) || (len_s && !parse_u32(len_s, 10, &len)) || len > 4096) {
        fail("usage: peek <hex address> [length, at most 4096]");
        return;
    }
    char line[2 * 32 + 1];
    for (uint32_t i = 0; i < len; i += 32) {
        uint32_t n = len - i < 32 ? len - i : 32;
        for (uint32_t j = 0; j < n; j++) {
            snprintf(line + 2 * j, 3, "%02x", (unsigned)(emu_dbg(EMU_DBG_PEEK, addr + i + j) & 0xff));
        }
        out("@@m %" PRIx32 " %s", addr + i, line);
    }
    done("%" PRIx32 " %" PRIu32, addr, len);
}

/* cache <ms>: hit and miss counts of the L1 caches of both CPU cores and of the shared L2 cache over an interval.
 * A miss in L1 is an access to L2 (code and data in PSRAM) or to internal RAM; a miss in L2 is a PSRAM read. */
static void cmd_cache(char* args) {
    char*    ms_s = next_word(&args);
    uint32_t ms   = 1000;
    if (ms_s && (!parse_u32(ms_s, 10, &ms) || ms < 10 || ms > 20000)) {
        fail("usage: cache [ms, 10..20000]");
        return;
    }
    const uint32_t l1_ena = CACHE_L1_IBUS0_CNT_ENA | CACHE_L1_IBUS1_CNT_ENA | CACHE_L1_DBUS0_CNT_ENA | CACHE_L1_DBUS1_CNT_ENA;
    const uint32_t l1_clr = CACHE_L1_IBUS0_CNT_CLR | CACHE_L1_IBUS1_CNT_CLR | CACHE_L1_DBUS0_CNT_CLR | CACHE_L1_DBUS1_CNT_CLR;
    const uint32_t l2_ena = CACHE_L2_IBUS0_CNT_ENA | CACHE_L2_IBUS1_CNT_ENA | CACHE_L2_DBUS0_CNT_ENA | CACHE_L2_DBUS1_CNT_ENA;
    const uint32_t l2_clr = CACHE_L2_IBUS0_CNT_CLR | CACHE_L2_IBUS1_CNT_CLR | CACHE_L2_DBUS0_CNT_CLR | CACHE_L2_DBUS1_CNT_CLR;
    REG_WRITE(CACHE_L1_CACHE_ACS_CNT_CTRL_REG, l1_clr);
    REG_WRITE(CACHE_L2_CACHE_ACS_CNT_CTRL_REG, l2_clr);
    REG_WRITE(CACHE_L1_CACHE_ACS_CNT_CTRL_REG, l1_ena);
    REG_WRITE(CACHE_L2_CACHE_ACS_CNT_CTRL_REG, l2_ena);
    int64_t t0 = esp_timer_get_time();
    vTaskDelay(pdMS_TO_TICKS(ms));
    REG_WRITE(CACHE_L1_CACHE_ACS_CNT_CTRL_REG, 0);
    REG_WRITE(CACHE_L2_CACHE_ACS_CNT_CTRL_REG, 0);
    uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
    static const struct {
        const char* name;
        uint32_t    hit, miss;
    } c[] = {
        {"l1i0", CACHE_L1_IBUS0_ACS_HIT_CNT_REG, CACHE_L1_IBUS0_ACS_MISS_CNT_REG},
        {"l1i1", CACHE_L1_IBUS1_ACS_HIT_CNT_REG, CACHE_L1_IBUS1_ACS_MISS_CNT_REG},
        {"l1d0", CACHE_L1_DBUS0_ACS_HIT_CNT_REG, CACHE_L1_DBUS0_ACS_MISS_CNT_REG},
        {"l1d1", CACHE_L1_DBUS1_ACS_HIT_CNT_REG, CACHE_L1_DBUS1_ACS_MISS_CNT_REG},
        {"l2i0", CACHE_L2_IBUS0_ACS_HIT_CNT_REG, CACHE_L2_IBUS0_ACS_MISS_CNT_REG},
        {"l2i1", CACHE_L2_IBUS1_ACS_HIT_CNT_REG, CACHE_L2_IBUS1_ACS_MISS_CNT_REG},
        {"l2d0", CACHE_L2_DBUS0_ACS_HIT_CNT_REG, CACHE_L2_DBUS0_ACS_MISS_CNT_REG},
        {"l2d1", CACHE_L2_DBUS1_ACS_HIT_CNT_REG, CACHE_L2_DBUS1_ACS_MISS_CNT_REG},
    };
    for (size_t i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        out("@@c %s hit=%" PRIu32 " miss=%" PRIu32, c[i].name, REG_READ(c[i].hit), REG_READ(c[i].miss));
    }
    out("@@c l1d0 nxtrd=%" PRIu32 " nxtwr=%" PRIu32 " l1d1 nxtrd=%" PRIu32 " nxtwr=%" PRIu32 " l1i1 nxtrd=%" PRIu32,
        REG_READ(CACHE_L1_DBUS0_ACS_NXTLVL_RD_CNT_REG), REG_READ(CACHE_L1_DBUS0_ACS_NXTLVL_WR_CNT_REG),
        REG_READ(CACHE_L1_DBUS1_ACS_NXTLVL_RD_CNT_REG), REG_READ(CACHE_L1_DBUS1_ACS_NXTLVL_WR_CNT_REG),
        REG_READ(CACHE_L1_IBUS1_ACS_NXTLVL_RD_CNT_REG));
    out("@@c l2d0 nxtrd=%" PRIu32 " nxtwr=%" PRIu32 " l2d1 nxtrd=%" PRIu32 " nxtwr=%" PRIu32 " l2i1 nxtrd=%" PRIu32 " l2i0 nxtrd=%" PRIu32,
        REG_READ(CACHE_L2_DBUS0_ACS_NXTLVL_RD_CNT_REG), REG_READ(CACHE_L2_DBUS0_ACS_NXTLVL_WR_CNT_REG),
        REG_READ(CACHE_L2_DBUS1_ACS_NXTLVL_RD_CNT_REG), REG_READ(CACHE_L2_DBUS1_ACS_NXTLVL_WR_CNT_REG),
        REG_READ(CACHE_L2_IBUS1_ACS_NXTLVL_RD_CNT_REG), REG_READ(CACHE_L2_IBUS0_ACS_NXTLVL_RD_CNT_REG));
    done("%" PRIu32 " us", us);
}

/* l1test: cost of a read-modify-write of four "planes" at the same offset, with the planes 32 KB apart (the layout
 * of the PC-98 graphics VRAM: all four lines in one set of the 2-way L1 data cache) and with the planes skewed by
 * 8 KB each. Reports CPU cycles per 4-plane word update along 16-row columns. */
static void cmd_l1test(char* args) {
    (void)args;
    const size_t size = 0x60000;
    uint8_t*     buf  = heap_caps_aligned_alloc(0x8000, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        fail("no memory");
        return;
    }
    memset(buf, 0, size);
    static const uint32_t layout[3][4] = {
        {0x00000, 0x08000, 0x10000, 0x38000}, /* B, R, G, E as in mem[]: 0xa8000, 0xb0000, 0xb8000, 0xe0000 */
        {0x00000, 0x0a000, 0x14000, 0x1e000}, /* skewed by 8 KB each */
        {0x00000, 0x08040, 0x10080, 0x380c0}, /* skewed by one cache line each */
    };
    for (int l = 0; l < 3; l++) {
        volatile uint16_t* pl[4];
        for (int i = 0; i < 4; i++) pl[i] = (volatile uint16_t*)(buf + layout[l][i]);
        uint32_t n  = 0;
        uint32_t t0 = esp_cpu_get_cycle_count();
        for (int rep = 0; rep < 200; rep++) {
            for (uint32_t col = 0; col < 16; col++) {
                uint32_t off = (rep * 7 % 40) * 80 * 4 + col * 2; /* a sprite: 16 rows, a few words wide */
                for (uint32_t row = 0; row < 16; row++, off += 80) {
                    for (uint32_t w = 0; w < 3; w++) {
                        uint32_t o = ((off + 2 * w) & 0x7ffe) / 2;
                        pl[0][o] = (uint16_t)((pl[0][o] & 0x0ff0) | 0x1001);
                        pl[1][o] = (uint16_t)((pl[1][o] & 0x0ff0) | 0x1001);
                        pl[2][o] = (uint16_t)((pl[2][o] & 0x0ff0) | 0x1001);
                        pl[3][o] = (uint16_t)((pl[3][o] & 0x0ff0) | 0x1001);
                        n++;
                    }
                }
            }
        }
        uint32_t t1 = esp_cpu_get_cycle_count();
        out("@@l layout %d: %" PRIu32 " cycles per 4-plane word update (%" PRIu32 " updates)", l, (t1 - t0) / n, n);
    }
    heap_caps_free(buf);
    done("l1test");
}

/* dbg <name> <value>: developer switches */
static void cmd_dbg(char* args) {
    extern volatile int video_debug_skip_present;
    char*    name = next_word(&args);
    char*    val  = next_word(&args);
    uint32_t v    = 0;
    if (!name || !val || !parse_u32(val, 10, &v)) {
        fail("usage: dbg present|snddefer|idleskip|sdraw|band|flipdraw <value>");
        return;
    }
    if (!strcmp(name, "sdraw")) {
        extern volatile int np2port_debug_sdraw;
        /* 0 normal, 1 skip the screen conversion job, 2 skip only its RGB part, 3 the generic conversion, 4 the fused
         * conversion without direct frames, 5 direct frames always from a copy of the planes */
        np2port_debug_sdraw = v;
        done("dbg sdraw=%d", (int)v);
        return;
    }
    if (!strcmp(name, "flipdraw")) {
        /* 1: the picture of a program that flips pages is made at the flip; 0: at the start of the display period,
         * as np2 does. Answers with the counters since the last call: pictures made at a flip, frames drawn again
         * (palette or scroll set after the flip), flips not drawn (GDC queue), frames that waited in vain. */
        extern volatile int np2port_debug_flipdraw;
        extern unsigned int np2port_flipstat[4];
        np2port_debug_flipdraw = v ? 1 : 0;
        done("dbg flipdraw=%d atflip=%u redrawn=%u refused=%u waited=%u", (int)(v ? 1 : 0), np2port_flipstat[0],
             np2port_flipstat[1], np2port_flipstat[2], np2port_flipstat[3]);
        np2port_flipstat[0] = np2port_flipstat[1] = np2port_flipstat[2] = np2port_flipstat[3] = 0;
        return;
    }
    if (!strcmp(name, "band")) {
        extern volatile int np2port_debug_band;
        np2port_debug_band = v ? 1 : 0; /* 0: no band buffers, the screen conversion writes the surface itself */
        done("dbg band=%d", (int)(v ? 1 : 0));
        return;
    }
    if (!strcmp(name, "present")) {
        video_debug_skip_present = v ? 0 : 1;
    } else if (!strcmp(name, "snddefer")) {
        emu_set_sound_defer((int)v); /* at the next reset */
    } else if (!strcmp(name, "idleskip")) {
        v = emu_dbg(EMU_DBG_IDLESKIP, v ? 1 : 0); /* 386 engine: exact fast-forward of idle loops */
    } else {
        fail("unknown switch %s", name);
        return;
    }
    done("%s %" PRIu32, name, v);
}

/* arec <ms>: record the audio output (debugging the sound) */
static void cmd_arec(char* args) {
    char*    ms_s = next_word(&args);
    uint32_t ms   = 5000;
    if (ms_s && !parse_u32(ms_s, 10, &ms)) {
        fail("usage: arec <ms>");
        return;
    }
    uint32_t  n   = 0;
    esp_err_t res = audio_capture(ms, "/sd/pc98/arec.wav", &n);
    if (res != ESP_OK) {
        fail("%s", esp_err_to_name(res));
        return;
    }
    done("%" PRIu32 " frames in /sd/pc98/arec.wav", n);
}

static const command_t COMMANDS[] = {
    {"ping", cmd_ping, false, "[nonce] - reply with pong (and the nonce) and the firmware version"},
    {"help", cmd_help, false, "- list commands"},
    {"stats", cmd_stats, false, "- emulator statistics, free memory, uptime"},
    {"dbg", cmd_dbg, false, "<name> <value> - developer switches (present 0|1, snddefer 0|1 at the next reset, idleskip 0|1)"},
    {"arec", cmd_arec, false, "<ms> - record the audio output into /sd/pc98/arec.wav"},
    {"prof", cmd_prof, false, "<ms> [hz] [core] - sample a CPU core's PC (default 1, emulator) into /sd/pc98/prof.bin"},
    {"peek", cmd_peek, true, "<hex address> [length] - guest physical memory (@@m <address> <hex bytes>)"},
    {"l1test", cmd_l1test, false, "- L1 data cache test: 4-plane updates with aliasing and skewed plane layouts"},
    {"cache", cmd_cache, false, "[ms] - cache hit/miss counters of both cores and of the L2 cache over an interval (@@c lines)"},
    {"info", cmd_info, true, "- machine description, disks, state"},
    {"text", cmd_text, true, "- text VRAM as ASCII (@@t lines)"},
    {"shot", cmd_shot, false, "- screenshot (RGB565, rle16, base64)"},
    {"key", cmd_key, true, "<hex> <0|1> - PC-98 key code press/release"},
    {"tap", cmd_tap, true, "<hex> [ms] - press and release a PC-98 key"},
    {"type", cmd_type, true, "<text> - type text (escapes \\n \\t \\b \\e \\\\ \\xHH)"},
    {"nav", cmd_nav, false, "[mod+]<key> [ms] - press a Tanmatsu key (BSP events), e.g. down, return, super, fn+up"},
    {"kbd", cmd_kbd, false, "<text> - character events for GUI text entry (\\n = Return)"},
    {"ls", cmd_ls, false, "[path] - list a directory (@@f <d|f> <size> <name>)"},
    {"df", cmd_df, false, "- SD card size and free space"},
    {"get", cmd_get, false, "<path> - download a file"},
    {"put", cmd_put, false, "<path> <size> <crc32> - upload a file"},
    {"rm", cmd_rm, false, "<path> - delete a file or empty directory"},
    {"mkdir", cmd_mkdir, false, "<path> - create a directory"},
    {"mv", cmd_mv, false, "<from> <to> - rename"},
    {"fdd", cmd_fdd, true, "[<drive> <path|->] - list, insert or eject floppies"},
    {"hdd", cmd_hdd, true, "[<unit> <path|->] - list or set hard disks (at the next reset)"},
    {"cd", cmd_cd, true, "[<path|->] - show, insert or eject the CD-ROM image (386 engine)"},
    {"reset", cmd_reset, true, "- reset the emulated machine"},
    {"pause", cmd_pause, true, "- pause the emulator"},
    {"resume", cmd_resume, true, "- resume after pause"},
    {"cfg", cmd_cfg, true, "list | get <key> | set <key> <value> | save - settings"},
    {"state", cmd_state, true, "list | save <slot> | load <slot> - save states"},
    {"log", cmd_log, false, "<seconds> [text] - periodic stats log (0 = off)"},
    {"restart", cmd_restart, false, "- restart the firmware"},
    {"launcher", cmd_launcher, false, "- return to the launcher"},
};

static void cmd_help(char* args) {
    for (size_t i = 0; i < sizeof(COMMANDS) / sizeof(COMMANDS[0]); i++) {
        out("@@i %s %s", COMMANDS[i].name, COMMANDS[i].help);
    }
    done("%s", "");
}

static void dispatch(char* line) {
    char* args = line;
    char* name = next_word(&args); /* args now points behind one separator: raw text for type/kbd */
    if (!name) return;
    /* leftovers of an interrupted or finished upload (late chunks, "abort") are not commands */
    if (!strcmp(name, "c") || !strcmp(name, "abort")) return;
    for (size_t i = 0; i < sizeof(COMMANDS) / sizeof(COMMANDS[0]); i++) {
        if (strcmp(name, COMMANDS[i].name)) continue;
        s_cmd = COMMANDS[i].name;
        if (COMMANDS[i].needs_emu && !s_ready) {
            fail("emulator not ready");
        } else {
            COMMANDS[i].fn(args);
        }
        return;
    }
    out("@@err unknown command: %.40s", name);
}

static void console_task(void* arg) {
    for (;;) {
        int len   = s_pending;
        s_pending = LINE_TIMEOUT;
        if (len == LINE_TIMEOUT) len = read_line(POLL_MS);
        if (len != LINE_TIMEOUT) {
            s_tx_ok = true; /* the host is talking to us: try writing again */
            if (len == LINE_OVERFLOW) {
                out("@@err line too long");
            } else {
                memcpy(s_cmd_line, s_line, (size_t)len + 1);
                dispatch(s_cmd_line);
            }
        }
        log_tick();
    }
}

static void* alloc_buffer(size_t size) {
    void* p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : heap_caps_malloc(size, MALLOC_CAP_8BIT);
}

void console_set_ready(bool ready) {
    s_ready = ready;
}

void console_start(void) {
    s_line     = alloc_buffer(LINE_MAX_LEN);
    s_cmd_line = alloc_buffer(LINE_MAX_LEN);
    s_out      = alloc_buffer(OUT_MAX_LEN);
    s_bin      = alloc_buffer(PUT_CHUNK);
    if (!s_line || !s_cmd_line || !s_out || !s_bin) {
        ESP_LOGE(TAG, "out of memory");
        return;
    }
    if (usb_serial_jtag_is_driver_installed()) {
        ESP_LOGW(TAG, "USB-Serial-JTAG driver already installed, long replies fail if its buffers are small");
    } else {
        usb_serial_jtag_driver_config_t config = {
            .tx_buffer_size = TX_RING_SIZE,
            .rx_buffer_size = RX_RING_SIZE,
        };
        esp_err_t res = usb_serial_jtag_driver_install(&config);
        if (res != ESP_OK) {
            ESP_LOGE(TAG, "USB-Serial-JTAG driver install failed: %s", esp_err_to_name(res));
            return;
        }
    }
    usb_serial_jtag_vfs_use_driver(); /* stdout/log output through the driver as well */
    if (xTaskCreatePinnedToCore(console_task, "console", CONSOLE_STACK, NULL, CONSOLE_PRIORITY, NULL, CONSOLE_CORE) !=
        pdPASS) {
        ESP_LOGE(TAG, "cannot create the console task");
    }
}
