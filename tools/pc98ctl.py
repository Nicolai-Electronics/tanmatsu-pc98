#!/usr/bin/env python3
"""pc98ctl - remote control and inspection of the Tanmatsu PC-98 emulator over USB.

Talks to the console of the firmware (main/console.c) on the USB-Serial-JTAG port. Opening the
port does not reset the board. Log output of the firmware is ignored (shown with --verbose).

examples:
  pc98ctl.py ping
  pc98ctl.py text                       # text screen as ASCII
  pc98ctl.py shot screen.png            # screenshot
  pc98ctl.py type 'dir\\n'               # type on the PC-98 keyboard (\\n = RETURN)
  pc98ctl.py nav super down return      # drive the menu like the physical keys
  pc98ctl.py put game.hdi pc98/hdd/game.hdi
  pc98ctl.py fdd 0 pc98/fdd/disk1.d88
  pc98ctl.py raw "cfg list"
  pc98ctl.py monitor                    # show the log output
  pc98ctl.py --selftest                 # test the protocol code against a simulated device

Relative device paths are relative to the SD card root (/sd).
Protocol: lines starting with "@@" (see main/console.c); every command ends with
"@@ok <cmd> ..." or "@@err <cmd>: <message>".
"""
import argparse
import base64
import binascii
import errno
import os
import queue
import random
import shlex
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from array import array

DEFAULT_PORT = os.environ.get("PC98CTL_PORT", "/dev/ttyACM0")
PREFIX = b"@@"
SCREEN_W, SCREEN_H = 800, 480
TYPE_CHUNK = 500  # characters per "type"/"kbd" command (device line limit is 6 KB)


class DeviceError(Exception):
    """The device answered with @@err."""


class ProtocolError(Exception):
    """Malformed or unexpected data, checksum mismatch."""


class Timeout(ProtocolError):
    """No (complete) answer in time."""


# ------------------------------------------------------------------------------------------------
# Protocol encoding helpers (pure functions, covered by --selftest)
# ------------------------------------------------------------------------------------------------

def parse_line(raw):
    """Protocol message of one received line: (tag, payload) or None for log output.

    The "@@" may be preceded by the start of a log line that another task was printing when the
    protocol line was queued, so it is searched for anywhere in the line."""
    i = raw.find(PREFIX)
    if i < 0:
        return None
    text = raw[i + 2:].decode("latin-1").rstrip("\r\n")
    tag, _, payload = text.partition(" ")
    if not tag:
        return None
    return tag, payload


def quote_arg(s):
    """Quote one command argument for the device tokenizer (double quotes, \\" and \\\\ escapes)."""
    if s and not any(c in s for c in ' \t"\\') and not s.startswith('"'):
        return s
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def escape_text(text, literal=False):
    """Encode text for "type"/"kbd": line breaks and control characters become escapes.

    Backslash sequences already in the text (\\n, \\t, \\b, \\e, \\\\, \\xHH) are passed on and
    interpreted by the device, unless literal is set (then backslashes are typed as they are)."""
    out = []
    for c in text:
        o = ord(c)
        if o > 0x7f:
            raise ValueError("only ASCII text can be typed: %r" % c)
        if c == "\\" and literal:
            out.append("\\\\")
        elif c == "\n":
            out.append("\\n")
        elif c == "\r":
            out.append("\\r")
        elif c == "\t":
            out.append("\\t")
        elif o < 0x20 or o == 0x7f:
            out.append("\\x%02x" % o)
        else:
            out.append(c)
    return "".join(out)


def device_words(line):
    """Python model of the device tokenizer (next_word() in console.c): list of words."""
    words, i, n = [], 0, len(line)
    while True:
        while i < n and line[i] in " \t":
            i += 1
        if i >= n:
            return words
        if line[i] == '"':
            i += 1
            w = []
            while i < n and line[i] != '"':
                if line[i] == "\\" and i + 1 < n and line[i + 1] in '"\\':
                    i += 1
                w.append(line[i])
                i += 1
            if i < n:
                i += 1
            words.append("".join(w))
        else:
            j = i
            while i < n and line[i] not in " \t":
                i += 1
            words.append(line[j:i])


def device_unescape(s):
    """Python model of unescape() in console.c."""
    simple = {"n": "\n", "r": "\r", "t": "\t", "b": "\b", "e": "\x1b", "\\": "\\"}
    out, i = [], 0
    while i < len(s):
        c = s[i]
        if c != "\\" or i + 1 >= len(s):
            out.append(c)
            i += 1
            continue
        nxt = s[i + 1]
        if nxt in simple:
            out.append(simple[nxt])
            i += 2
        elif nxt == "x" and len(s) >= i + 4 and all(h in "0123456789abcdefABCDEF" for h in s[i + 2:i + 4]):
            out.append(chr(int(s[i + 2:i + 4], 16)))
            i += 4
        else:
            out.append(c)
            i += 1
    return "".join(out)


def b64_line(data):
    return base64.b64encode(data).decode("ascii")


def b64_strict(text):
    try:
        return base64.b64decode(text, validate=True)
    except (binascii.Error, ValueError) as e:
        raise ProtocolError("bad base64 data: %s" % e)


def crc32(data, crc=0):
    return zlib.crc32(data, crc) & 0xFFFFFFFF


def _pixels(data):
    px = array("H")
    px.frombytes(data)
    if sys.byteorder == "big":
        px.byteswap()
    return px


def rle16_encode(pixel_bytes):
    """Reference encoder, identical to rle16_encode() in console.c (RGB565 little endian input)."""
    px = _pixels(pixel_bytes)
    n = len(px)
    out = bytearray()
    i = 0
    while i < n:
        run = 1
        while i + run < n and run < 128 and px[i + run] == px[i]:
            run += 1
        if run >= 2:
            out += bytes((0x80 | (run - 1), px[i] & 0xFF, px[i] >> 8))
            i += run
            continue
        lit = 1
        while i + lit < n and lit < 128 and not (i + lit + 1 < n and px[i + lit] == px[i + lit + 1]):
            lit += 1
        out.append(lit - 1)
        out += pixel_bytes[2 * i:2 * (i + lit)]
        i += lit
    return bytes(out)


def rle16_decode(data, npixels):
    """Decode the "rle16" screenshot stream into RGB565 little endian pixel bytes."""
    out = bytearray()
    i, n = 0, len(data)
    while i < n:
        h = data[i]
        i += 1
        cnt = (h & 0x7F) + 1
        if h & 0x80:
            if i + 2 > n:
                raise ProtocolError("rle16: truncated run")
            out += data[i:i + 2] * cnt
            i += 2
        else:
            if i + 2 * cnt > n:
                raise ProtocolError("rle16: truncated literal")
            out += data[i:i + 2 * cnt]
            i += 2 * cnt
    if len(out) != 2 * npixels:
        raise ProtocolError("rle16: %d pixels decoded, %d expected" % (len(out) // 2, npixels))
    return bytes(out)


_RGB_LUT = None


def rgb565_to_rgb888(pixel_bytes):
    global _RGB_LUT
    if _RGB_LUT is None:
        lut = []
        for v in range(65536):
            r, g, b = (v >> 11) & 0x1F, (v >> 5) & 0x3F, v & 0x1F
            lut.append(bytes(((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2))))
        _RGB_LUT = lut
    return b"".join(map(_RGB_LUT.__getitem__, _pixels(pixel_bytes)))


def png_encode(width, height, rgb):
    """Minimal PNG writer (8 bit RGB, no external dependencies)."""
    stride = width * 3
    raw = b"".join(b"\x00" + rgb[y * stride:(y + 1) * stride] for y in range(height))

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", crc32(kind + data))

    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


def pc98_key_names():
    """PC-98 key code names (see np2kbd.h), for key/tap."""
    names = {}
    for row, start in (("1234567890", 0x01), ("QWERTYUIOP", 0x10), ("ASDFGHJKL", 0x1D), ("ZXCVBNM", 0x29)):
        for i, c in enumerate(row):
            names[c] = start + i
    for i in range(10):
        names["F%d" % (i + 1)] = 0x62 + i
    for i in range(5):
        names["VF%d" % (i + 1)] = 0x52 + i
    for i in range(10):
        names["KP%d" % i] = (0x4E, 0x4A, 0x4B, 0x4C, 0x46, 0x47, 0x48, 0x42, 0x43, 0x44)[i]
    names.update(ESC=0x00, MINUS=0x0B, CARET=0x0C, YEN=0x0D, BS=0x0E, TAB=0x0F, AT=0x1A, LBRACKET=0x1B,
                 RETURN=0x1C, ENTER=0x1C, SEMICOLON=0x26, COLON=0x27, RBRACKET=0x28, COMMA=0x30, DOT=0x31,
                 SLASH=0x32, UNDERSCORE=0x33, SPACE=0x34, XFER=0x35, ROLLUP=0x36, ROLLDOWN=0x37, INS=0x38,
                 DEL=0x39, UP=0x3A, LEFT=0x3B, RIGHT=0x3C, DOWN=0x3D, HOMECLR=0x3E, HOME=0x3E, HELP=0x3F,
                 NFER=0x51, STOP=0x60, COPY=0x61, SHIFT=0x70, CAPS=0x71, KANA=0x72, GRPH=0x73, CTRL=0x74)
    return names


def parse_key_code(s):
    """Key name (RETURN, F1, A, 1, ...) or a two digit hex code ("1c", "0x1c"); names take precedence,
    so write single digit codes with two digits ("0a", not "a" which is the A key)."""
    names = pc98_key_names()
    if s.upper() in names:
        return names[s.upper()]
    try:
        v = int(s, 16)
    except ValueError:
        raise ValueError("unknown PC-98 key %r (use a hex code 00-7f or a name like RETURN, F1, A)" % s)
    if not 0 <= v < 0x80:
        raise ValueError("PC-98 key code out of range: %r" % s)
    return v


def sim_pattern():
    """Screen content of the simulated device (same formula as the device simulator for --sim)."""
    px = array("H", bytes(2 * SCREEN_W * SCREEN_H))
    i = 0
    for y in range(SCREEN_H):
        for x in range(SCREEN_W):
            if y < 100:
                v = 0
            elif y < 200:
                v = ((x // 50) * 0x1234) & 0xFFFF
            else:
                v = (x * 31 + y * 17) & 0xFFFF
            px[i] = v
            i += 1
    if sys.byteorder == "big":
        px.byteswap()
    return px.tobytes()


# ------------------------------------------------------------------------------------------------
# Transports: read(n) returns available bytes (b"" after a short wait), write(data), close()
# ------------------------------------------------------------------------------------------------

class SerialTransport:
    def __init__(self, port):
        try:
            import serial
        except ImportError:
            sys.exit("pyserial is missing (use the ESP-IDF python: "
                     "~/.espressif/tools/python/v6.0.2/venv/bin/python)")
        s = serial.Serial()
        s.port = port
        s.baudrate = 115200
        s.timeout = 0.05
        s.write_timeout = 10
        s.exclusive = True
        # The USB-Serial-JTAG resets the chip while RTS is asserted and DTR is not. Opening asserts both
        # lines; release RTS first, then DTR (same sequence as esp-idf-monitor), so that state never occurs.
        s.dtr = True
        s.rts = True
        try:
            s.open()
        except (serial.SerialException, OSError) as e:
            raise ProtocolError("cannot open %s: %s" % (port, e))
        try:
            s.rts = False
            s.dtr = False
        except OSError as e:
            if e.errno not in (errno.EINVAL, errno.ENOTTY):  # ports without modem lines (pty) are fine
                s.close()
                raise ProtocolError("cannot configure %s: %s" % (port, e))
        self.s = s

    def read(self, n):
        waiting = self.s.in_waiting
        return self.s.read(min(n, waiting) if waiting else 1)

    def write(self, data):
        self.s.write(data)

    def close(self):
        self.s.close()


class SubprocessTransport:
    """A device simulator program speaking the protocol on stdin/stdout (--sim)."""

    def __init__(self, command, stderr=None):
        self.p = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=stderr,
                                  bufsize=0)
        self.q = queue.Queue()
        threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        while True:
            data = os.read(self.p.stdout.fileno(), 65536)
            self.q.put(data)
            if not data:
                return

    def read(self, n):
        try:
            return self.q.get(timeout=0.05)
        except queue.Empty:
            return b""

    def write(self, data):
        self.p.stdin.write(data)
        self.p.stdin.flush()

    def close(self):
        try:
            self.p.stdin.close()
        except OSError:
            pass
        try:
            self.p.wait(timeout=2)
        except subprocess.TimeoutExpired:
            self.p.kill()


# ------------------------------------------------------------------------------------------------
# Line framing and the device client
# ------------------------------------------------------------------------------------------------

class Link:
    def __init__(self, transport, verbose=False):
        self.t = transport
        self.verbose = verbose
        self.buf = bytearray()
        self.scan = 0

    def write_line(self, line):
        self.t.write(line.encode("latin-1") + b"\n")

    def read_raw_line(self, deadline):
        while True:
            i = self.buf.find(b"\n", self.scan)
            if i >= 0:
                line = bytes(self.buf[:i])
                del self.buf[:i + 1]
                self.scan = 0
                return line
            self.scan = len(self.buf)
            if time.monotonic() >= deadline:
                return None
            data = self.t.read(65536)
            if data:
                self.buf += data

    def read_msg(self, deadline):
        """Next protocol message (tag, payload), or None at the deadline. Log lines are skipped."""
        while True:
            raw = self.read_raw_line(deadline)
            if raw is None:
                return None
            msg = parse_line(raw)
            if msg is not None:
                return msg
            if self.verbose:
                sys.stderr.write("| " + raw.decode("latin-1").rstrip("\r\n") + "\n")


class Pc98:
    def __init__(self, transport, timeout=10.0, verbose=False):
        self.link = Link(transport, verbose)
        self.timeout = timeout
        self.verbose = verbose
        self.synced = False
        self.version = None

    # --- framing ---

    def resync(self, attempts=3, timeout=5.0):
        """Discard stale output (and stop an interrupted upload), then match a ping with a random nonce."""
        for _ in range(attempts):
            nonce = "%08x" % random.getrandbits(32)
            self.link.write_line("")
            self.link.write_line("abort")
            self.link.write_line("ping " + nonce)
            deadline = time.monotonic() + timeout
            while True:
                msg = self.link.read_msg(deadline)
                if msg is None:
                    break
                tag, payload = msg
                words = payload.split(" ", 2)
                if tag == "ok" and len(words) >= 2 and words[0] == "pong" and words[1] == nonce:
                    self.version = words[2] if len(words) > 2 else ""
                    self.synced = True
                    return self.version
        raise Timeout("device not responding (firmware not running, console not started, or the port is in "
                      "use by another program)")

    def command(self, line, timeout=None, on_msg=None, expect=None):
        """Send a command and wait for its final reply.

        Returns (ok_payload, messages): messages are the (tag, payload) lines before @@ok that on_msg did
        not consume. The timeout is restarted by every received protocol line. Raises DeviceError on
        @@err and Timeout when the device stays silent."""
        if not self.synced:
            self.resync()
        words = device_words(line)
        if expect is None:
            expect = "pong" if words and words[0] == "ping" else (words[0] if words else "")
        timeout = self.timeout if timeout is None else timeout
        self.link.write_line(line)
        msgs = []
        deadline = time.monotonic() + timeout
        try:
            while True:
                msg = self.link.read_msg(deadline)
                if msg is None:
                    raise Timeout("no reply to %r within %.1f s" % (line[:60], timeout))
                deadline = time.monotonic() + timeout
                tag, payload = msg
                if tag == "ok":
                    if payload.split(" ", 1)[0] == expect:
                        return payload, msgs
                    if self.verbose:
                        sys.stderr.write("ignoring stale reply: @@ok %s\n" % payload)
                elif tag == "err":
                    raise DeviceError(payload)
                elif on_msg is None or not on_msg(tag, payload):
                    msgs.append(msg)
        except (KeyboardInterrupt, ProtocolError):
            self.synced = False
            raise

    # --- binary transfers ---

    def _receive_stream(self, line, sink, progress=None):
        """Run a command that answers with @@d data lines and @@end; data goes to sink(bytes)."""
        state = {"total": 0, "crc": 0, "end": None, "size": None, "header": None}

        def on_msg(tag, payload):
            if tag == "d":
                data = b64_strict(payload)
                state["total"] += len(data)
                state["crc"] = crc32(data, state["crc"])
                sink(data)
                if progress:
                    progress(state["total"], state["size"])
            elif tag == "end":
                state["end"] = payload
            elif tag == "size":
                state["size"] = int(payload)
            elif tag == "shot":
                state["header"] = payload
            else:
                return False
            return True

        try:
            payload, _ = self.command(line, on_msg=on_msg)
        except DeviceError:
            self.synced = False  # data lines may have been cut off
            raise
        if state["end"] is None:
            raise ProtocolError("transfer ended without @@end")
        try:
            n, c = state["end"].split()
            n, c = int(n), int(c, 16)
        except ValueError:
            raise ProtocolError("bad @@end line: %r" % state["end"])
        if n != state["total"] or c != state["crc"]:
            raise ProtocolError("checksum mismatch: device sent %d bytes crc %08x, received %d bytes crc %08x" %
                                (n, c, state["total"], state["crc"]))
        if state["size"] is not None and state["size"] != n:
            raise ProtocolError("size mismatch: announced %d, received %d" % (state["size"], n))
        return state

    def get(self, remote, local, progress=None):
        tmp = local + ".part"
        with open(tmp, "wb") as f:
            try:
                state = self._receive_stream("get " + quote_arg(remote), f.write, progress)
            except BaseException:
                f.close()
                os.unlink(tmp)
                raise
        os.replace(tmp, local)
        return state["total"]

    def shot(self):
        """Screenshot: (width, height, RGB565 little endian pixel bytes)."""
        data = bytearray()
        state = self._receive_stream("shot", data.extend)
        try:
            w, h, fmt = state["header"].split()[:3]
            w, h = int(w), int(h)
        except (AttributeError, ValueError):
            raise ProtocolError("bad @@shot header: %r" % state["header"])
        if fmt != "rle16":
            raise ProtocolError("unknown screenshot format %r" % fmt)
        return w, h, rle16_decode(bytes(data), w * h)

    def put(self, local, remote, chunk=None, progress=None, ack_timeout=3.0):
        """Upload a file with checksummed chunks, a sliding window and retransmission (see cmd_put())."""
        size = os.path.getsize(local)
        crc = 0
        with open(local, "rb") as f:
            for block in iter(lambda: f.read(1 << 20), b""):
                crc = crc32(block, crc)
        if not self.synced:
            self.resync()
        self.link.write_line("put %s %d %08x" % (quote_arg(remote), size, crc))
        dev_chunk, window = self._wait_ready()
        chunk = min(chunk or dev_chunk, dev_chunk)
        nchunks = (size + chunk - 1) // chunk
        max_retries = 30 + nchunks // 50
        base = nxt = retries = 0
        done_reply = None
        try:
            with open(local, "rb") as f:
                deadline = time.monotonic() + ack_timeout
                while base < nchunks:
                    while nxt < nchunks and nxt - base < window:
                        f.seek(nxt * chunk)
                        block = f.read(chunk)
                        self.link.write_line("c %d %08x %s" % (nxt, crc32(block), b64_line(block)))
                        nxt += 1
                    msg = self.link.read_msg(deadline)
                    if msg is None:
                        retries += 1
                        if retries > max_retries:
                            raise Timeout("upload: no acknowledgement for chunk %d" % base)
                        nxt = base  # resend everything that is not acknowledged
                        deadline = time.monotonic() + ack_timeout
                        continue
                    tag, payload = msg
                    if tag == "ack":
                        n = int(payload.split()[0])
                        if n >= base:
                            base = n + 1
                            nxt = max(nxt, base)
                            deadline = time.monotonic() + ack_timeout
                            if progress:
                                progress(min(base * chunk, size), size)
                    elif tag == "nak":
                        n = int(payload.split()[0])
                        retries += 1
                        if retries > max_retries:
                            raise ProtocolError("upload: too many retransmissions (%s)" % payload)
                        if n >= base:
                            base = n
                            nxt = n
                        deadline = time.monotonic() + ack_timeout
                    elif tag == "err":
                        self.synced = False  # chunks still in flight are answered as unknown commands
                        raise DeviceError(payload)
                    elif tag == "ok" and payload.split(" ", 1)[0] == "put":
                        done_reply = payload
                        break
            if done_reply is None:
                done_reply = self._wait_final("put", ack_timeout + 20)
        except (Timeout, ProtocolError, KeyboardInterrupt):
            self.link.write_line("")
            self.link.write_line("abort")
            self.synced = False
            raise
        return size, retries

    def _wait_ready(self):
        deadline = time.monotonic() + self.timeout
        while True:
            msg = self.link.read_msg(deadline)
            if msg is None:
                self.synced = False
                raise Timeout("upload: device did not get ready")
            tag, payload = msg
            if tag == "ready":
                chunk, window = (int(v) for v in payload.split()[:2])
                return chunk, max(1, window)
            if tag == "err":
                raise DeviceError(payload)

    def _wait_final(self, name, timeout):
        deadline = time.monotonic() + timeout
        while True:
            msg = self.link.read_msg(deadline)
            if msg is None:
                raise Timeout("no final reply to %s" % name)
            tag, payload = msg
            if tag == "ok" and payload.split(" ", 1)[0] == name:
                return payload
            if tag == "err":
                raise DeviceError(payload)


# ------------------------------------------------------------------------------------------------
# Command line interface
# ------------------------------------------------------------------------------------------------

class Progress:
    def __init__(self, label):
        self.label = label
        self.t0 = time.monotonic()
        self.tty = sys.stderr.isatty()
        self.last = 0

    def __call__(self, done, total):
        now = time.monotonic()
        if not self.tty or (now - self.last < 0.2 and done != total):
            return
        self.last = now
        rate = done / max(now - self.t0, 1e-6) / 1024
        pct = " %3d%%" % (done * 100 // total) if total else ""
        sys.stderr.write("\r%s:%s %d/%s bytes, %.1f KB/s   " % (self.label, pct, done, total or "?", rate))
        sys.stderr.flush()

    def finish(self, nbytes, extra=""):
        dt = max(time.monotonic() - self.t0, 1e-6)
        if self.tty:
            sys.stderr.write("\r\x1b[K")
        print("%s: %d bytes in %.1f s (%.1f KB/s)%s" % (self.label, nbytes, dt, nbytes / dt / 1024, extra))


def print_msgs(msgs, strip_tag=True):
    for tag, payload in msgs:
        print(payload if strip_tag else "%s %s" % (tag, payload))


def cli_text_parts(args):
    if getattr(args, "file", None):
        with open(args.file, encoding="ascii") as f:
            text = f.read()
    else:
        text = " ".join(args.text)
    parts = [text[i:i + TYPE_CHUNK] for i in range(0, len(text), TYPE_CHUNK)]
    if not args.literal:
        # do not split an escape sequence between two commands
        merged = []
        for p in parts:
            if merged and (merged[-1].endswith("\\") or "\\x" in merged[-1][-3:]):
                merged[-1] += p
            else:
                merged.append(p)
        parts = merged
    return [escape_text(p, args.literal) for p in parts]


def run_cli(dev, args):
    c = args.cmd
    if c == "ping":
        t0 = time.monotonic()
        payload, _ = dev.command("ping")
        print("%s (%.1f ms)" % (payload.split(" ", 1)[1] if " " in payload else payload,
                                (time.monotonic() - t0) * 1000))
    elif c in ("stats", "info", "help", "df", "pause", "resume", "reset"):
        payload, msgs = dev.command(c, timeout=max(args.timeout, 15))
        print_msgs(msgs, strip_tag=False)
        if c in ("resume",) or not msgs:
            print(payload)
    elif c == "text":
        _, msgs = dev.command("text")
        for tag, payload in msgs:
            if tag == "t":
                print(payload)
    elif c == "shot":
        w, h, pixels = dev.shot()
        with open(args.out, "wb") as f:
            f.write(png_encode(w, h, rgb565_to_rgb888(pixels)))
        print("%s: %dx%d" % (args.out, w, h))
    elif c == "key":
        print(dev.command("key %02x %d" % (parse_key_code(args.code), args.state))[0])
    elif c == "tap":
        cmd = "tap %02x" % parse_key_code(args.code) + (" %d" % args.ms if args.ms is not None else "")
        print(dev.command(cmd, timeout=args.timeout + (args.ms or 0) / 1000)[0])
    elif c in ("type", "kbd"):
        for part in cli_text_parts(args):
            print(dev.command(c + " " + part, timeout=5 + 0.25 * len(part))[0])
    elif c == "nav":
        for name in args.names:
            cmd = "nav " + name + (" %d" % args.ms if args.ms is not None else "")
            dev.command(cmd, timeout=5 + (args.ms or 0) / 1000)
            if args.delay:
                time.sleep(args.delay / 1000)
        print("ok")
    elif c == "ls":
        payload, msgs = dev.command("ls" + (" " + quote_arg(args.path) if args.path else ""))
        for tag, p in msgs:
            if tag == "f":
                kind, size, name = p.split(" ", 2)
                print("%s %10s  %s%s" % (kind, size if kind == "f" else "", name, "/" if kind == "d" else ""))
    elif c == "get":
        local = args.local or os.path.basename(args.remote.rstrip("/"))
        prog = Progress("get " + args.remote)
        n = dev.get(args.remote, local, prog)
        prog.finish(n, " -> " + local)
    elif c == "put":
        remote = args.remote
        if remote.endswith("/"):
            remote += os.path.basename(args.local)
        prog = Progress("put " + remote)
        n, retries = dev.put(args.local, remote, chunk=args.chunk, progress=prog)
        prog.finish(n, " (%d retransmissions)" % retries if retries else "")
    elif c in ("rm", "mkdir"):
        print(dev.command("%s %s" % (c, quote_arg(args.path)))[0])
    elif c == "mv":
        print(dev.command("mv %s %s" % (quote_arg(args.src), quote_arg(args.dst)))[0])
    elif c in ("fdd", "hdd"):
        if args.unit is None:
            _, msgs = dev.command(c)
            print_msgs(msgs)
        else:
            if args.path is None:
                sys.exit("%s: a path or - is needed" % c)
            print(dev.command("%s %d %s" % (c, args.unit, quote_arg(args.path)), timeout=max(args.timeout, 30))[0])
    elif c == "cfg":
        if args.action == "set":
            if len(args.rest) < 2:
                sys.exit("cfg set <key> <value>")
            line = "cfg set %s %s" % (quote_arg(args.rest[0]), " ".join(args.rest[1:]))
        elif args.action == "get":
            if len(args.rest) != 1:
                sys.exit("cfg get <key>")
            line = "cfg get " + quote_arg(args.rest[0])
        else:
            line = "cfg " + args.action
        payload, msgs = dev.command(line, timeout=max(args.timeout, 15))
        print_msgs(msgs)
        if args.action != "list":
            print(payload)
    elif c == "state":
        line = "state " + args.action + (" %d" % args.slot if args.action != "list" else "")
        if args.action != "list" and args.slot is None:
            sys.exit("state %s <slot>" % args.action)
        payload, msgs = dev.command(line, timeout=max(args.timeout, 60))
        print_msgs(msgs)
        if msgs == []:
            print(payload)
    elif c == "log":
        print(dev.command("log %d%s" % (args.seconds, " text" if args.text else ""))[0])
    elif c in ("restart", "launcher"):
        print(dev.command(c)[0])
    elif c == "raw":
        payload, msgs = dev.command(" ".join(args.line), timeout=args.timeout, expect=args.expect)
        print_msgs(msgs, strip_tag=False)
        print("ok " + payload)


def monitor(transport):
    try:
        while True:
            data = transport.read(65536)
            if data:
                sys.stdout.write(data.decode("latin-1").replace("\r\n", "\n"))
                sys.stdout.flush()
    except KeyboardInterrupt:
        pass


def build_parser():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--port", default=DEFAULT_PORT, help="serial port (default %(default)s, env PC98CTL_PORT)")
    p.add_argument("--sim", metavar="CMD", help="talk to a device simulator program on stdin/stdout instead")
    p.add_argument("--timeout", type=float, default=10.0, help="reply timeout in seconds (default %(default)s)")
    p.add_argument("-v", "--verbose", action="store_true", help="show the log output of the device on stderr")
    p.add_argument("--selftest", action="store_true", help="test the protocol code (with --sim: also that program)")
    sub = p.add_subparsers(dest="cmd", metavar="command")

    def add(name, help_text):
        return sub.add_parser(name, help=help_text, description=help_text)

    add("ping", "check the connection, show the firmware version")
    add("stats", "emulator statistics, free memory, uptime")
    add("info", "machine description, disks, emulator state")
    add("help", "list the commands of the device console")
    add("text", "text screen (text VRAM) as ASCII")
    s = add("shot", "screenshot of the visible 800x480 screen as PNG")
    s.add_argument("out", help="output .png file")
    s = add("key", "press (1) or release (0) a PC-98 key")
    s.add_argument("code", help="hex key code 00-7f or a name (RETURN, ESC, F1, A, SHIFT, ...)")
    s.add_argument("state", type=int, choices=(0, 1))
    s = add("tap", "press and release a PC-98 key")
    s.add_argument("code", help="hex key code 00-7f or a name")
    s.add_argument("ms", type=int, nargs="?", help="hold time (default 80)")
    for name, help_text in (("type", "type text on the PC-98 keyboard (\\n = RETURN, \\t, \\b, \\e, \\\\, \\xHH)"),
                            ("kbd", "send character events to the menu GUI (text entry; \\n = Return key)")):
        s = add(name, help_text)
        s.add_argument("text", nargs="*", help="text (words are joined with spaces)")
        s.add_argument("-f", "--file", help="read the text from a file")
        s.add_argument("--literal", action="store_true", help="backslashes are not escapes")
    s = add("nav", "press Tanmatsu keys (injected BSP events, like the physical keys)")
    s.add_argument("names", nargs="+", help="key names: up down left right return esc backspace tab super f1-f6 "
                   "space vol_up vol_down a-z 0-9 ..., with modifiers e.g. fn+up shift+tab")
    s.add_argument("--ms", type=int, help="hold time per key (default 80)")
    s.add_argument("--delay", type=int, default=150, help="pause between keys in ms (default %(default)s)")
    s = add("ls", "list a directory on the device")
    s.add_argument("path", nargs="?", default="", help="directory (default: SD card root)")
    add("df", "SD card size and free space")
    s = add("get", "download a file")
    s.add_argument("remote")
    s.add_argument("local", nargs="?")
    s = add("put", "upload a file (remote ending in / = directory)")
    s.add_argument("local")
    s.add_argument("remote")
    s.add_argument("--chunk", type=int, help="chunk size in bytes (default: device maximum)")
    s = add("rm", "delete a file or an empty directory")
    s.add_argument("path")
    s = add("mkdir", "create a directory")
    s.add_argument("path")
    s = add("mv", "rename a file or directory")
    s.add_argument("src")
    s.add_argument("dst")
    for name, help_text in (("fdd", "list floppy drives, insert (path) or eject (-) a floppy"),
                            ("hdd", "list hard disks, set (path) or remove (-) one; effective after reset")):
        s = add(name, help_text)
        s.add_argument("unit", type=int, nargs="?")
        s.add_argument("path", nargs="?")
    add("reset", "reset the emulated PC-98")
    add("pause", "pause the emulator")
    add("resume", "resume the emulator")
    s = add("cfg", "settings: list | get <key> | set <key> <value> | save")
    s.add_argument("action", choices=("list", "get", "set", "save"))
    s.add_argument("rest", nargs="*")
    s = add("state", "save states: list | save <slot> | load <slot>")
    s.add_argument("action", choices=("list", "save", "load"))
    s.add_argument("slot", type=int, nargs="?")
    s = add("log", "periodic stats in the log output every N seconds (0 = off)")
    s.add_argument("seconds", type=int)
    s.add_argument("--text", action="store_true", help="include the text screen")
    add("restart", "restart the firmware")
    add("launcher", "return to the launcher")
    s = add("raw", "send a console command line, print all reply lines")
    s.add_argument("line", nargs="+")
    s.add_argument("--expect", help="name in the @@ok reply (default: first word)")
    add("monitor", "print the log output (Ctrl-C to stop)")
    return p


def open_transport(args, stderr=None):
    if args.sim:
        return SubprocessTransport(shlex.split(args.sim), stderr=stderr)
    return SerialTransport(args.port)


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.selftest:
        return selftest(args.sim, args.verbose)
    if not args.cmd:
        parser.print_help()
        return 2
    try:
        transport = open_transport(args)
    except (ProtocolError, OSError) as e:
        sys.stderr.write("error: %s\n" % e)
        return 2
    try:
        if args.cmd == "monitor":
            monitor(transport)
            return 0
        dev = Pc98(transport, timeout=args.timeout, verbose=args.verbose)
        run_cli(dev, args)
        return 0
    except DeviceError as e:
        sys.stderr.write("device error: %s\n" % e)
        return 1
    except (ProtocolError, ValueError, OSError) as e:
        sys.stderr.write("error: %s\n" % e)
        return 2
    except KeyboardInterrupt:
        return 130
    finally:
        transport.close()


# ------------------------------------------------------------------------------------------------
# Self-test: a Python model of the device console and fault injecting transports
# ------------------------------------------------------------------------------------------------

class FakeDevice:
    """Model of the firmware console (same protocol and upload state machine as main/console.c),
    with log noise, stale output from an earlier session and line fragments in front of replies."""

    LINE_MAX, DATA_RAW, PUT_CHUNK, PUT_WINDOW, PUT_MAX_BAD = 6144, 3072, 4096, 2, 32

    def __init__(self, seed=1):
        self.rng = random.Random(seed)
        self.rx = bytearray()
        self.tx = bytearray(b"\x00\xffstale bytes\r\n@@ok stale\r\n@@d AAAA\r\n@@err old: x\r\nI (5) boot: part")
        self.put = None

    # transport side
    def write(self, data):
        self.rx += data
        while True:
            idx = [i for i in (self.rx.find(b"\n"), self.rx.find(b"\r")) if i >= 0]
            if not idx:
                return
            i = min(idx)
            line = bytes(self.rx[:i])
            del self.rx[:i + 1]
            if not line:
                continue
            if len(line) >= self.LINE_MAX:
                self.handle(None)
            else:
                self.handle(line.decode("latin-1"))

    def emit(self, line):
        r = self.rng.random()
        if r < 0.05:
            self.tx += b"I (%d) emu: log line\r\n" % self.rng.randrange(100000)
        elif r < 0.10:
            self.tx += b"W (%d) fdd: interrupted log li" % self.rng.randrange(100000)
        self.tx += line.encode("latin-1") + b"\n"

    # device side
    def handle(self, line):
        if self.put is not None:
            self.put_line(line)
            return
        if line is None:
            self.emit("@@err line too long")
            return
        words = device_words(line)
        if not words or words[0] in ("c", "abort"):
            return  # leftovers of an upload are not commands
        cmd, args = words[0], line.split(" ", 1)[1] if " " in line else ""
        fn = getattr(self, "cmd_" + cmd, None)
        if fn is None:
            self.emit("@@err unknown command: " + cmd)
            return
        try:
            fn(args)
        except OSError as e:
            self.emit("@@err %s: %s" % (cmd, e.strerror))

    def path(self, p):
        p = p.strip()
        if p.startswith('"'):
            p = device_words(p)[0]
        return p if p.startswith("/") else "/sd/" + p

    def cmd_ping(self, args):
        w = device_words(args)
        self.emit("@@ok pong %sfake-device 1.0" % (w[0] + " " if w else ""))

    def cmd_stats(self, args):
        self.emit("@@stats ready=1 running=1 fps=56.4")
        self.emit("@@ok stats")

    def cmd_text(self, args):
        lines = ["A>dir", "", "  Volume in drive A is TEST"] + [""] * 22
        for t in lines:
            self.emit("@@t " + t)
        self.emit("@@ok text 25")

    def cmd_hang(self, args):
        pass  # never answers: used for the timeout test

    def stream(self, data):
        crc = 0
        for i in range(0, len(data), self.DATA_RAW):
            block = data[i:i + self.DATA_RAW]
            crc = crc32(block, crc)
            self.emit("@@d " + b64_line(block))
        self.emit("@@end %d %08x" % (len(data), crc))

    def cmd_shot(self, args):
        self.emit("@@shot %d %d rle16" % (SCREEN_W, SCREEN_H))
        self.stream(rle16_encode(sim_pattern()))
        self.emit("@@ok shot")

    def cmd_get(self, args):
        p = self.path(args)
        with open(p, "rb") as f:
            data = f.read()
        self.emit("@@size %d" % len(data))
        self.stream(data)
        self.emit("@@ok get %d" % len(data))

    def cmd_ls(self, args):
        p = self.path(args or "")
        names = sorted(os.listdir(p))
        for n in names:
            full = os.path.join(p, n)
            d = os.path.isdir(full)
            self.emit("@@f %s %d %s" % ("d" if d else "f", 0 if d else os.path.getsize(full), n))
        self.emit("@@ok ls %d" % len(names))

    def cmd_rm(self, args):
        p = self.path(args)
        (os.rmdir if os.path.isdir(p) else os.unlink)(p)
        self.emit("@@ok rm")

    def cmd_mkdir(self, args):
        os.mkdir(self.path(args))
        self.emit("@@ok mkdir")

    def cmd_mv(self, args):
        a, b = device_words(args)
        os.rename(self.path(a), self.path(b))
        self.emit("@@ok mv")

    def cmd_put(self, args):
        if args.lstrip().startswith('"'):
            path, size, crc = device_words(args)
        else:
            path, size, crc = args.rsplit(" ", 2)
        part = self.path(path) + ".part"
        try:
            f = open(part, "wb")
        except OSError as e:
            self.emit("@@err put: %s: %s" % (part, e.strerror))
            return
        self.put = dict(path=self.path(path), part=part, f=f, size=int(size), crc=int(crc, 16), received=0,
                        rcrc=0, expected=0, nak_sent=False, bad=0)
        self.emit("@@ready %d %d" % (self.PUT_CHUNK, self.PUT_WINDOW))
        if self.put["size"] == 0:
            self.put_finish(None)

    def put_line(self, line):
        st = self.put
        if line == "abort":
            self.put_finish("aborted by host")
            return
        status, data = "garbled", None
        w = device_words(line) if line is not None else []
        if len(w) == 4 and w[0] == "c" and w[1].isdigit() and all(h in "0123456789abcdefABCDEF" for h in w[2]):
            seq = int(w[1])
            if seq < st["expected"]:
                status = "dup"
            elif seq > st["expected"]:
                status = "ahead"
            else:
                try:
                    data = base64.b64decode(w[3], validate=True)
                    status = "ok" if data and crc32(data) == int(w[2], 16) else "bad"
                except (binascii.Error, ValueError):
                    status = "bad"
        if status not in ("ok", "dup"):
            st["bad"] += 1
            if st["bad"] > self.PUT_MAX_BAD:
                self.put_finish("too many bad chunks")
                return
        if status == "ok":
            if len(data) > st["size"] - st["received"]:
                self.put_finish("more data than announced")
                return
            st["f"].write(data)
            st["rcrc"] = crc32(data, st["rcrc"])
            st["received"] += len(data)
            st["expected"] += 1
            st["nak_sent"] = False
            st["bad"] = 0
            self.emit("@@ack %d" % (st["expected"] - 1))
            if st["received"] >= st["size"]:
                self.put_finish(None)
        elif status == "dup":
            self.emit("@@ack %d" % (st["expected"] - 1))
        elif status == "bad":
            self.emit("@@nak %d bad chunk" % st["expected"])
            st["nak_sent"] = True
        elif not st["nak_sent"]:
            self.emit("@@nak %d %s" % (st["expected"], "sequence" if status == "ahead" else "garbled line"))
            st["nak_sent"] = True

    def put_finish(self, error):
        st, self.put = self.put, None
        st["f"].close()
        if error is None and st["rcrc"] != st["crc"]:
            error = "crc mismatch"
        if error:
            os.unlink(st["part"])
            self.emit("@@err put: " + error)
            return
        os.replace(st["part"], st["path"])
        self.emit("@@ok put %d" % st["size"])


class FakeTransport:
    """Delivers the output of a FakeDevice in random small pieces."""

    def __init__(self, device, seed=2):
        self.dev = device
        self.rng = random.Random(seed)

    def read(self, n):
        if not self.dev.tx:
            time.sleep(0.002)
            return b""
        k = min(n, len(self.dev.tx), self.rng.choice((1, 7, 64, 1000, 65536)))
        data = bytes(self.dev.tx[:k])
        del self.dev.tx[:k]
        return data

    def write(self, data):
        self.dev.write(data)

    def close(self):
        pass


class FaultyTransport:
    """Damages selected upload chunk lines (first transmission only) and adds log noise to the output."""

    def __init__(self, inner, corrupt=(), drop=(), garble=(), seed=3):
        self.inner = inner
        self.faults = {s: "corrupt" for s in corrupt}
        self.faults.update({s: "drop" for s in drop})
        self.faults.update({s: "garble" for s in garble})
        self.rng = random.Random(seed)
        self.injected = []

    def write(self, data):
        if data.startswith(b"c "):
            seq = int(data.split(b" ", 2)[1])
            fault = self.faults.pop(seq, None)
            if fault:
                self.injected.append((seq, fault))
            if fault == "drop":
                return
            if fault == "corrupt":
                i = len(data) // 2
                data = data[:i] + (b"A" if data[i:i + 1] != b"A" else b"B") + data[i + 1:]
            elif fault == "garble":
                data = data[:20] + b"\n"
        self.inner.write(data)

    def read(self, n):
        data = self.inner.read(n)
        if b"\n" in data and self.rng.random() < 0.3:
            i = data.index(b"\n") + 1
            noise = self.rng.choice((b"I (1) noise: complete log line\r\n", b"E (2) noise: fragment ", b"\r\n"))
            data = data[:i] + noise + data[i:]
        return data

    def close(self):
        self.inner.close()


def selftest(sim=None, verbose=False):
    passed = []

    def check(name, cond, detail=""):
        if not cond:
            raise AssertionError("%s failed %s" % (name, detail))
        passed.append(name)

    # --- framing and encoding ---
    check("parse plain", parse_line(b"@@ok ping x\r") == ("ok", "ping x"))
    check("parse fragment", parse_line(b"I (12) emu: half a log li@@t   A>dir") == ("t", "  A>dir"))
    check("parse empty payload", parse_line(b"@@t ") == ("t", ""))
    check("parse log", parse_line(b"I (1) main: hello") is None)
    for s in ("plain", "with space", 'q"uote', "back\\slash", "", '"start', "tab\there", "x\\"):
        check("quote %r" % s, device_words("cmd " + quote_arg(s)) == ["cmd", s])
    rng = random.Random(7)
    for _ in range(200):
        s = "".join(rng.choice('ab \\"\tnx0') for _ in range(rng.randrange(0, 12)))
        check("quote fuzz", device_words("cmd " + quote_arg(s) + " tail") == ["cmd", s, "tail"], repr(s))
    for text in ("dir /w\n", "a\tb\x1bc\x7f", "C:\\GAMES", "x\\\\y"):
        check("escape %r" % text, device_unescape(escape_text(text, literal=True)) == text)
    check("escape passthrough", device_unescape(escape_text("dir\\n")) == "dir\n")
    for n in (0, 1, 2, 3, 3071, 3072, 3073):
        data = bytes(rng.randrange(256) for _ in range(n))
        check("base64 %d" % n, b64_strict(b64_line(data)) == data)
    for bad in ("abc", "ab=c", "a*bc"):
        try:
            b64_strict(bad)
            check("base64 reject %r" % bad, False)
        except ProtocolError:
            passed.append("base64 reject")
    images = [b"", b"\x01\x00", b"\x05\x00" * 128, b"\x05\x00" * 129, b"\x05\x00" * 300,
              bytes(range(256)) * 3, b"\x01\x00\x02\x00\x02\x00\x03\x00" * 50]
    for _ in range(30):
        px = []
        while len(px) < 2000:
            v = rng.randrange(4) if rng.random() < 0.5 else rng.randrange(65536)
            px += [v] * rng.choice((1, 1, 2, 3, 127, 128, 129, 400))
        images.append(array("H", px).tobytes() if sys.byteorder == "little" else
                      b"".join(struct.pack("<H", v) for v in px))
    for img in images:
        enc = rle16_encode(img)
        check("rle16 roundtrip", rle16_decode(enc, len(img) // 2) == img)
    check("rle16 compresses", len(rle16_encode(b"\x00\x00" * 384000)) == 3 * 3000)
    try:
        rle16_decode(b"\x85\x01", 6)
        check("rle16 truncated", False)
    except ProtocolError:
        passed.append("rle16 truncated")
    rgb = rgb565_to_rgb888(struct.pack("<4H", 0x0000, 0xFFFF, 0xF800, 0x07E0))
    check("rgb565", rgb == b"\x00\x00\x00\xff\xff\xff\xff\x00\x00\x00\xff\x00")
    png = png_encode(2, 2, rgb)
    check("png signature", png.startswith(b"\x89PNG\r\n\x1a\n"))
    pos, chunks = 8, {}
    while pos < len(png):
        ln, = struct.unpack(">I", png[pos:pos + 4])
        kind, body = png[pos + 4:pos + 8], png[pos + 8:pos + 8 + ln]
        check("png crc", struct.unpack(">I", png[pos + 8 + ln:pos + 12 + ln])[0] == crc32(kind + body))
        chunks[kind] = body
        pos += 12 + ln
    check("png idat", zlib.decompress(chunks[b"IDAT"]) == b"\x00" + rgb[:6] + b"\x00" + rgb[6:])
    check("key names", parse_key_code("RETURN") == 0x1C and parse_key_code("1c") == 0x1C and
          parse_key_code("a") == 0x1D and parse_key_code("F1") == 0x62 and parse_key_code("0x34") == 0x34)

    # --- client against the Python device model, then (optionally) against the simulator program ---
    targets = [("fake", lambda: FakeTransport(FakeDevice()))]
    if sim:
        log = None if verbose else subprocess.DEVNULL
        targets.append(("sim", lambda: SubprocessTransport(shlex.split(sim), stderr=log)))
    for label, make in targets:
        with tempfile.TemporaryDirectory(prefix="pc98ctl-") as tmp:
            faulty = FaultyTransport(make(), corrupt=(1,), drop=(3, 11), garble=(5,))
            dev = Pc98(faulty, timeout=5, verbose=verbose)
            try:
                selftest_device(label, dev, faulty, tmp, check)
            finally:
                faulty.close()
    print("selftest: %d checks passed" % len(passed))
    return 0


def selftest_device(label, dev, faulty, tmp, check):
    t = label + ": "
    version = dev.resync()
    check(t + "resync", bool(version), version)
    payload, msgs = dev.command("stats")
    check(t + "stats", any(tag == "stats" for tag, _ in msgs))
    _, msgs = dev.command("text")
    lines = [p for tag, p in msgs if tag == "t"]
    check(t + "text", len(lines) == 25 and lines[0] == "A>dir" and lines[2].startswith("  Volume"), lines[:3])
    try:
        dev.command("bogus")
        check(t + "unknown command", False)
    except DeviceError as e:
        check(t + "unknown command", "unknown command" in str(e))

    w, h, pixels = dev.shot()
    check(t + "shot", (w, h) == (SCREEN_W, SCREEN_H) and pixels == sim_pattern())

    sub = os.path.join(tmp, "dir with space")
    dev.command("mkdir " + quote_arg(sub))
    check(t + "mkdir", os.path.isdir(sub))
    rng = random.Random(11)
    data = bytes(rng.randrange(256) for _ in range(4096 * 11 + 123))
    src = os.path.join(tmp, "src.bin")
    with open(src, "wb") as f:
        f.write(data)
    remote = os.path.join(sub, "up load.bin")
    n, retries = dev.put(src, remote, ack_timeout=0.5)
    check(t + "put faults injected", len(faulty.injected) == 4, faulty.injected)
    check(t + "put retransmissions", retries >= 4, retries)
    check(t + "put content", open(remote, "rb").read() == data and not os.path.exists(remote + ".part"))
    back = os.path.join(tmp, "back.bin")
    check(t + "get", dev.get(remote, back) == len(data) and open(back, "rb").read() == data)
    with open(src, "wb"):
        pass
    dev.put(src, os.path.join(sub, "empty"))
    check(t + "put empty", os.path.getsize(os.path.join(sub, "empty")) == 0)
    n, retries = dev.put(back, remote, chunk=1000, ack_timeout=0.5)
    check(t + "put overwrite small chunks", retries == 0 and open(remote, "rb").read() == data)
    _, msgs = dev.command("ls " + quote_arg(sub))
    names = sorted(p.split(" ", 2)[2] for tag, p in msgs if tag == "f")
    check(t + "ls", names == ["empty", "up load.bin"], names)
    dev.command("mv %s %s" % (quote_arg(remote), quote_arg(os.path.join(sub, "moved"))))
    check(t + "mv", os.path.exists(os.path.join(sub, "moved")))
    for name in ("moved", "empty"):
        dev.command("rm " + quote_arg(os.path.join(sub, name)))
    dev.command("rm " + quote_arg(sub))
    check(t + "rm", not os.path.exists(sub))
    for line in ("get " + quote_arg(os.path.join(tmp, "missing")), "put %s 10 0" % quote_arg("/nonexistent/x")):
        try:
            if line.startswith("put"):
                dev.put(back, "/nonexistent/dir/x")
            else:
                dev.get(os.path.join(tmp, "missing"), os.path.join(tmp, "never"))
            check(t + "error " + line, False)
        except DeviceError:
            check(t + "error reply", not os.path.exists(os.path.join(tmp, "never.part")))
    check(t + "still in sync", dev.command("ping")[0].startswith("pong"))
    dev.link.write_line("c 99 00000000 AAAA")  # a late retransmission after the upload ended
    dev.link.write_line("abort")
    check(t + "upload leftovers ignored", dev.command("ping")[0].startswith("pong"))

    if label == "fake":
        try:
            dev.command("hang", timeout=0.3)
            check(t + "timeout", False)
        except Timeout:
            check(t + "timeout", not dev.synced)
        check(t + "resync after timeout", dev.command("ping")[0].startswith("pong"))
        return

    # simulator only: emulator control commands
    check(t + "key", dev.command("key 1c 1")[0] == "key 1c 1")
    check(t + "type", dev.command("type " + escape_text("Dir *.*\n"))[0].startswith("type 8"))
    check(t + "nav", dev.command("nav fn+up 10")[0] == "nav")
    check(t + "kbd", dev.command("kbd " + escape_text("ab\n"))[0] == "kbd 3")
    _, msgs = dev.command("cfg list")
    check(t + "cfg list", len([m for m in msgs if m[0] == "cfg"]) >= 1)
    check(t + "cfg set", dev.command("cfg set model PC-9801VM")[0].startswith("cfg model=0"))
    try:
        dev.command("nav nosuchkey")
        check(t + "nav unknown", False)
    except DeviceError as e:
        check(t + "nav unknown", "unknown key" in str(e))


if __name__ == "__main__":
    sys.exit(main())
