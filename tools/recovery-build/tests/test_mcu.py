#!/usr/bin/env python3
"""nocry-mcu against a chip on a pseudo-terminal (fake_mcu.py, which really executes the
56-byte reader). Needs a C compiler with zlib, and Python's unicorn module.

    python3 tools/recovery-build/tests/test_mcu.py            (-v, or a test's name)
"""
import os, random, signal, struct, subprocess, sys, tempfile, time, unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "..", "tools", "nocry-mcu.c")
TMP = tempfile.mkdtemp(prefix="nocry-mcu-test-")
TOOL = os.path.join(TMP, "nocry-mcu")


def setUpModule():
    subprocess.run([os.environ.get("CC", "cc"), "-O2", "-Wall", "-o", TOOL, SRC, "-lz"], check=True)


def put(path, data):
    with open(path, "wb") as f:
        f.write(data)


def get(path):
    with open(path, "rb") as f:
        return f.read()


def make_app(ver=b"mcu0_004_000", sp=0x20010000, size=20000, seed=7):
    """An image laid out like Creality's Klipper builds: vector table, version, reset handler."""
    rnd = random.Random(seed)
    app = bytearray(rnd.choice(b"\x01\x02\x13\x24\x35\x46\x57\x68") for _ in range(size))
    default, systick, reset_off = 0x080033DD, 0x08003411, 0x3E0
    struct.pack_into("<II", app, 0, sp, 0x08003000 + reset_off + 1)
    for o in range(8, 0x130, 4):
        struct.pack_into("<I", app, o, systick if o == 0x3C else default)
    app[0x130:0x200] = bytes(0xD0)
    app[0x200:0x20C] = ver
    app[reset_off : reset_off + 12] = bytes.fromhex("72b6 024b 034a 9d46 1047 c046")
    struct.pack_into("<I", app, 0x3EC, sp)
    struct.pack_into("<I", app, 0x3F4, 0x08003501)
    return bytes(app)


def make_flash(kib=64, lid=b"mcu0_120_G32", **kw):
    rnd = random.Random(3)
    img = bytearray(b"\xff" * (kib * 1024))
    img[0:0x2F00] = bytes(rnd.randrange(256) for _ in range(0x2F00))
    img[0x2F80:0x2F8C] = lid
    app = make_app(**kw)
    img[0x3000 : 0x3000 + len(app)] = app
    return bytes(img)


class Chip:
    def __init__(self, flash, *opts):
        self.path = tempfile.mktemp(dir=TMP, suffix=".bin")
        put(self.path, flash)
        self.p = subprocess.Popen([sys.executable, os.path.join(HERE, "fake_mcu.py"), self.path, *opts],
                                  stdout=subprocess.PIPE, text=True)
        self.tty = self.p.stdout.readline().strip()

    def now(self):
        """The flash as it was when the chip's own program last started."""
        for _ in range(50):
            if os.path.exists(self.path + ".now"):
                time.sleep(0.05)
                return get(self.path + ".now")
            time.sleep(0.1)
        return None

    def power(self):
        self.p.send_signal(signal.SIGUSR1)

    def close(self):
        self.p.kill()
        self.p.wait()
        self.p.stdout.close()


def mcu(chip, *args, reset="none", ok=True, timeout=120):
    r = subprocess.run([TOOL, "--tty", chip.tty, "--no-busy-check", "--no-hw", "--reset", reset, "--wait", "20", *args],
                       capture_output=True, text=True, timeout=timeout)
    if ok and r.returncode:
        raise AssertionError("nocry-mcu %s failed (%d):\n%s%s" % (" ".join(args), r.returncode, r.stdout, r.stderr))
    r.kv = dict(l.split("=", 1) for l in r.stdout.splitlines() if "=" in l)
    return r


class McuTest(unittest.TestCase):
    def chip(self, flash, *opts):
        c = Chip(flash, *opts)
        self.addCleanup(c.close)
        return c

    def test_info(self):
        c = self.chip(make_flash())
        r = mcu(c, "info")
        self.assertEqual(r.kv["loader"], "mcu0_120_G32")
        self.assertEqual(r.kv["app"], "mcu0_004_000")
        self.assertEqual(r.kv["read"], "loader")
        self.assertEqual(c.now(), make_flash())          # started again, untouched

    def test_backup_f1(self):
        flash = make_flash()
        c = self.chip(flash)
        out = os.path.join(TMP, "f1.bin")
        r = mcu(c, "backup", "--out", out)
        self.assertEqual(get(out), flash)
        self.assertEqual(r.kv["method"], "loader")
        self.assertEqual(c.now(), flash)                 # the chip is as it was

    def test_backup_into_folder(self):
        flash = make_flash()
        c = self.chip(flash)
        r = mcu(c, "backup", "--out", TMP)
        self.assertEqual(r.kv["file"], os.path.join(TMP, "mcu0_120_G32-mcu0_004_000.bin"))
        self.assertEqual(get(r.kv["file"]), flash)

    def test_backup_e230_bed(self):
        flash = make_flash(lid=b"bed0_110_G21", ver=b"bed0_004_000", sp=0x20002000)
        c = self.chip(flash, "--style", "e23", "--usart", "0x40013800")
        out = os.path.join(TMP, "bed.bin")
        mcu(c, "backup", "--out", out)
        self.assertEqual(get(out), flash)
        self.assertEqual(c.now(), flash)

    def test_backup_stm32g0_nozzle(self):
        flash = make_flash(kib=128, lid=b"noz0_110_S06", ver=b"noz0_000_000", sp=0x20009000)
        c = self.chip(flash, "--style", "e23", "--size-reg", "0x1FFF75E0")
        out = os.path.join(TMP, "s06.bin")
        mcu(c, "backup", "--out", out)
        self.assertEqual(get(out), flash)

    def test_backup_other_serial_port(self):
        """The loader talks on the port the table lists second: found by itself."""
        flash = make_flash()
        c = self.chip(flash, "--usart", "0x40013800")
        out = os.path.join(TMP, "alt.bin")
        r = mcu(c, "backup", "--out", out)
        self.assertIn("nothing came on serial port 40004400", r.stderr)
        self.assertEqual(get(out), flash)
        self.assertEqual(c.now(), flash)

    def test_backup_size_register_unusable(self):
        flash = make_flash(lid=b"bed0_110_G21", ver=b"bed0_004_000", sp=0x20002000)
        c = self.chip(flash, "--style", "e23", "--usart", "0x40013800", "--reg-value", "0xffff")
        out = os.path.join(TMP, "noreg.bin")
        r = mcu(c, "backup", "--out", out)
        self.assertIn("taking 64 KiB", r.stderr)
        self.assertEqual(get(out), flash)

    def test_backup_checked_against_crealitys_file(self):
        flash = make_flash()
        d = tempfile.mkdtemp(dir=TMP)
        os.mkdir(os.path.join(d, "K1"))
        put(os.path.join(d, "K1", "mcu0_120_G32-mcu0_004_000.bin"), make_app())
        c = self.chip(flash)
        r = mcu(c, "backup", "--out", os.path.join(TMP, "chk.bin"), "--fw-dir", d)
        self.assertIn("Creality's file for this version agrees", r.stderr)

    def test_klipper_reset(self):
        """The chip's program runs: Klipper's reset command brings the loader back."""
        flash = make_flash()
        c = self.chip(flash, "--start", "app")
        r = mcu(c, "info", reset="klipper")
        self.assertEqual(r.kv["entered"], "Klipper reset")
        self.assertEqual(r.kv["app"], "mcu0_004_000")

    def test_backup_from_running_program(self):
        flash = make_flash()
        c = self.chip(flash, "--start", "app")
        out = os.path.join(TMP, "run.bin")
        mcu(c, "backup", "--out", out, reset="auto")
        self.assertEqual(get(out), flash)

    def test_flash(self):
        flash = make_flash()
        new = make_app(ver=b"mcu0_005_000", size=24001, seed=9)       # an odd length
        f = os.path.join(TMP, "mcu0_120_G32-mcu0_005_000.bin")
        put(f, new)
        c = self.chip(flash)
        r = mcu(c, "flash", f)
        self.assertEqual(r.kv["app"], "mcu0_005_000")
        now = c.now()
        self.assertEqual(now[0x3000 : 0x3000 + 24000], new[:24000])
        self.assertEqual(now[:0x3000], flash[:0x3000])                # the loader is never written

    def test_flash_into_chip_without_program(self):
        flash = bytearray(make_flash())
        flash[0x3000:] = b"\xff" * (len(flash) - 0x3000)
        f = os.path.join(TMP, "mcu0_120_G32-mcu0_004_000.bin")
        put(f, make_app())
        c = self.chip(bytes(flash))
        self.assertEqual(mcu(c, "info").kv["app"], "")
        r = mcu(c, "flash", f)
        self.assertEqual(c.now(), make_flash())

    def test_flash_wrong_chip_refused(self):
        flash = make_flash()
        f = os.path.join(TMP, "noz0_120_G30-noz0_003_000.bin")
        put(f, make_app(ver=b"noz0_003_000"))
        c = self.chip(flash)
        r = mcu(c, "flash", f, ok=False)
        self.assertEqual(r.returncode, 5)
        self.assertIn("program for noz0", r.stderr)
        self.assertEqual(mcu(c, "info").kv["app"], "mcu0_004_000")

    def test_flash_other_board_revision_refused(self):
        f = os.path.join(TMP, "mcu0_110_G32-mcu0_004_000.bin")
        put(f, make_app())
        c = self.chip(make_flash())
        r = mcu(c, "flash", f, ok=False)
        self.assertEqual(r.returncode, 5)
        self.assertIn("another board revision", r.stderr)

    def test_flash_not_a_program_refused(self):
        f = os.path.join(TMP, "junk.bin")
        put(f, os.urandom(5000))
        c = self.chip(make_flash())
        self.assertEqual(mcu(c, "flash", f, ok=False).returncode, 5)

    def test_flash_from_saved_image(self):
        """A whole-flash image, as backup saves it: its program part is written."""
        old = make_flash()
        other = make_flash(ver=b"mcu0_003_000", seed=11)
        f = os.path.join(TMP, "saved.bin")
        put(f, other)
        c = self.chip(old)
        mcu(c, "flash", f)
        self.assertEqual(c.now(), other)

    def test_repair_after_reader_left(self):
        flash = make_flash()
        c = self.chip(flash)
        out = os.path.join(TMP, "left.bin")
        r = mcu(c, "backup", "--out", out, "--keep-reader")
        self.assertEqual(r.kv["reader"], "left")
        self.assertEqual(get(out), flash)
        mcu(c, "repair", out)
        self.assertEqual(c.now(), flash)

    def test_reader_that_hangs_needs_power(self):
        """Wrong register layout: the reader never ends. The chip comes back with its power."""
        flash = make_flash()
        c = self.chip(flash)
        p = subprocess.Popen([TOOL, "--tty", c.tty, "--no-busy-check", "--no-hw", "--reset", "none", "--wait", "30",
                              "backup", "--out", os.path.join(TMP, "hang.bin"), "--usart", "0x40004400", "--usart-style", "e23", "--flash-kib", "64"],
                             stderr=subprocess.PIPE, text=True)
        time.sleep(14)       # past the time the reader is given to bring the chip back by itself
        c.power()
        err = p.communicate(timeout=60)[1]
        self.assertEqual(p.returncode, 4)
        self.assertIn("Switch the printer's power off and on", err)
        self.assertIn("sent nothing", err)
        f = os.path.join(TMP, "mcu0_120_G32-mcu0_004_000.bin")       # writing the program again mends it
        put(f, make_app())
        mcu(c, "flash", f)
        self.assertEqual(c.now(), flash)

    def test_scan(self):
        a = self.chip(make_flash())
        b = self.chip(make_flash(lid=b"noz0_120_G30", ver=b"noz0_003_000", sp=0x20008000))
        r = subprocess.run([TOOL, "--port", "mcu0=" + a.tty, "--port", "noz0=" + b.tty, "--port", "bed0=/dev/null/none",
                            "--no-busy-check", "--no-hw", "--reset", "none", "--wait", "0", "scan"], capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("loader=mcu0_120_G32", r.stdout)
        self.assertIn("loader=noz0_120_G30", r.stdout)
        self.assertEqual(r.stdout.count("chip="), 2)


if __name__ == "__main__":
    unittest.main()
