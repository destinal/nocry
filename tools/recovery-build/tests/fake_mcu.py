#!/usr/bin/env python3
"""A Creality controller chip on a pseudo-terminal, for testing nocry-mcu without a printer.

It behaves as the real boot loader does (the K1 mainboard's mcu0_120_G32, disassembled:
see docs/mcu.md): the 0x75 handshake window after a reset, checksummed frames, the four
commands, uploads merged into 2 KiB pages, the '_' test before a program is started.

A started program is one of two things:
  - nocry-mcu's 56-byte reader: its bytes are really executed (Unicorn, Thumb), with the
    chip's flash, its flash size register, one serial port and the reset request modelled;
  - anything else counts as the chip's Klipper program: the fake then speaks enough of
    Klipper's protocol for "identify" and "reset".

usage: fake_mcu.py FLASH.bin [--style f1|e23] [--usart ADDR] [--size-reg ADDR] [--kib N]
                             [--reg-value N] [--window SECONDS] [--start app|loader] [--page BYTES]
Prints the terminal's path on its first line, then one line per event. SIGUSR1 = the chip's
power is switched off and on.
"""
import json, os, pty, select, signal, struct, sys, time, tty, zlib

from unicorn import Uc, UcError, UC_ARCH_ARM, UC_MODE_THUMB, UC_MODE_MCLASS, UC_HOOK_MEM_WRITE, UC_HOOK_MEM_READ
from unicorn.arm_const import UC_ARM_REG_PC, UC_ARM_REG_SP

args = sys.argv[1:]
path = args.pop(0)
opt = dict(zip(args[::2], args[1::2]))
img = bytearray(open(path, "rb").read())
style = opt.get("--style", "f1")
usart = int(opt.get("--usart", "0x40004400"), 0)
size_reg = int(opt.get("--size-reg", "0x1FFFF7E0"), 0)
kib = int(opt.get("--kib", str(len(img) // 1024)), 0)
reg_value = int(opt.get("--reg-value", str(kib)), 0)  # what the size register holds
window = float(opt.get("--window", "16"))
page = int(opt.get("--page", "2048"), 0)
STAT, DATA = (0x00, 0x04) if style == "f1" else (0x1C, 0x28)

m, s = pty.openpty()
tty.setraw(s)
print(os.ttyname(s), flush=True)
power = [False]
signal.signal(signal.SIGUSR1, lambda *_: power.__setitem__(0, True))


def log(*a):
    print(*a, flush=True)


def rd(n, t=2.0):
    b = b""
    end = time.time() + t
    while len(b) < n and time.time() < end and not power[0]:
        try:
            r, _, _ = select.select([m], [], [], 0.02)
        except InterruptedError:
            continue
        if r:
            try:
                b += os.read(m, n - len(b))
            except OSError:
                time.sleep(0.02)  # nobody has the terminal open right now
    return b


def send(b):
    try:
        os.write(m, b)
    except OSError:
        pass


ck = lambda b: (~sum(b)) & 0xFF
valid = lambda: img[0x3204] == 0x5F and img[0x3208] == 0x5F


# ---------------------------------------------------------------- the loader
def frame(maxlen):
    """A frame as the loader takes it: maxlen bytes and a check, or fewer and 1 s of silence."""
    b = rd(1, 3600)
    if not b:
        return None
    while len(b) < maxlen + 1:
        c = rd(1, 1.0)
        if not c:
            break
        b += c
    if len(b) < 2 or ck(b[:-1]) != b[-1]:
        return None
    return b[:-1]


def write_flash(off, data):
    """Page by page: read, put the new bytes in, write back (halfwords: an odd last byte is dropped)."""
    data = data[: len(data) & ~1]
    img[off : off + len(data)] = data


def loader():
    """Returns 'run' (start the program) or 'reset'."""
    t0 = time.time()
    while True:  # only 0x75 counts
        if power[0]:
            return "reset"
        if time.time() - t0 > window and valid():
            log("loader: no handshake, starting the program")
            return "run"
        b = rd(1, 0.05)
        if b == b"\x75":
            send(b"\x75")
            break
    log("loader: handshake")
    while True:
        if power[0]:
            return "reset"
        f = frame(1)
        if f is None or len(f) != 1 or f[0] > 3:
            continue
        c = f[0]
        if c == 0:
            v = bytes(img[0x2F80:0x2F8C]) + b"-" + bytes(img[0x3200:0x320C])
            send(v + bytes([ck(v)]))
        elif c == 3:
            send(bytes([page // 1024, ck([page // 1024])]))
        elif c == 1:
            send(b"\x75\x8a")
            ln = frame(4)
            if ln is None or len(ln) != 4:
                send(b"\x1f\xe0")
                continue
            left = int.from_bytes(ln, "little")
            send(b"\x75\x8a")
            off = 0x3000
            while True:
                d = frame(page)
                if d is None:
                    send(b"\x1f\xe0")
                    log("loader: bad chunk, upload ended")
                    break
                write_flash(off, d)
                off += len(d) & ~1
                left = (left - len(d)) & 0xFFFFFFFF
                if left == 0:
                    send(b"\x20\xdf")
                    log("loader: upload of", off - 0x3000, "bytes complete")
                    break
                send(b"\x75\x8a")
        elif c == 2:
            if not valid():
                send(b"\x1f\xe0")
                continue
            send(b"\x75\x8a")
            time.sleep(0.2)
            return "run"


# ---------------------------------------------------------------- a started program, executed
def run_program():
    """Executes what is at 0x08003000. Returns 'reset' when it asks for one, 'stuck' otherwise."""
    uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
    flash = bytes(img[: kib * 1024])
    uc.mem_map(0x08000000, (len(flash) + 0xFFF) & ~0xFFF)
    uc.mem_write(0x08000000, flash)
    uc.mem_map(size_reg & ~0xFFF, 0x1000)
    uc.mem_write(size_reg, struct.pack("<H", reg_value))
    uc.mem_map(0x40000000, 0x20000)  # peripherals: all zero, but for the serial ports' status
    for base in (0x40004400, 0x40013800):
        uc.mem_write(base + STAT, struct.pack("<I", 0xC0))  # TC and TBE, also on the port that is off
    uc.mem_map(0xE000E000, 0x1000)
    uc.mem_map(0x20000000, 0x2000)
    out = bytearray()
    # "armed": the status register was read since the last byte. A byte written without that
    # leaves "transmission complete" set (as a GD32F303 does after its loader), so a program
    # that waits for it sends the next byte at once, which takes the place of this one.
    state = {"reset": False, "armed": False, "fragile": False}

    def on_read(u, access, addr, size, value, _):
        if addr == usart + STAT:
            state["armed"] = True

    def on_write(u, access, addr, size, value, _):
        if addr == usart + DATA:
            if state["fragile"] and out:
                out.pop()
            state["fragile"] = not state["armed"]
            state["armed"] = False
            out.append(value & 0xFF)
            if len(out) >= 512:
                send(bytes(out))
                out.clear()
        elif addr == 0xE000ED0C and (value >> 16) == 0x05FA and value & 4:
            state["reset"] = True
            u.emu_stop()

    uc.hook_add(UC_HOOK_MEM_WRITE, on_write)
    uc.hook_add(UC_HOOK_MEM_READ, on_read)
    sp, pc = struct.unpack_from("<II", img, 0x3000)
    uc.reg_write(UC_ARM_REG_SP, sp + 8)  # as the real loader hands it over
    try:
        uc.emu_start(pc | 1, 0x08000000 + len(flash), timeout=120 * 1000000, count=40_000_000)
    except UcError as e:
        send(bytes(out))
        log("program: fault at pc=%08x (%s)" % (uc.reg_read(UC_ARM_REG_PC), e))
        return "stuck"
    send(bytes(out))
    if state["reset"]:
        log("program: asked for a reset")
        return "reset"
    log("program: still running (no reset)")
    return "stuck"


# ---------------------------------------------------------------- the chip's Klipper program
DICT = {
    "version": "v0.11.0-fake",
    "build_versions": "",
    "config": {"MCU": "gd32f303xe" if style == "f1" else "gd32e230x8", "CLOCK_FREQ": 72000000},
    "commands": {"identify offset=%u count=%c": 1, "get_uptime": 13, "reset": 76, "emergency_stop": 5},
    "responses": {"identify_response offset=%u data=%.*s": 0},
    "enumerations": {},
}
ZDICT = zlib.compress(json.dumps(DICT).encode())


def kcrc(b):
    crc = 0xFFFF
    for d in b:
        d ^= crc & 0xFF
        d ^= (d << 4) & 0xFF
        crc = ((d << 8) | (crc >> 8)) ^ (d >> 4) ^ (d << 3)
        crc &= 0xFFFF
    return crc


def vlq(v):
    out = []
    sv = v if v < 1 << 31 else v - (1 << 32)
    for sh, lim in ((28, 26), (21, 19), (14, 12), (7, 5)):
        if sv >= (3 << lim) or sv < -(1 << lim):
            out.append(((v >> sh) & 0x7F) | 0x80)
    out.append(v & 0x7F)
    return bytes(out)


def unvlq(b, i):
    c = b[i]
    i += 1
    v = c & 0x7F
    if (c & 0x60) == 0x60:
        v |= -0x20
    while c & 0x80:
        c = b[i]
        i += 1
        v = (v << 7) | (c & 0x7F)
    return v & 0xFFFFFFFF, i


def klipper():
    """Returns 'reset' on the reset command, or when the power is switched."""
    log("program: Klipper running" + (" (the chip's own program is not whole)" if bytes(img[0x3008:0x3010]) == b"\x06\x48\x07\x49\x07\x4c\x0a\x5d" else ""))
    seq = 0x10
    buf = b""
    while True:
        if power[0]:
            return "reset"
        buf += rd(64, 0.05)
        while len(buf) >= 5:
            ln = buf[0]
            if ln < 5 or ln > 64 or (buf[1] & 0xF0) != 0x10:
                buf = buf[1:]
                continue
            if len(buf) < ln:
                break
            blk, rest = buf[:ln], buf[ln:]
            c = kcrc(blk[: ln - 3])
            if blk[-1] != 0x7E or blk[-3] != c >> 8 or blk[-2] != c & 0xFF:
                buf = buf[1:]
                continue
            buf = rest
            if blk[1] != seq:  # not the number we expect: say which one we do
                ack = bytes([5, seq])
                c = kcrc(ack)
                send(ack + bytes([c >> 8, c & 0xFF, 0x7E]))
                continue
            seq = 0x10 | ((seq + 1) & 0x0F)
            pl = blk[2:-3]
            reply = b""
            i = 0
            while i < len(pl):
                mid, i = unvlq(pl, i)
                if mid == 1:
                    off, i = unvlq(pl, i)
                    cnt, i = unvlq(pl, i)
                    d = ZDICT[off : off + cnt]
                    reply += vlq(0) + vlq(off) + bytes([len(d)]) + d
                elif mid == 76:
                    log("program: Klipper reset command")
                    return "reset"
                else:
                    break
            out = bytes([5 + len(reply), seq]) + reply
            c = kcrc(out)
            send(out + bytes([c >> 8, c & 0xFF, 0x7E]))


state = "loader" if opt.get("--start", "loader") == "loader" else "app"
READER_VECTOR = b"\x09\x30\x00\x08"
while True:
    if power[0]:
        power[0] = False
        log("power: off and on")
        state = "loader"
    if state == "loader":
        state = "app" if loader() == "run" else "loader"
    elif state == "app":
        if not valid():
            state = "loader"
        elif bytes(img[0x3004:0x3008]) == READER_VECTOR:
            state = "loader" if run_program() == "reset" else "stuck"
        else:
            with open(path + ".now", "wb") as f:  # what the flash holds when the chip's program runs
                f.write(img)
            state = "loader" if klipper() == "reset" else "loader"
    elif state == "stuck":
        while not power[0]:
            rd(64, 0.1)
