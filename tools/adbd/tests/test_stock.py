# SPDX-License-Identifier: MIT
"""The daemon and the stock adb client of this machine, over TCP on the loopback interface."""
import fcntl
import hashlib
import os
import re
import select
import signal
import socket
import struct
import subprocess
import termios
import threading
import time
import unittest

from harness import ADB, FEATURES, AdbServer, Daemon, Raw, descendants_of, free_port, wait_for


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def tree(root):
    """{relative path: ("file", hash, permissions) | ("link", target) | ("dir",)}"""
    out = {}
    for d, dirs, files in os.walk(root):
        for n in dirs + files:
            p = os.path.join(d, n)
            rel = os.path.relpath(p, root)
            st = os.lstat(p)
            if os.path.islink(p):
                out[rel] = ("link", os.readlink(p))
            elif os.path.isdir(p):
                out[rel] = ("dir",)
            else:
                out[rel] = ("file", sha(p), st.st_mode & 0o777)
    return out


class Terminal:
    """the stock client on a pseudo-terminal of the test's, as a person at a keyboard has it"""

    def __init__(self, adb, args, rows=31, cols=97, term="xterm-test"):
        self.master, slave = os.openpty()
        self.resize(rows, cols)
        env = dict(adb.env, TERM=term)

        def controlling_terminal():
            fcntl.ioctl(0, termios.TIOCSCTTY, 0)

        self.proc = subprocess.Popen(adb.cmd(*args), env=env, stdin=slave, stdout=slave, stderr=slave,
                                     start_new_session=True, preexec_fn=controlling_terminal)
        os.close(slave)
        self.seen = b""

    def resize(self, rows, cols):
        fcntl.ioctl(self.master, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

    def send(self, data):
        os.write(self.master, data if isinstance(data, bytes) else data.encode())

    def expect(self, pattern, seconds=10.0):
        end = time.time() + seconds
        rx = re.compile(pattern if isinstance(pattern, bytes) else pattern.encode())
        while True:
            m = rx.search(self.seen)
            if m:
                self.seen = self.seen[m.end():]
                return m
            left = end - time.time()
            if left <= 0:
                raise AssertionError("no %r within %.0f s; seen: %r" % (pattern, seconds, self.seen[-600:]))
            r, _, _ = select.select([self.master], [], [], left)
            if r:
                try:
                    self.seen += os.read(self.master, 65536)
                except OSError:
                    raise AssertionError("the client ended; no %r; seen: %r" % (pattern, self.seen[-600:]))

    def wait(self, seconds=10.0):
        end = time.time() + seconds
        while self.proc.poll() is None and time.time() < end:
            r, _, _ = select.select([self.master], [], [], 0.05)
            if r:
                try:
                    self.seen += os.read(self.master, 65536)
                except OSError:
                    pass
        return self.proc.poll()

    def close(self):
        if self.proc.poll() is None:
            self.proc.kill()
        self.proc.wait()
        os.close(self.master)

    def prompt(self):
        """Typing waits for the shell's prompt: a shell that starts drops what was typed before."""
        self.expect(r"[$#>] $")


@unittest.skipUnless(ADB, "no adb client on this machine")
class Stock(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.d = Daemon("--reboot-cmd", 'echo "[$1]" >> reboot-args; echo "going down for ${1:-a restart}"')
        cls.adb = AdbServer()
        cls.serial = cls.adb.connect(cls.d)
        cls.remote = os.path.join(cls.d.dir, "remote")
        cls.local = os.path.join(cls.adb.dir, "local")
        os.mkdir(cls.remote)
        os.mkdir(cls.local)
        print("\n  stock client: " + " / ".join(cls.adb.run("version").stdout.splitlines()[:2]))

    @classmethod
    def tearDownClass(cls):
        cls.adb.stop()
        cls.d.remove()

    def a(self, *args, **kw):
        return self.adb.run("-s", self.serial, *args, **kw)

    @staticmethod
    def read(path):
        with open(path, "rb") as f:
            return f.read()

    def no_leftovers(self, seconds=5.0):
        """the daemon has no children left, neither running nor waiting to be reaped"""
        left = wait_for(lambda: not descendants_of(self.d.pid), seconds)
        self.assertTrue(left, "left behind: %r" % descendants_of(self.d.pid))

    # ---- the connection ----

    def test_devices(self):
        out = self.adb.run("devices", "-l").stdout
        line = [x for x in out.splitlines() if x.startswith(self.serial)][0]
        self.assertEqual(line.split()[1], "device")
        # nothing that names the machine: no product, model or device unless --prop gives one
        self.assertNotIn("product:", line)
        self.assertNotIn("model:", line)
        self.assertNotIn(socket.gethostname(), line)
        self.assertEqual(self.a("get-state").stdout.strip(), "device")

    def test_features(self):
        self.assertEqual(sorted(self.a("features").stdout.split()), sorted(FEATURES.split(",")))

    def test_banner(self):
        r = Raw(self.d.port)
        v, m, banner = r.hello()
        self.assertEqual((v, m), (0x01000001, 1 << 20))
        self.assertRegex(banner, b"^device::(nocry\\.instance=[0-9a-f]{32};)?features=" + FEATURES.encode() + b"$")
        r.close()

    # ---- shell ----

    def test_shell_exit_status(self):
        for code in (0, 1, 7, 255):
            r = self.a("shell", "echo out-%d; exit %d" % (code, code))
            self.assertEqual((r.returncode, r.stdout), (code, "out-%d\n" % code))
        r = self.a("shell", "kill -TERM $$")
        self.assertEqual(r.returncode, 128 + signal.SIGTERM)
        self.assertEqual(self.a("shell", "no-such-command-here").returncode, 127)

    def test_shell_stderr_apart(self):
        r = self.a("shell", "echo to-out; echo to-err >&2; echo more-out")
        self.assertEqual((r.stdout, r.stderr), ("to-out\nmore-out\n", "to-err\n"))

    def test_shell_without_protocol(self):
        # -x: the first shell service, one stream for everything and no exit status
        r = self.a("shell", "-x", "echo to-out; echo to-err >&2; exit 5")
        self.assertEqual(r.returncode, 0)
        self.assertEqual(sorted(r.stdout.split()), ["to-err", "to-out"])
        self.assertEqual(r.stdout.count("\r"), 0)  # no terminal in between for a command

    def test_shell_stdin(self):
        data = os.urandom(3 * 1024 * 1024 + 17)
        r = self.a("shell", "cat > %s/stdin.bin; wc -c < %s/stdin.bin" % (self.remote, self.remote), input=data, text=False, timeout=120)
        self.assertEqual(r.stdout.strip(), str(len(data)).encode())
        self.assertEqual(self.read(os.path.join(self.remote, "stdin.bin")), data)
        # and back, binary clean, through shell and through exec
        r = self.a("shell", "cat %s/stdin.bin" % self.remote, text=False, timeout=120)
        self.assertEqual(hashlib.sha256(r.stdout).digest(), hashlib.sha256(data).digest())
        r = self.a("exec-out", "cat %s/stdin.bin; echo not-in-the-output >&2" % self.remote, text=False, timeout=120)
        self.assertEqual(hashlib.sha256(r.stdout).digest(), hashlib.sha256(data).digest())
        self.assertEqual(r.stderr, b"")
        self.assertIn("not-in-the-output", self.d.log_text())  # exec's stderr is the daemon's
        r = self.a("shell", "-n", "cat; echo done")  # -n: no stdin, cat ends at once
        self.assertEqual(r.stdout, "done\n")

    def test_shell_environment(self):
        r = self.a("shell", "echo $HOME; pwd; echo $SHELL; echo ${TERM}; id -u; ls /proc/self/fd | tr '\\n' ' '",
                   env={"TERM": "vt100"})
        home, cwd, shell, term, uid, fds = r.stdout.splitlines()
        self.assertEqual(home, self.d.home)
        self.assertEqual(cwd, self.d.home)
        self.assertEqual(shell, "/bin/sh")
        self.assertEqual(term, "vt100")  # the client's TERM is passed on
        self.assertEqual(int(uid), os.getuid())  # the daemon's user
        # ls has 0, 1, 2 and the directory it reads: nothing of the daemon's is passed down
        self.assertEqual(fds.split(), ["0", "1", "2", "3"])
        for flag in ("-x", "-t", "-T"):
            fds = self.a("shell", flag, "ls /proc/self/fd | tr '\\n' ' '").stdout
            self.assertEqual(fds.split(), ["0", "1", "2", "3"], flag)

    def test_shell_terminal_or_not(self):
        r = self.a("shell", "-T", "tty; echo x")
        self.assertIn("not a tty", r.stdout)
        r = self.a("shell", "-tt", "tty; exit 4", text=False)
        self.assertRegex(r.stdout, rb"^/dev/pts/\d+\r\n$")
        self.assertEqual(r.returncode, 4)

    def test_interactive_shell(self):
        t = Terminal(self.adb, ["-s", self.serial, "shell"])
        try:
            t.prompt()
            t.send("echo M1-$TERM-$((6*7)); tty\n")
            t.expect(r"M1-xterm-test-42\r\n/dev/pts/\d+\r\n")
            t.send('echo "S=$(stty size)=E"\n')
            t.expect(r"S=31 97=E\r\n")
            # the window changes: the client is told by its terminal, the shell by the daemon
            t.resize(40, 120)
            for attempt in range(50):
                t.send('echo "S=$(stty size)=E"\n')
                if t.expect(r"S=(\d+ \d+)=E\r\n").group(1) == b"40 120":
                    break
                # Now and then the stock client sends nothing for a change that comes right
                # after it was given something to type (seen: no packet reaches the daemon).
                # A person would resize again; so does the test.
                t.resize(41, 121)
                time.sleep(0.1)
                t.resize(40, 120)
                time.sleep(0.1)
            else:
                self.fail("the new window size did not arrive")
            # Ctrl+C stops what runs, not the shell
            t.send("sleep 300\n")
            self.assertTrue(wait_for(lambda: any(n == "sleep" for _, _, n in descendants_of(self.d.pid))))
            t.send(b"\x03")
            t.send("echo M2-$((40+2))\n")
            t.expect("M2-42\r\n")
            self.assertFalse(any(n == "sleep" for _, _, n in descendants_of(self.d.pid)))
            # Ctrl+Z and job control
            t.send("sleep 301\n")
            self.assertTrue(wait_for(lambda: any(n == "sleep" for _, _, n in descendants_of(self.d.pid))))
            t.send(b"\x1a")
            t.expect(r"[Ss]topped")
            t.send("kill %1; wait; echo M3-$((1+2))\n")
            t.expect("M3-3\r\n")
            t.send("exit 3\n")
            self.assertEqual(t.wait(), 3)
        finally:
            t.close()
        self.no_leftovers()

    def test_interactive_shell_without_protocol(self):
        t = Terminal(self.adb, ["-s", self.serial, "shell", "-x"])
        try:
            t.prompt()
            t.send("tty; echo M1-$((6*7))\n")
            t.expect(r"/dev/pts/\d+\r\nM1-42\r\n")
            t.send("sleep 300\n")
            self.assertTrue(wait_for(lambda: any(n == "sleep" for _, _, n in descendants_of(self.d.pid))))
            t.send(b"\x03")
            t.send("echo M2-$((40+2))\n")
            t.expect("M2-42\r\n")
            t.send("exit\n")
            self.assertEqual(t.wait(), 0)
        finally:
            t.close()
        self.no_leftovers()

    def test_client_killed_in_a_shell(self):
        for args in (["shell"], ["shell", "-x"], ["shell", "sleep 302"], ["shell", "-x", "sleep 303"], ["shell", "-x", "cat /dev/zero"]):
            t = Terminal(self.adb, ["-s", self.serial] + args)
            try:
                if len(args) == 1 or args[-1] == "-x":
                    t.prompt()
                    t.send("sleep 304\n")
                self.assertTrue(wait_for(lambda: any(n in ("sleep", "cat") for _, _, n in descendants_of(self.d.pid))), args)
                t.proc.kill()
            finally:
                t.close()
            self.no_leftovers()
        self.assertEqual(self.a("shell", "echo still here").stdout, "still here\n")

    def test_many_shells_at_once(self):
        results = {}

        def one(i):
            results[i] = self.a("shell", "sleep 0.%d; echo n%d; exit %d" % (i % 5, i, i))

        threads = [threading.Thread(target=one, args=(i,)) for i in range(24)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        for i in range(24):
            self.assertEqual((results[i].returncode, results[i].stdout), (i, "n%d\n" % i))
        self.no_leftovers()

    # ---- files ----

    def test_push_pull_file(self):
        src = os.path.join(self.local, "one.bin")
        with open(src, "wb") as f:
            f.write(os.urandom(5 * 1024 * 1024 + 3))
        os.chmod(src, 0o750)
        os.utime(src, (1500000000, 1500000000))
        r = self.a("push", src, self.remote + "/new dir/deeper/one.bin")  # directories are made
        self.assertIn("1 file pushed", r.stdout + r.stderr)
        dst = os.path.join(self.remote, "new dir", "deeper", "one.bin")
        self.assertEqual(sha(dst), sha(src))
        st = os.stat(dst)
        self.assertEqual(st.st_mode & 0o777, 0o750)
        self.assertEqual(int(st.st_mtime), 1500000000)
        back = os.path.join(self.local, "one.back")
        r = self.a("pull", "-a", dst, back)
        self.assertIn("1 file pulled", r.stdout + r.stderr)
        self.assertEqual(sha(back), sha(src))
        self.assertEqual(int(os.stat(back).st_mtime), 1500000000)
        # over an existing file, shorter: nothing of the old one stays
        with open(src, "wb") as f:
            f.write(b"short now\n")
        self.a("push", src, dst)
        self.assertEqual(self.read(dst), b"short now\n")
        # an empty file
        open(src, "wb").close()
        self.a("push", src, self.remote + "/empty")
        self.assertEqual(os.path.getsize(self.remote + "/empty"), 0)
        self.a("pull", self.remote + "/empty", self.local + "/empty.back")
        self.assertEqual(os.path.getsize(self.local + "/empty.back"), 0)
        self.no_leftovers()

    def test_push_pull_tree(self):
        src = os.path.join(self.local, "tree")
        names = ["plain.txt", "with space/and more space.txt", "with space/deep/er/x.bin", "ünïcödé/ファイル 名.txt",
                 "comma,in,name.txt", "quote'and\"quote.txt", "-dash", "exec.sh", "empty"]
        for i, n in enumerate(names):
            p = os.path.join(src, n)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "wb") as f:
                f.write(os.urandom(i * 70001) if n != "empty" else b"")
        os.chmod(os.path.join(src, "exec.sh"), 0o755)
        os.chmod(os.path.join(src, "plain.txt"), 0o600)
        os.symlink("plain.txt", os.path.join(src, "link to plain"))
        r = self.a("push", src, self.remote + "/tree")
        self.assertRegex(r.stdout + r.stderr, r"%d files pushed" % (len(names) + 1))
        want = tree(src)
        self.assertEqual(tree(self.remote + "/tree"), want)
        back = os.path.join(self.local, "tree.back")
        r = self.a("pull", self.remote + "/tree", back)
        self.assertRegex(r.stdout + r.stderr, r"files pulled")
        got = tree(back)
        # the client pulls what a link points to; everything else is as it was sent
        self.assertEqual(got.pop("link to plain")[:2], want["plain.txt"][:2])
        del want["link to plain"]
        self.assertEqual({k: v[:2] for k, v in got.items()}, {k: v[:2] for k, v in want.items()})
        # a listing has every name, with sizes
        out = self.a("ls", self.remote + "/tree").stdout
        for n in ("plain.txt", "with space", "ünïcödé", "comma,in,name.txt", "link to plain", "."):
            self.assertRegex(out, r"(?m)^[0-9a-f]{8} [0-9a-f]{8} [0-9a-f]{8} %s$" % re.escape(n))
        self.assertRegex(out, r"(?m)^000081ed %08x [0-9a-f]{8} exec\.sh$" % (7 * 70001))
        self.assertRegex(out, r"(?m)^0000a1ff ")
        self.no_leftovers()

    def test_big_file(self):
        """past 4 GiB, where the first stat has no room for the size"""
        if os.environ.get("NOCRY_ADBD_SKIP_BIG"):
            self.skipTest("NOCRY_ADBD_SKIP_BIG is set")
        size = (4 << 30) + (5 << 20) + 123
        marks = {0: b"start-mark", (1 << 30) + 7: b"at-one-gigabyte", (4 << 30) + 4096: b"past-four-gigabytes", size - 8: b"the-end!"}
        src = os.path.join(self.local, "big.img")
        try:
            with open(src, "wb") as f:
                f.truncate(size)
                for off, m in marks.items():
                    f.seek(off)
                    f.write(m)
        except OSError as e:
            self.skipTest("no sparse file of %d bytes here: %s" % (size, e))
        if os.stat(src).st_blocks * 512 > (64 << 20):
            os.unlink(src)
            self.skipTest("this file system has no sparse files")
        dst = os.path.join(self.remote, "big.img")
        t0 = time.time()
        r = self.a("push", src, dst, timeout=900)
        self.assertIn("1 file pushed", r.stdout + r.stderr)
        t_push = time.time() - t0
        st = os.stat(dst)
        self.assertEqual(st.st_size, size)
        self.assertLess(st.st_blocks * 512, 64 << 20)  # zeros became holes on the device
        with open(dst, "rb") as f:
            for off, m in marks.items():
                f.seek(off)
                self.assertEqual(f.read(len(m)), m)
        self.assertEqual(self.a("shell", "stat -c %%s '%s'" % dst).stdout.strip(), str(size))
        # the client's own view of the size, through stat and list of the second version
        self.assertRegex(self.a("ls", self.remote).stdout, r"(?m)^000081[0-9a-f]{2} %x [0-9a-f]{8} big\.img$" % size)
        # back through the stock client; it cannot make holes, so not onto a disk
        t0 = time.time()
        r = self.a("pull", dst, "/dev/null", timeout=900)
        self.assertRegex(r.stdout + r.stderr, r"1 file pulled.*\(%d bytes" % size)
        t_pull = time.time() - t0
        # and once more with every byte looked at
        raw = Raw(self.d.port, timeout=60)
        raw.hello()
        s = raw.open("sync:")
        s.raw.send(0x45545257, s.local, s.remote, b"STA2" + struct.pack("<I", len(dst)) + dst.encode() + b"RECV" + struct.pack("<I", len(dst)) + dst.encode())
        while s.pump() != "okay":
            pass
        stat = s.read(72)
        self.assertEqual(struct.unpack_from("<Q", stat, 40)[0], size)
        got = 0
        pending = dict(marks)
        while True:
            head = s.read(8)
            if head[:4] == b"DONE":
                break
            self.assertEqual(head[:4], b"DATA")
            n = struct.unpack("<I", head[4:])[0]
            data = s.read(n)
            marked = [(o, m) for o, m in pending.items() if got <= o < got + n]
            if marked:
                b = bytearray(data)
                for o, m in marked:
                    self.assertEqual(bytes(b[o - got:o - got + len(m)]), m)
                    b[o - got:o - got + len(m)] = bytes(len(m))
                    del pending[o]
                data = bytes(b)
            self.assertEqual(data.count(0), n, "not zero at %d" % got)
            got += n
        self.assertEqual(got, size)
        self.assertEqual(pending, {})
        raw.close()
        os.unlink(src)
        os.unlink(dst)
        print("\n  %d bytes: pushed in %.1f s, pulled in %.1f s" % (size, t_push, t_pull))
        self.no_leftovers()

    def test_sync_errors(self):
        r = self.a("pull", self.remote + "/is-not-there", self.local + "/x")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("No such file or directory", r.stdout + r.stderr)
        open(self.remote + "/a-file", "w").close()
        src = os.path.join(self.local, "payload")
        with open(src, "wb") as f:
            f.write(os.urandom(300000))
        r = self.a("push", src, self.remote + "/a-file/under-a-file")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("Not a directory", r.stdout + r.stderr)
        if os.getuid() != 0:
            os.mkdir(self.remote + "/locked", 0o555)
            r = self.a("push", src, self.remote + "/locked/x")
            self.assertNotEqual(r.returncode, 0)
            self.assertIn("Permission denied", r.stdout + r.stderr)
            open(self.remote + "/secret", "w").close()
            os.chmod(self.remote + "/secret", 0)
            r = self.a("pull", self.remote + "/secret", self.local + "/x")
            self.assertNotEqual(r.returncode, 0)
            self.assertIn("Permission denied", r.stdout + r.stderr)
        # the daemon goes on after each of them
        r = self.a("push", src, self.remote + "/after-errors")
        self.assertEqual(r.returncode, 0)
        self.assertEqual(sha(self.remote + "/after-errors"), sha(src))
        self.no_leftovers()

    def test_client_killed_in_a_transfer(self):
        # a pull that never ends
        p = self.adb.popen("-s", self.serial, "pull", "/dev/zero", "/dev/null", stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.assertTrue(wait_for(lambda: descendants_of(self.d.pid)))
        time.sleep(0.3)
        p.kill()
        p.wait()
        self.no_leftovers()
        # a push stopped half way: the half is not left lying there
        src = os.path.join(self.local, "long.bin")
        with open(src, "wb") as f:
            f.truncate(3 << 30)
            for off in range(0, 3 << 30, 1 << 20):  # not all zeros: the daemon really writes
                f.seek(off)
                f.write(b"x")
        dst = os.path.join(self.remote, "long.bin")
        p = self.adb.popen("-s", self.serial, "push", src, dst, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        # it is written under another name beside its place until all of it is there
        def growing():
            return [n for n in os.listdir(self.remote) if n.startswith(".long.bin.") and
                    os.path.getsize(os.path.join(self.remote, n)) > (8 << 20)]
        self.assertTrue(wait_for(growing, 30), "the push did not start")
        self.assertFalse(os.path.exists(dst))
        p.kill()
        p.wait()
        self.no_leftovers(15)
        self.assertFalse(os.path.exists(dst))
        self.assertEqual([n for n in os.listdir(self.remote) if "long.bin" in n], [])
        os.unlink(src)
        self.assertEqual(self.a("shell", "echo still here").stdout, "still here\n")

    # ---- the rest ----

    def test_reboot(self):
        r = self.a("reboot")
        self.assertIn("going down for a restart", r.stdout)
        r = self.a("reboot", "recovery")
        self.assertIn("going down for recovery", r.stdout)
        self.assertEqual(self.read(os.path.join(self.d.dir, "reboot-args")).decode(), "[]\n[recovery]\n")

    def test_forward(self):
        # tcp: an echo server "on the device"
        srv = socket.socket()
        srv.bind(("127.0.0.1", 0))
        srv.listen(4)
        target = srv.getsockname()[1]

        def echo(sock):
            def run():
                while True:
                    try:
                        c, _ = sock.accept()
                    except OSError:
                        return
                    while True:
                        b = c.recv(65536)
                        if not b:
                            break
                        c.sendall(b.upper())
                    c.close()
            threading.Thread(target=run, daemon=True).start()

        echo(srv)
        local = free_port()
        self.assertEqual(self.a("forward", "tcp:%d" % local, "tcp:%d" % target).returncode, 0)
        c = socket.create_connection(("127.0.0.1", local), timeout=5)
        payload = b"abcdefghij" * 50000
        threading.Thread(target=lambda: c.sendall(payload), daemon=True).start()
        got = b""
        while len(got) < len(payload):
            b = c.recv(65536)
            self.assertTrue(b)
            got += b
        self.assertEqual(got, payload.upper())
        c.close()
        # unix sockets, by path and in the abstract namespace
        path = os.path.join(self.d.dir, "echo.sock")
        for kind, addr in (("localfilesystem:" + path, path), ("localabstract:nocry-adbd-test-%d" % os.getpid(), "\0nocry-adbd-test-%d" % os.getpid())):
            us = socket.socket(socket.AF_UNIX)
            us.bind(addr)
            us.listen(2)
            echo(us)
            lp = free_port()
            self.assertEqual(self.a("forward", "tcp:%d" % lp, kind).returncode, 0)
            c = socket.create_connection(("127.0.0.1", lp), timeout=5)
            c.sendall(b"hello")
            self.assertEqual(c.recv(100), b"HELLO")
            c.close()
            us.close()
        # nobody listening there: the connection just ends
        srv.close()
        dead = free_port()
        lp = free_port()
        self.a("forward", "tcp:%d" % lp, "tcp:%d" % dead)
        c = socket.create_connection(("127.0.0.1", lp), timeout=5)
        self.assertEqual(c.recv(100), b"")
        c.close()
        self.a("forward", "--remove-all")

    def test_services_not_there(self):
        for args in (["root"], ["remount"], ["jdwp"], ["tcpip", "5555"], ["bugreportz"]):
            r = self.a(*args, timeout=20)
            self.assertTrue(r.returncode != 0 or "closed" in r.stdout + r.stderr or "not found" in r.stdout + r.stderr, (args, r))
        self.assertEqual(self.a("shell", "echo still here").stdout, "still here\n")
        log = self.d.log_text()
        self.assertIn("service 'root:': not one of this daemon's", log)
        self.assertIn("service 'jdwp", log)


@unittest.skipUnless(ADB, "no adb client on this machine")
class TwoHosts(unittest.TestCase):
    """two adb servers, so two TCP connections to one daemon, busy at the same time; restarts"""

    def test_two_clients(self):
        d = Daemon()
        a1, a2 = AdbServer(), AdbServer()
        try:
            s1, s2 = a1.connect(d), a2.connect(d)
            files = []
            for i, a in enumerate((a1, a2)):
                p = os.path.join(a.dir, "f%d" % i)
                with open(p, "wb") as f:
                    f.write(os.urandom((40 << 20) + i))
                files.append(p)
            results = {}

            def work(i, a, s):
                r = [a.run("-s", s, "push", files[i], d.dir + "/f%d" % i)]
                r.append(a.run("-s", s, "shell", "echo host%d; exit %d" % (i, 10 + i)))
                r.append(a.run("-s", s, "pull", d.dir + "/f%d" % i, files[i] + ".back"))
                results[i] = r

            ts = [threading.Thread(target=work, args=(i, a, s)) for i, (a, s) in enumerate(((a1, s1), (a2, s2)))]
            for t in ts:
                t.start()
            for t in ts:
                t.join()
            for i in (0, 1):
                self.assertEqual(results[i][1].returncode, 10 + i)
                self.assertEqual(results[i][1].stdout, "host%d\n" % i)
                self.assertEqual(sha(files[i]), sha(d.dir + "/f%d" % i))
                self.assertEqual(sha(files[i]), sha(files[i] + ".back"))
            # one host's server dies in the middle of a transfer; the other is not disturbed
            pid2 = a2.server_pid()
            self.assertTrue(pid2)
            p = a2.popen("-s", s2, "pull", "/dev/zero", "/dev/null", stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            self.assertTrue(wait_for(lambda: descendants_of(d.pid)))
            time.sleep(0.2)
            os.kill(pid2, signal.SIGKILL)
            p.wait()
            self.assertTrue(wait_for(lambda: not descendants_of(d.pid)), descendants_of(d.pid))
            self.assertEqual(a1.run("-s", s1, "shell", "echo fine").stdout, "fine\n")
            self.assertIn("closed", d.log_text())
        finally:
            a1.stop()
            a2.stop()
            d.remove()

    def test_daemon_restart(self):
        d = Daemon()
        a = AdbServer()
        try:
            s = a.connect(d)
            self.assertEqual(a.run("-s", s, "shell", "echo one").stdout, "one\n")
            d.stop()
            self.assertTrue(wait_for(lambda: a.state(s) in (None, "offline")), a.state(s))
            d.start()
            a.run("connect", s)
            self.assertTrue(wait_for(lambda: a.state(s) == "device"))
            self.assertEqual(a.run("-s", s, "shell", "echo two").stdout, "two\n")
        finally:
            a.stop()
            d.remove()

    def test_no_reboot_command(self):
        d = Daemon("--prop", "ro.product.model=Test_Board")
        a = AdbServer()
        try:
            s = a.connect(d)
            r = a.run("-s", s, "reboot")
            self.assertIn("started without --reboot-cmd", r.stdout + r.stderr)
            self.assertIn("model:Test_Board", a.run("devices", "-l").stdout)
        finally:
            a.stop()
            d.remove()


if __name__ == "__main__":
    unittest.main(verbosity=2)
