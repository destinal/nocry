# SPDX-License-Identifier: MIT
"""The daemon and a client that speaks the transport protocol itself: a host of 2013 (protocol
version 0x01000000, payloads of 4096, checksums), wrong and hostile messages, hosts that vanish,
and how the daemon starts."""
import os
import socket
import struct
import subprocess
import time
import unittest

from harness import (CLSE, CNXN, DAEMON, FEATURES, OKAY, OPEN, V_NEW, V_OLD, WRTE, Daemon, Raw, cmd, descendants_of,
                     free_port, pack, wait_for)


def req(name, path):
    p = path.encode() if isinstance(path, str) else path
    return name + struct.pack("<I", len(p)) + p


def shell_packets(data):
    """the shell protocol: [(id, bytes)]"""
    out = []
    while data:
        kind, n = struct.unpack_from("<BI", data)
        out.append((kind, data[5:5 + n]))
        data = data[5 + n:]
    return out


class RawProtocol(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.d = Daemon()

    @classmethod
    def tearDownClass(cls):
        cls.d.remove()

    def raw(self, **kw):
        r = Raw(self.d.port)
        self.addCleanup(r.close)
        if kw.pop("hello", True):
            r.hello(**kw)
        return r

    def alive(self):
        r = Raw(self.d.port)
        r.hello()
        s = r.open("shell:echo alive")
        out = s.read_all()
        r.close()
        self.assertEqual(out, b"alive\n")

    def no_leftovers(self):
        self.assertTrue(wait_for(lambda: not descendants_of(self.d.pid), 5), descendants_of(self.d.pid))

    # ---- a host of 2013 ----

    def test_old_host(self):
        r = self.raw(version=V_OLD, maxdata=4096, banner=b"host::\0")
        self.assertEqual((r.version, r.maxdata), (V_OLD, 4096))
        # a C string, as such hosts read it, and the same properties as for anyone
        self.assertRegex(r.banner, b"^device::nocry\\.instance=[0-9a-f]{32};features=" + FEATURES.encode() + b";\\0$")
        self.assertEqual(r.last_check, sum(r.banner))
        # a shell command: output in pieces of at most 4096, each with its checksum (Stream.pump checks)
        s = r.open("shell:head -c 100000 /dev/zero | tr '\\0' 'x'; echo; echo end")
        out = s.read_all()
        self.assertEqual(out, b"x" * 100000 + b"\nend\n")
        self.assertLessEqual(max(s.sizes), 4096)
        self.assertGreaterEqual(len(s.sizes), 25)
        # the interactive shell of that time: a terminal, and what is typed comes back
        s = r.open("shell:")
        s.write(b"echo $((6*7)) && exit\n")
        out = s.read_all()
        self.assertIn(b"42\r\n", out)
        # files, first version of sync, 4096 at a time
        path = os.path.join(self.d.dir, "old host.bin")
        body = os.urandom(150000)
        s = r.open("sync:")
        msg = req(b"SEND", path + ",33188")
        for i in range(0, len(body), 60000):
            msg += b"DATA" + struct.pack("<I", len(body[i:i + 60000])) + body[i:i + 60000]
        msg += b"DONE" + struct.pack("<I", 1400000000)
        for i in range(0, len(msg), 4096):
            s.write(msg[i:i + 4096])
        self.assertEqual(s.read(8), b"OKAY\0\0\0\0")
        with open(path, "rb") as f:
            self.assertEqual(f.read(), body)
        self.assertEqual(int(os.stat(path).st_mtime), 1400000000)
        s.write(req(b"STAT", path))
        self.assertEqual(s.read(16), b"STAT" + struct.pack("<3I", 0o100644, 150000, 1400000000))
        s.write(req(b"STAT", path + ".none"))
        self.assertEqual(s.read(16), b"STAT" + bytes(12))
        s.write(req(b"RECV", path))
        got = b""
        while True:
            h = s.read(8)
            if h[:4] == b"DONE":
                break
            self.assertEqual(h[:4], b"DATA")
            n = struct.unpack("<I", h[4:])[0]
            self.assertLessEqual(n, 65536)
            got += s.read(n)
        self.assertEqual(got, body)
        s.write(req(b"LIST", self.d.dir))
        names = {}
        while True:
            h = s.read(20)
            if h[:4] == b"DONE":
                break
            self.assertEqual(h[:4], b"DENT")
            mode, size, mtime, n = struct.unpack("<4I", h[4:])
            names[s.read(n).decode()] = (mode, size)
        self.assertEqual(names["old host.bin"], (0o100644, 150000))
        self.assertIn("home", names)
        s.write(b"QUIT\0\0\0\0")
        self.assertEqual(s.read_all(), b"")
        self.assertLessEqual(max(s.sizes), 4096)
        self.no_leftovers()

    def test_old_host_wrong_checksum(self):
        r = self.raw(version=V_OLD, maxdata=4096, banner=b"host::\0")
        r.send(OPEN, 1, 0, b"shell:echo x\0", check=12345)
        self.assertTrue(r.closed())
        self.alive()

    def test_new_host_needs_no_checksum(self):
        r = self.raw()
        self.assertFalse(r.checksum)
        r.send(OPEN, 1, 0, b"shell:echo x\0", check=12345)  # whatever is there is not looked at
        self.assertEqual(r.recv()[0], OKAY)
        command, _, _, data = r.recv()
        self.assertEqual((command, data, r.last_check), (WRTE, b"x\n", 0))

    def test_versions_in_between(self):
        # a host that offers less than we have gets what it offers; one from the future gets ours
        r = self.raw(version=V_OLD, maxdata=256 * 1024, banner=b"host::features=shell_v2")
        self.assertEqual((r.version, r.maxdata), (V_OLD, 256 * 1024))
        r = self.raw(version=0x01000009, maxdata=64 << 20)
        self.assertEqual((r.version, r.maxdata), (V_NEW, 1 << 20))

    # ---- flow control ----

    def test_one_write_at_a_time(self):
        r = self.raw()
        s = r.open("exec:cat /dev/zero")
        command, arg0, arg1, data = r.recv()
        self.assertEqual(command, WRTE)
        self.assertLessEqual(len(data), r.maxdata)
        self.assertTrue(r.quiet(0.5))  # nothing more until it is acknowledged
        for i in range(5):
            r.send(OKAY, s.local, s.remote)
            self.assertEqual(r.recv()[0], WRTE)
            self.assertTrue(r.quiet(0.1))
        s.close()
        self.no_leftovers()

    def test_write_is_acknowledged_when_taken(self):
        r = self.raw()
        s = r.open("exec:sleep 1; cat > /dev/null")
        # more than a socket holds while nothing reads: the OKAY waits for the reader
        r.send(WRTE, s.local, s.remote, b"z" * (1 << 20))
        self.assertTrue(r.quiet(0.4))
        self.assertEqual(r.recv()[:3], (OKAY, s.remote, s.local))
        s.close()
        self.no_leftovers()

    def test_second_write_too_early(self):
        r = self.raw()
        s = r.open("exec:sleep 5")
        r.s.sendall(pack(WRTE, s.local, s.remote, b"a" * (1 << 20), checksum=False) * 2)
        self.assertTrue(r.closed())
        self.no_leftovers()
        self.alive()

    def test_host_closes_on_a_service_that_does_not_read(self):
        r = self.raw()
        s = r.open("exec:sleep 120")
        r.send(WRTE, s.local, s.remote, b"z" * (1 << 20))  # more than the socket to it holds
        s.close()
        # what was written is still offered to the service for a while (10 s), then it is hung up
        time.sleep(2)
        self.assertTrue(descendants_of(self.d.pid))
        self.assertTrue(wait_for(lambda: not descendants_of(self.d.pid), 15), descendants_of(self.d.pid))
        self.assertEqual(r.open("shell:echo on we go").read_all(), b"on we go\n")

    def test_big_payloads_both_ways(self):
        r = self.raw()
        s = r.open("exec:cat")
        body = os.urandom(1 << 20)
        for i in range(3):
            s.write(body)  # the largest there is
            self.assertEqual(s.read(len(body)), body)
        s.close()
        self.no_leftovers()

    # ---- wrong and hostile ----

    def test_before_hello(self):
        r = self.raw(hello=False)
        r.send(OPEN, 1, 0, b"shell:echo x\0")
        r.send(WRTE, 1, 1, b"x")
        self.assertTrue(r.quiet(0.3))  # ignored, as the protocol says
        r.hello()
        self.assertEqual(r.open("shell:echo y").read_all(), b"y\n")

    def test_bad_headers_close(self):
        for what in ("magic", "command", "length", "length before hello", "garbage", "http"):
            r = self.raw(hello=what not in ("length before hello", "garbage", "http"))
            if what == "magic":
                r.send(OPEN, 1, 0, b"shell:\0", magic=0x12345678)
            elif what == "command":
                r.send(cmd(b"XXXX"), 1, 0, b"")
            elif what == "length":
                r.s.sendall(pack(WRTE, 1, 1, b"", length=(1 << 20) + 1))
            elif what == "length before hello":
                r.s.sendall(pack(CNXN, V_NEW, 1 << 20, b"", length=4097))
            elif what == "garbage":
                r.s.sendall(os.urandom(4096))
            else:
                r.s.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
            self.assertTrue(r.closed(), what)
        r = self.raw(hello=False)
        r.send(CNXN, 0x00ff0000, 4096, b"host::\0")
        self.assertTrue(r.closed())
        r = self.raw(hello=False)
        r.send(CNXN, V_OLD, 100, b"host::\0")
        self.assertTrue(r.closed())
        self.alive()

    def test_unknown_streams_are_ignored(self):
        r = self.raw()
        s = r.open("exec:cat")
        r.send(WRTE, 77, 12345, b"nobody")
        r.send(OKAY, 77, 12345)
        r.send(CLSE, 77, 12345)
        r.send(WRTE, 77, s.remote, b"wrong sender")  # our stream, not this host stream's
        r.send(CLSE, 77, s.remote)
        r.send(OPEN, 0, 0, b"exec:cat\0")
        r.send(cmd(b"SYNC"), 1, 2)
        r.send(cmd(b"AUTH"), 2, 0, b"signature")
        r.send(cmd(b"STLS"), 1, 0)
        self.assertTrue(r.quiet(0.3))
        s.write(b"still mine")
        self.assertEqual(s.read(10), b"still mine")
        s.close()

    def test_services(self):
        r = self.raw()
        for name in ("", "nothing", "shell", "shellx:", "sync", "sync:x", "root:", "jdwp:1", "tcp:0", "tcp:99999", "tcp:80:example.invalid",
                     "localabstract:", "dev:/dev/null", "framebuffer:", "shell,v2,raw", "exec"):
            self.assertIsNone(r.open(name), name)
        r.send(OPEN, 500, 0, b"shell:echo a\0echo b\0")  # a name with a zero byte inside
        self.assertEqual(r.recv()[:3], (CLSE, 0, 500))
        # with and without the terminating zero
        self.assertEqual(r.open("shell:echo a", terminate=False).read_all(), b"a\n")
        # arguments of the shell service, known and not
        s = r.open("shell,raw:echo $TERM")
        self.assertEqual(s.read_all(), b"dumb\n")
        s = r.open("shell,TERM=vt220,raw:echo $TERM")
        self.assertEqual(s.read_all(), b"vt220\n")
        s = r.open("shell,pty:echo $TERM; tty")
        self.assertRegex(s.read_all(), rb"^xterm\r\n/dev/pts/\d+\r\n$")
        s = r.open("shell,something-new,raw:echo ok")
        self.assertEqual(s.read_all(), b"ok\n")
        # the shell protocol: stdout, stderr and the exit status as packets
        s = r.open("shell,v2,raw:echo out; echo err >&2; exit 9")
        packets = shell_packets(s.read_all())
        self.assertEqual(sorted(packets), [(1, b"out\n"), (2, b"err\n"), (3, b"\x09")])
        self.assertEqual(packets[-1][0], 3)
        # stdin, its end, and packets a later client might send
        s = r.open("shell,v2,raw:cat; echo eof")
        s.write(struct.pack("<BI", 0, 5) + b"hello" + struct.pack("<BI", 77, 3) + b"new" + struct.pack("<BI", 5, 10) + b"30x100,0x0")
        s.write(struct.pack("<BI", 0, 0) + struct.pack("<BI", 4, 0))
        packets = shell_packets(s.read_all())
        self.assertEqual(b"".join(d for k, d in packets if k == 1), b"helloeof\n")
        self.assertEqual(packets[-1], (3, b"\0"))
        self.assertEqual({k for k, d in packets}, {1, 3})
        # a terminal with a size
        s = r.open("shell,v2,TERM=vt100,pty:")
        # (one write for both packets, and a later one cut in two: packets need not match writes)
        s.write(struct.pack("<BI", 5, 13) + b"33x111,10x20\0" + struct.pack("<BI", 0, 11) + b"stty size; ")
        s.write(struct.pack("<BI", 0, 19) + b"echo $T")
        s.write(b"ERM; exit 6\n")
        out = s.read_all()
        packets = shell_packets(out)
        self.assertIn(b"33 111\r\nvt100\r\n", b"".join(d for k, d in packets if k == 1))
        self.assertEqual(packets[-1], (3, b"\x06"))
        self.assertEqual({k for k, d in packets}, {1, 3})  # a terminal has no separate stderr
        self.no_leftovers()

    def test_stream_limit(self):
        r = self.raw()
        streams = [r.open("exec:cat") for i in range(64)]
        self.assertTrue(all(streams))
        self.assertIsNone(r.open("exec:cat"))
        streams[10].close()
        time.sleep(0.1)
        s = r.open("shell:echo room again")
        self.assertEqual(s.read_all(), b"room again\n")
        # a new hello closes them all
        r.hello()
        self.no_leftovers()
        self.assertEqual(r.open("shell:echo fresh").read_all(), b"fresh\n")

    def test_host_vanishes(self):
        for service in ("shell:", "shell:cat", "shell,v2,pty:", "shell,v2,raw:sleep 60", "exec:sleep 61", "sync:", "shell:cat /dev/zero"):
            r = Raw(self.d.port)
            r.hello()
            self.assertTrue(r.open(service))
            if service == "sync:":
                pass
            self.assertTrue(wait_for(lambda: descendants_of(self.d.pid)))
            r.s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))  # a reset, not a goodbye
            r.close()
            self.no_leftovers()
        # in the middle of a message
        r = Raw(self.d.port)
        r.hello()
        r.s.sendall(pack(WRTE, 1, 1, b"x" * 1000)[:500])
        r.close()
        r = Raw(self.d.port)
        r.s.sendall(b"CNXN\x01")
        r.close()
        self.alive()

    def test_too_many_hosts(self):
        hosts = []
        try:
            for i in range(16):
                r = Raw(self.d.port)
                r.hello()
                hosts.append(r)
            extra = Raw(self.d.port)
            hosts.append(extra)
            self.assertTrue(extra.closed())
            self.assertEqual(hosts[15].open("shell:echo sixteenth").read_all(), b"sixteenth\n")
        finally:
            for r in hosts:
                r.close()
        time.sleep(0.2)
        self.alive()

    def test_slow_host_does_not_grow_the_daemon(self):
        r = self.raw()
        for i in range(40):
            r.send(OPEN, 100 + i, 0, b"exec:cat /dev/zero\0")
        time.sleep(1.5)  # we read nothing; forty services want to send without end

        def rss():
            with open("/proc/%d/status" % self.d.pid) as f:
                return int([x for x in f if x.startswith("VmRSS")][0].split()[1])

        a = rss()
        time.sleep(1.0)
        self.assertLess(rss(), a + 2048)
        self.assertLess(rss(), 64 * 1024)  # kB
        r.close()
        self.no_leftovers()

    # ---- sync, what the stock client never sends ----

    def test_sync_edges(self):
        r = self.raw()
        d = self.d.dir

        def sync():
            return r.open("sync:")

        s = sync()
        s.write(b"WHAT" + struct.pack("<I", 1) + b"x")
        self.assertEqual(s.read(8)[:4], b"FAIL")
        s.read_all()
        s = sync()
        s.write(b"STAT" + struct.pack("<I", 5000))
        self.assertEqual(s.read(4), b"FAIL")
        s.read_all()
        s = sync()
        s.write(req(b"SEND", d + "/no-mode"))
        self.assertEqual(s.read(4), b"FAIL")
        s.read_all()
        # stat of the second version: the error as a number, and following a link or not
        os.symlink("nowhere", d + "/dangling")
        s = sync()
        s.write(req(b"STA2", d + "/dangling"))
        self.assertEqual(s.read(72), b"STA2" + struct.pack("<I", 2) + bytes(64))
        s.write(req(b"LST2", d + "/dangling"))
        st = s.read(72)
        self.assertEqual(struct.unpack_from("<II", st), (cmd(b"LST2"), 0))
        self.assertEqual(struct.unpack_from("<I", st, 24)[0] & 0o170000, 0o120000)
        s.write(req(b"STA2", d + "/home/x/y"))
        self.assertEqual(struct.unpack_from("<I", s.read(72), 4)[0], 2)
        s.write(req(b"STA2", "/proc/self/environ/x"))
        self.assertEqual(struct.unpack_from("<I", s.read(72), 4)[0], 20)  # ENOTDIR
        # a listing of what is not a directory: empty, in both versions
        s.write(req(b"LIST", d + "/none"))
        self.assertEqual(s.read(20), b"DONE" + bytes(16))
        s.write(req(b"LIS2", d + "/none"))
        self.assertEqual(s.read(76), b"DONE" + bytes(72))
        # second version of send and receive: plain works, compression is refused, a dry run writes nothing
        s.write(req(b"SND2", d + "/v2.bin") + b"SND2" + struct.pack("<II", 0o100600, 0) + b"DATA" + struct.pack("<I", 4) + b"abcd" + b"DONE" + struct.pack("<I", 1234567890))
        self.assertEqual(s.read(8), b"OKAY\0\0\0\0")
        self.assertEqual(os.stat(d + "/v2.bin").st_mode & 0o777, 0o600)
        s.write(req(b"RCV2", d + "/v2.bin") + b"RCV2" + struct.pack("<I", 0))
        self.assertEqual(s.read(20), b"DATA" + struct.pack("<I", 4) + b"abcd" + b"DONE\0\0\0\0")
        for flag in (1, 2, 4):
            s.write(req(b"SND2", d + "/v2c.bin") + b"SND2" + struct.pack("<II", 0o100600, flag) + b"DATA" + struct.pack("<I", 4) + b"abcd" + b"DONE" + struct.pack("<I", 0))
            self.assertEqual(s.read(4), b"FAIL")
            n = struct.unpack("<I", s.read(4))[0]
            self.assertIn(b"compress", s.read(n))
            self.assertFalse(os.path.exists(d + "/v2c.bin"))
            s.write(req(b"RCV2", d + "/v2.bin") + b"RCV2" + struct.pack("<I", flag))
            self.assertEqual(s.read(4), b"FAIL")
            s.read(struct.unpack("<I", s.read(4))[0])
        s.write(req(b"SND2", d + "/dry.bin") + b"SND2" + struct.pack("<II", 0o100600, 0x80000000) + b"DATA" + struct.pack("<I", 4) + b"abcd" + b"DONE" + struct.pack("<I", 0))
        self.assertEqual(s.read(8), b"OKAY\0\0\0\0")
        self.assertFalse(os.path.exists(d + "/dry.bin"))
        # a symbolic link is sent as its target; an existing file keeps its place when the send fails
        s.write(req(b"SEND", d + "/made/link,%d" % 0o120777) + b"DATA" + struct.pack("<I", 9) + b"../v2.bin" + b"DONE" + struct.pack("<I", 1234567890))
        self.assertEqual(s.read(8), b"OKAY\0\0\0\0")
        self.assertEqual(os.readlink(d + "/made/link"), "../v2.bin")
        self.assertEqual(int(os.lstat(d + "/made/link").st_mtime), 1234567890)
        s.write(req(b"SEND", d + "/made,33188") + b"DATA" + struct.pack("<I", 1) + b"x" + b"DONE" + struct.pack("<I", 0))
        self.assertEqual(s.read(4), b"FAIL")
        n = struct.unpack("<I", s.read(4))[0]
        self.assertIn(b"Is a directory", s.read(n))
        self.assertTrue(os.path.isdir(d + "/made"))
        # a chunk larger than the protocol has: refused, the stream ends
        s.write(req(b"SEND", d + "/huge,33188") + b"DATA" + struct.pack("<I", 65537))
        self.assertEqual(s.read(4), b"FAIL")
        s.read_all()
        self.assertFalse(os.path.exists(d + "/huge"))
        self.no_leftovers()


class Starting(unittest.TestCase):
    def run_daemon(self, *args):
        return subprocess.run([DAEMON] + list(args), capture_output=True, text=True, timeout=10, stdin=subprocess.DEVNULL)

    def test_nothing_by_default(self):
        # a build with DEFAULT_ARGS (make DEFAULT_ARGS=...) serves something without arguments
        if "without arguments:" not in self.run_daemon("--version").stdout:
            r = self.run_daemon()
            self.assertEqual(r.returncode, 2)
            self.assertIn("nothing to serve", r.stderr)
        for bad in (["--tcp", "5555"], ["--tcp", "localhost:5555"], ["--tcp", "127.0.0.1:0"], ["--tcp", "127.0.0.1:70000"],
                    ["--tcp", "127.0.0.1"], ["--prop", "a;b=c"], ["--prop", "novalue"], ["extra"], ["--usb-fds", "1,2"]):
            r = self.run_daemon(*bad)
            self.assertEqual(r.returncode, 2, bad)
        r = self.run_daemon("--help")
        self.assertEqual(r.returncode, 0)
        self.assertIn("WITHOUT AUTHENTICATION", r.stdout)
        r = self.run_daemon("--version")
        self.assertIn(FEATURES, r.stdout)

    def test_listens_only_where_told(self):
        d = Daemon()
        try:
            out = subprocess.run(["ss", "-ltnpH"], capture_output=True, text=True).stdout
            mine = [x.split()[3] for x in out.splitlines() if "pid=%d," % d.pid in x]
            self.assertEqual(mine, ["127.0.0.1:%d" % d.port])
        except FileNotFoundError:
            self.skipTest("no ss here")
        finally:
            d.remove()

    def test_address_not_there_yet(self):
        """A listener whose address cannot be bound is tried again; the others work meanwhile."""
        blocker = socket.socket()
        blocker.bind(("127.0.0.1", 0))
        blocker.listen(1)
        busy = blocker.getsockname()[1]
        v6 = free_port()
        # 192.0.2.1 is an address for documentation: no interface has it, as with a network not up yet
        d = Daemon("--tcp", "127.0.0.1:%d" % busy, "--tcp", "192.0.2.1:%d" % free_port(), "--tcp", "[::1]:%d" % v6)
        try:
            r = Raw(d.port)
            r.hello()
            r.close()
            log = d.log_text()
            # glibc says "Address already in use", musl "Address in use"
            self.assertRegex(log, r"127\.0\.0\.1:%d: Address (already )?in use; trying again" % busy)
            self.assertIn("192.0.2.1", log)
            self.assertIsNone(d.proc.poll())
            blocker.close()
            self.assertTrue(wait_for(lambda: "listening on 127.0.0.1:%d" % busy in d.log_text(), 5))
            r = Raw(busy)
            r.hello()
            self.assertEqual(r.open("shell:echo late").read_all(), b"late\n")
            r.close()
            if "listening on [::1]" in d.log_text():
                s = socket.create_connection(("::1", v6), timeout=5)
                r = Raw(sock=s)
                r.hello()
                r.close()
        finally:
            d.remove()

    def test_listeners_file(self):
        """a port opened and closed while the daemon runs: the file, then SIGHUP"""
        import signal
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "listen")
            d = Daemon("--listen-file", path)  # no file yet: the --tcp address alone
            try:
                extra = free_port()
                steady = Raw(d.port)
                steady.hello()
                cat = steady.open("exec:cat")
                sync = steady.open("sync:")

                def refused():
                    try:
                        socket.create_connection(("127.0.0.1", extra), timeout=1).close()
                        return False
                    except OSError:
                        return True

                self.assertTrue(refused())
                with open(path, "w") as f:
                    f.write("# opened by the owner\n\n  127.0.0.1:%d   # adb over the network\nnot an address\n" % extra)
                os.kill(d.pid, signal.SIGHUP)
                self.assertTrue(wait_for(lambda: not refused(), 5))
                guest = Raw(extra)
                guest.hello()
                self.assertEqual(guest.open("shell:echo through the new port").read_all(), b"through the new port\n")
                held = guest.open("exec:sleep 100")
                self.assertTrue(held)
                # the same file again: nothing changes for who is connected
                os.kill(d.pid, signal.SIGHUP)
                time.sleep(0.3)
                self.assertEqual(guest.open("shell:echo still").read_all(), b"still\n")
                # the line taken out: the port closes, and so do the hosts that came through it
                with open(path, "w") as f:
                    f.write("# closed again\n")
                os.kill(d.pid, signal.SIGHUP)
                self.assertTrue(guest.closed())
                self.assertTrue(refused())
                self.assertTrue(wait_for(lambda: not any(n == "sleep" for _, _, n in descendants_of(d.pid)), 5))
                # the --tcp listener, its host and that host's streams were not touched;
                # nor is a helper process of the daemon by a SIGHUP meant for the daemon
                for pid, _, name in descendants_of(d.pid):
                    if name != "cat":
                        os.kill(pid, signal.SIGHUP)
                cat.write(b"untouched")
                self.assertEqual(cat.read(9), b"untouched")
                sync.write(b"STAT" + struct.pack("<I", 1) + b"/")
                self.assertEqual(sync.read(4), b"STAT")
                log = d.log_text()
                self.assertIn("'not' is not ADDR:PORT", log)
                self.assertIn("no longer listening on 127.0.0.1:%d" % extra, log)
                steady.close()
            finally:
                d.remove()

    def test_other_shell(self):
        d = Daemon("--shell", "/bin/cat", "--term", "ansi")
        try:
            r = Raw(d.port)
            r.hello()
            s = r.open("shell,raw:")
            s.write(b"cat is the shell\n")
            self.assertEqual(s.read(17), b"cat is the shell\n")
            r.close()
        finally:
            d.remove()
        d = Daemon("--shell", "/does/not/exist")
        try:
            r = Raw(d.port)
            r.hello()
            self.assertIn(b"/does/not/exist: No such file", r.open("shell:echo x").read_all())
            r.close()
        finally:
            d.remove()

    def test_default_arguments_build(self):
        """make DEFAULT_ARGS=...: what a system gets whose start-up script passes no options"""
        import tempfile
        src = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src")
        cc = os.environ.get("CC", "cc")
        port = free_port()
        with tempfile.TemporaryDirectory() as tmp:
            exe = os.path.join(tmp, "nocry-adbd")
            r = subprocess.run([cc, "-std=c11", "-O1", '-DDEFAULT_ARGS="--tcp 127.0.0.1:%d -q"' % port, "-o", exe] +
                               [os.path.join(src, f) for f in sorted(os.listdir(src)) if f.endswith(".c")], capture_output=True, text=True)
            if r.returncode:
                self.skipTest("no compiler: " + r.stderr[-200:])
            self.assertIn("without arguments: --tcp 127.0.0.1:%d" % port, subprocess.run([exe, "--version"], capture_output=True, text=True).stdout)
            p = subprocess.Popen([exe], cwd=tmp, stdin=subprocess.DEVNULL)
            try:
                def up():
                    try:
                        socket.create_connection(("127.0.0.1", port), timeout=1).close()
                        return True
                    except OSError:
                        return False
                self.assertTrue(wait_for(up))
            finally:
                p.terminate()
                p.wait()


if __name__ == "__main__":
    unittest.main(verbosity=2)
