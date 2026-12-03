# SPDX-License-Identifier: MIT
"""The serial transport (--tty), with a pseudo terminal as the cable: the daemon gets the
slave's name, the test is the host on the master."""
import hashlib
import os
import select
import socket
import struct
import subprocess
import sys
import time
import unittest

from harness import CLSE, CNXN, FEATURES, OKAY, OPEN, V_NEW, V_OLD, WRTE, Daemon, Raw, descendants_of, pack, wait_for


class Cable:
    """the master of a pseudo terminal, with the few socket calls Raw uses"""

    def __init__(self):
        self.fd, slave = os.openpty()
        self.name = os.ttyname(slave)
        os.close(slave)  # nobody but the daemon has the line open
        os.set_blocking(self.fd, False)
        self.timeout = 5.0

    def settimeout(self, t):
        self.timeout = t

    def recv(self, n):
        end = time.time() + self.timeout
        while True:
            left = end - time.time()
            if left <= 0:
                raise socket.timeout()
            if select.select([self.fd], [], [], min(left, 0.05))[0]:
                try:
                    b = os.read(self.fd, n)
                    if b:
                        return b
                except BlockingIOError:
                    pass
                except OSError:      # EIO: nobody has the other end open (yet)
                    time.sleep(0.02)

    def sendall(self, data):
        while data:
            select.select([], [self.fd], [], 5)
            try:
                data = data[os.write(self.fd, data):]
            except BlockingIOError:
                pass

    def close(self):
        os.close(self.fd)


def sync_req(name, path):
    p = path.encode()
    return name + struct.pack("<I", len(p)) + p


class Tty(unittest.TestCase):
    def setUp(self):
        self.cable = Cable()
        self.options = getattr(self, "options", "")
        self.d = Daemon("--tty", self.cable.name + self.options, **getattr(self, "daemon_kw", {"tcp": False}))
        self.r = Raw(sock=self.cable)

    def tearDown(self):
        self.d.remove()
        self.cable.close()

    def announce(self, seconds=5.0):
        """the daemon's unasked CNXN"""
        self.cable.settimeout(seconds)
        command, v, m, banner = self.r.recv()
        self.cable.settimeout(5.0)
        self.assertEqual(command, CNXN)
        return v, m, banner

    def drain(self, seconds=0.3):
        """whole messages that are already on their way"""
        got = []
        while True:
            self.cable.settimeout(seconds)
            try:
                got.append(self.r.recv())
            except socket.timeout:
                self.cable.settimeout(5.0)
                return got

    def hello(self, version=V_NEW):
        """as a host does it: wait for the daemon, then say CNXN, take its answer"""
        self.announce()
        self.r.send(CNXN, version, 1 << 20, b"host::features=" + FEATURES.encode(), checksum=True)
        # answers and announcements are both CNXN: the last one that comes is the answer
        got = [m for m in self.drain(0.5) if m[0] == CNXN]
        self.assertTrue(got, "no answer to CNXN")
        command, v, m, banner = got[-1]
        self.r.version, self.r.maxdata, self.r.banner = v, m, banner
        self.r.checksum = v < V_NEW
        return v, m, banner

    def run_command(self, command):
        s = self.r.open("shell:" + command)
        self.assertIsNotNone(s)
        return s.read_all()

    def push(self, path, body):
        s = self.r.open("sync:")
        msg = sync_req(b"SEND", path + ",33188")
        for i in range(0, len(body), 60000):
            msg += b"DATA" + struct.pack("<I", len(body[i:i + 60000])) + body[i:i + 60000]
        msg += b"DONE" + struct.pack("<I", 1700000000)
        for i in range(0, len(msg), self.r.maxdata):
            s.write(msg[i:i + self.r.maxdata])
        self.assertEqual(s.read(8), b"OKAY\0\0\0\0")
        s.write(sync_req(b"QUIT", ""))
        s.close()
        self.drain(0.2)

    def pull(self, path):
        s = self.r.open("sync:")
        s.write(sync_req(b"RECV", path))
        out = b""
        while True:
            h = s.read(8)
            if h[:4] == b"DONE":
                break
            self.assertEqual(h[:4], b"DATA")
            out += s.read(struct.unpack("<I", h[4:])[0])
        s.write(sync_req(b"QUIT", ""))
        s.close()
        self.drain(0.2)
        return out

    # ---- the tests ----

    def test_daemon_speaks_first(self):
        t0 = time.time()
        v, m, banner = self.announce()
        self.assertEqual((v, m), (V_NEW, 16384))
        self.assertRegex(banner, b"^device::nocry\\.instance=[0-9a-f]{32};features=")
        # and again while nobody answers, about every two seconds
        v2, m2, banner2 = self.announce(4.0)
        self.assertEqual(banner2, banner)
        self.assertGreater(time.time() - t0, 1.0)
        log = self.d.log_text()
        self.assertIn("open, raw", log)

    def test_shell_and_files(self):
        v, m, banner = self.hello()
        self.assertEqual((v, m), (V_NEW, 16384))      # small messages on a line, whatever the host offers
        self.assertEqual(self.run_command("echo over the wire"), b"over the wire\n")
        s = self.r.open("shell,v2,raw:echo out; echo err >&2; exit 7")
        data = s.read_all()
        self.assertIn(b"\x01\x04\0\0\0out\n", data)
        self.assertIn(b"\x02\x04\0\0\0err\n", data)
        self.assertTrue(data.endswith(b"\x03\x01\0\0\0\x07"))
        # every byte value both ways, in pieces as large as the transport takes: nothing is
        # translated on the line (no CR/LF, no XON/XOFF, no eighth bit lost)
        body = bytes(range(256)) * 4096 + os.urandom(3 << 20)
        path = os.path.join(self.d.dir, "pushed.bin")
        t0 = time.time()
        self.push(path, body)
        t1 = time.time()
        with open(path, "rb") as f:
            self.assertEqual(hashlib.sha256(f.read()).digest(), hashlib.sha256(body).digest())
        back = self.pull(path)
        t2 = time.time()
        self.assertEqual(hashlib.sha256(back).digest(), hashlib.sha256(body).digest())
        sys.stderr.write("(tty over a pty: push %.1f MiB/s, pull %.1f MiB/s) " % (len(body) / (t1 - t0) / 1048576, len(body) / (t2 - t1) / 1048576))

    def test_noise_before_the_host(self):
        self.announce()
        # a kernel's console line, bytes that look like the start of a message, the tail of one
        noise = b"[    1.234567] random: crng init done\r\n" + pack(WRTE, 1, 2, b"x" * 40)[:30] + b"CNXN" + os.urandom(500)
        self.r.s.sendall(noise)
        self.r.send(CNXN, V_NEW, 1 << 20, b"host::", checksum=True)
        got = [m for m in self.drain(0.5) if m[0] == CNXN]
        self.assertTrue(got)
        self.r.checksum = False
        self.assertEqual(self.run_command("echo in step"), b"in step\n")
        self.assertIsNone(self.d.proc.poll())

    def test_host_starts_over(self):
        self.hello()
        s = self.r.open("shell:sleep 300")
        self.assertIsNotNone(s)
        self.assertTrue(wait_for(lambda: any(n == "sleep" for _, _, n in descendants_of(self.d.pid))))
        # no hang-up on a serial line: the host just says CNXN again
        self.r.send(CNXN, V_NEW, 1 << 20, b"host::", checksum=True)
        got = self.drain(0.5)
        self.assertEqual([m[0] for m in got if m[0] == CNXN][-1:], [CNXN])
        self.assertTrue(wait_for(lambda: not any(n == "sleep" for _, _, n in descendants_of(self.d.pid))), "the old session's command lives on")
        self.assertEqual(self.run_command("echo second session"), b"second session\n")
        self.assertIn("session over", self.d.log_text())

    def test_bad_header_ends_the_session_not_the_line(self):
        self.hello()
        s = self.r.open("shell:sleep 300")
        self.assertIsNotNone(s)
        self.assertTrue(wait_for(lambda: any(n == "sleep" for _, _, n in descendants_of(self.d.pid))))
        self.r.s.sendall(b"\xff" * 100)        # bytes got lost or garbled on the cable
        # the daemon says CNXN again by itself: the session is over, the line is not
        got = self.drain(1.5)
        self.assertIn(CNXN, [m[0] for m in got])
        self.assertTrue(wait_for(lambda: not any(n == "sleep" for _, _, n in descendants_of(self.d.pid))))
        self.r.send(CNXN, V_NEW, 1 << 20, b"host::", checksum=True)
        self.assertIn(CNXN, [m[0] for m in self.drain(0.5)])
        self.assertEqual(self.run_command("echo back"), b"back\n")
        self.assertIsNone(self.d.proc.poll())
        self.assertNotRegex(self.d.log_text(), r"tty [^:]*: (closed|gone)")     # the line was never let go of

    def test_message_that_stops_half_way(self):
        self.hello()
        # a header that promises a payload which never comes
        self.r.s.sendall(pack(WRTE, 1, 1, b"x" * 1000)[:24 + 10])
        t0 = time.time()
        self.cable.settimeout(8.0)
        command = self.r.recv()[0]
        self.assertEqual(command, CNXN)
        self.assertGreater(time.time() - t0, 1.5)
        self.assertIn("stopped half way", self.d.log_text())
        self.r.send(CNXN, V_NEW, 1 << 20, b"host::", checksum=True)
        self.assertIn(CNXN, [m[0] for m in self.drain(0.5)])
        self.assertEqual(self.run_command("echo again"), b"again\n")

    def test_line_somebody_else_has(self):
        self.d.stop()
        cable = Cable()
        # a getty, as it were: another process with the line open
        other = subprocess.Popen(["sleep", "300"], stdin=open(cable.name, "rb"))
        d = Daemon("--tty", cable.name, tcp=False)
        try:
            self.assertTrue(wait_for(lambda: "has it open" in d.log_text(), 5), d.log_text())
            self.assertIn("process %d has it open" % other.pid, d.log_text())
            other.kill()
            other.wait()
            r = Raw(sock=cable)
            cable.settimeout(5.0)
            self.assertEqual(r.recv()[0], CNXN)   # taken once it is free
        finally:
            other.kill()
            other.wait()
            d.remove()
            cable.close()

    def test_parent_keeps_the_line_open(self):
        # a service loop holds the line so that it is never closed between two daemons
        self.d.stop()
        cable = Cable()
        held = os.open(cable.name, os.O_RDWR | os.O_NOCTTY)     # this process starts the daemon
        try:
            for _ in range(2):
                d = Daemon("--tty", cable.name, tcp=False)
                r = Raw(sock=cable)
                cable.settimeout(5.0)
                self.assertEqual(r.recv()[0], CNXN, d.log_text())
                self.assertNotIn("has it open", d.log_text())
                d.remove()
        finally:
            os.close(held)
            cable.close()


class TtyChecksum(Tty):
    options = ",checksum"

    def test_daemon_speaks_first(self):
        v, m, banner = self.announce()
        self.assertEqual(v, V_OLD)                 # the version whose payloads carry checksums

    def test_wrong_checksum_ends_the_session(self):
        v, m, banner = self.hello(V_NEW)
        self.assertEqual(v, V_OLD)
        self.assertTrue(self.r.checksum)
        self.assertEqual(self.run_command("echo checked"), b"checked\n")   # Stream checks the daemon's sums
        s = self.r.open("shell:cat")
        self.r.send(WRTE, s.local, s.remote, b"a byte went missing", check=12345)
        got = self.drain(1.5)
        self.assertIn(CNXN, [m[0] for m in got])
        self.assertIn("checksum wrong", self.d.log_text())
        self.r.send(CNXN, V_NEW, 1 << 20, b"host::", checksum=True)
        self.assertIn(CNXN, [m[0] for m in self.drain(0.5)])
        self.assertEqual(self.run_command("echo after"), b"after\n")


class TtyAndTcp(Tty):
    daemon_kw = {"tcp": True}

    def test_one_daemon_two_ways(self):
        v, m, banner = self.hello()
        net = Raw(self.d.port)
        nv, nm, nbanner = net.hello()
        # the same identity on both, so a host knows the port belongs to the daemon on its line
        self.assertEqual(banner.split(b";")[0], nbanner.split(b";")[0])
        self.assertRegex(banner, b"^device::nocry\\.instance=[0-9a-f]{32};")
        # a push over the network that breaks off does nothing to the line's session
        long_shell = self.r.open("shell:cat")
        self.assertIsNotNone(long_shell)
        path = os.path.join(self.d.dir, "kept.txt")
        with open(path, "wb") as f:
            f.write(b"what was there before")
        s = net.open("sync:")
        s.write(sync_req(b"SEND", path + ",33188") + b"DATA" + struct.pack("<I", 60000) + b"n" * 60000)
        self.assertTrue(wait_for(lambda: [n for n in os.listdir(self.d.dir) if n.startswith(".kept.txt.")]))
        net.close()                                  # the network drops in the middle
        self.assertTrue(wait_for(lambda: not [n for n in os.listdir(self.d.dir) if n.startswith(".kept.txt.")], 5))
        with open(path, "rb") as f:
            self.assertEqual(f.read(), b"what was there before")     # not half of the new one
        long_shell.write(b"still talking\n")
        self.assertEqual(long_shell.read(14), b"still talking\n")
        # and the other way round: the line's session ends, the network's goes on
        net = Raw(self.d.port)
        net.hello()
        ns = net.open("shell:cat")
        self.r.send(CNXN, V_NEW, 1 << 20, b"host::", checksum=True)
        self.drain(0.5)
        ns.write(b"network too\n")
        self.assertEqual(ns.read(12), b"network too\n")
        net.close()

    # the inherited tests ran in Tty already
    test_daemon_speaks_first = test_shell_and_files = test_noise_before_the_host = test_host_starts_over = None
    test_bad_header_ends_the_session_not_the_line = test_message_that_stops_half_way = test_line_somebody_else_has = None
    test_parent_keeps_the_line_open = None


# the checksum class repeats only what differs
for _n in ("test_shell_and_files", "test_noise_before_the_host", "test_host_starts_over",
           "test_bad_header_ends_the_session_not_the_line", "test_message_that_stops_half_way", "test_line_somebody_else_has",
           "test_parent_keeps_the_line_open"):
    setattr(TtyChecksum, _n, None)
