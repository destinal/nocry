# SPDX-License-Identifier: MIT
"""What the tests share: a daemon of our own on a loopback port, an adb server of our own, a
raw client.  Nothing here touches the adb server a person may have running: ours gets its own
port, its own HOME, and is told not to look for USB devices, emulators or mDNS."""
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
DAEMON = os.environ.get("NOCRY_ADBD", os.path.join(HERE, "..", "nocry-adbd"))
ADB = shutil.which(os.environ.get("ADB", "adb"))
FEATURES = "shell_v2,stat_v2,ls_v2,fixed_push_mkdir,fixed_push_symlink_timestamp,sendrecv_v2"


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def wait_for(what, seconds=10.0, step=0.02):
    end = time.time() + seconds
    while time.time() < end:
        v = what()
        if v:
            return v
        time.sleep(step)
    return what()


def children_of(pid):
    """(pid, state, name) of every process whose parent is pid"""
    out = []
    for d in os.listdir("/proc"):
        if not d.isdigit():
            continue
        try:
            with open("/proc/%s/stat" % d) as f:
                stat = f.read()
        except OSError:
            continue
        name = stat[stat.index("(") + 1:stat.rindex(")")]
        rest = stat[stat.rindex(")") + 2:].split()
        if int(rest[1]) == pid:
            out.append((int(d), rest[0], name))
    return out


def descendants_of(pid):
    out = []
    for c in children_of(pid):
        out.append(c)
        out += descendants_of(c[0])
    return out


class Daemon:
    """nocry-adbd in a directory of its own"""

    def __init__(self, *args, tcp=True, pass_fds=(), env=None):
        self.dir = tempfile.mkdtemp(prefix="nocry-adbd-test-")
        self.home = os.path.join(self.dir, "home")
        os.mkdir(self.home)
        self.port = free_port() if tcp else None
        self.args = list(args)
        self.pass_fds = pass_fds
        self.extra_env = env or {}
        self.proc = None
        self.reported = False
        self.log = os.path.join(self.dir, "daemon.log")
        self.start()

    def start(self):
        env = {k: v for k, v in os.environ.items() if k not in ("ENV", "BASH_ENV", "TERM")}
        env.update(HOME=self.home, **self.extra_env)
        cmd = [DAEMON, "-v"] + (["--tcp", "127.0.0.1:%d" % self.port] if self.port else []) + self.args
        self.logf = open(self.log, "ab")
        self.proc = subprocess.Popen(cmd, cwd=self.dir, env=env, stdin=subprocess.DEVNULL, stdout=self.logf,
                                     stderr=self.logf, pass_fds=self.pass_fds)
        if self.port:
            assert wait_for(self.listening), "the daemon does not listen:\n" + self.log_text()

    def listening(self):
        try:
            socket.create_connection(("127.0.0.1", self.port), timeout=1).close()
            return True
        except OSError:
            return False

    @property
    def pid(self):
        return self.proc.pid

    def log_text(self):
        with open(self.log, errors="replace") as f:
            return f.read()

    def stop(self):
        if self.proc and self.proc.poll() not in (None, 0) and not self.reported:
            # it ended by itself: whatever the tests say, this is what to look at
            self.reported = True
            sys.stderr.write("\n*** the daemon ended with status %r; its log:\n%s\n" % (self.proc.poll(), self.log_text()[-4000:]))
        if self.proc and self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.logf.close()

    def remove(self):
        self.stop()
        if os.environ.get("NOCRY_ADBD_KEEP"):  # for looking at daemon.log after a failure
            sys.stderr.write("kept: %s\n" % self.dir)
        else:
            shutil.rmtree(self.dir, ignore_errors=True)


class AdbServer:
    """the stock adb client with a server of its own"""

    def __init__(self):
        self.dir = tempfile.mkdtemp(prefix="nocry-adbd-adb-")
        self.port = free_port()
        self.env = {k: v for k, v in os.environ.items()
                    if k not in ("ANDROID_SERIAL", "ADB_SERVER_SOCKET", "ADB_TRACE", "ADB_VENDOR_KEYS", "ANDROID_ADB_SERVER_ADDRESS")}
        self.env.update(
            ANDROID_ADB_SERVER_PORT=str(self.port),
            HOME=self.dir, TMPDIR=self.dir,
            ADB_USB="0",                          # no USB devices
            ADB_EMU="0", ADB_LOCAL_TRANSPORT_MAX_PORT="5554",   # no search for emulators on 5555...
            ADB_MDNS="0", ADB_MDNS_OPENSCREEN="0", ADB_MDNS_AUTO_CONNECT="",
        )
        r = self.run("start-server", timeout=30)
        assert r.returncode == 0, r.stderr

    def cmd(self, *args):
        # the port is said twice, in the environment and here: never the default server
        return [ADB, "-P", str(self.port)] + list(args)

    def run(self, *args, timeout=60, input=None, text=True, env=None):
        e = dict(self.env)
        e.update(env or {})
        return subprocess.run(self.cmd(*args), env=e, input=input, capture_output=True, text=text, timeout=timeout,
                              stdin=subprocess.DEVNULL if input is None else None)

    def popen(self, *args, **kw):
        return subprocess.Popen(self.cmd(*args), env=self.env, **kw)

    def connect(self, daemon):
        serial = "127.0.0.1:%d" % daemon.port
        r = self.run("connect", serial)
        assert "connected to" in r.stdout, r.stdout + r.stderr
        assert wait_for(lambda: self.state(serial) == "device"), self.run("devices").stdout
        return serial

    def state(self, serial):
        for line in self.run("devices").stdout.splitlines():
            f = line.split()
            if len(f) >= 2 and f[0] == serial:
                return f[1]
        return None

    def server_pid(self):
        for d in os.listdir("/proc"):
            if not d.isdigit():
                continue
            try:
                with open("/proc/%s/cmdline" % d, "rb") as f:
                    cmd = f.read().split(b"\0")
            except OSError:
                continue
            if b"fork-server" in cmd and ("tcp:%d" % self.port).encode() in cmd:
                return int(d)
        return None

    def stop(self):
        try:
            self.run("kill-server", timeout=10)
        except Exception:
            pass
        shutil.rmtree(self.dir, ignore_errors=True)


# ---- a client that speaks the transport protocol itself ----

def cmd(name):
    return struct.unpack("<I", name)[0]


CNXN, OPEN, OKAY, WRTE, CLSE, AUTH, SYNC, STLS = (cmd(x) for x in (b"CNXN", b"OPEN", b"OKAY", b"WRTE", b"CLSE", b"AUTH", b"SYNC", b"STLS"))
V_OLD, V_NEW = 0x01000000, 0x01000001


def pack(command, arg0, arg1, data=b"", checksum=True, magic=None, length=None, check=None):
    if check is None:
        check = sum(data) & 0xffffffff if checksum else 0
    return struct.pack("<6I", command, arg0, arg1, len(data) if length is None else length, check,
                       (command ^ 0xffffffff) if magic is None else magic) + data


class Raw:
    def __init__(self, port=None, sock=None, timeout=5.0):
        self.s = sock or socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.s.settimeout(timeout)
        self.checksum = True
        self.next_id = 1

    def close(self):
        self.s.close()

    def send(self, command, arg0, arg1, data=b"", **kw):
        kw.setdefault("checksum", self.checksum)
        self.s.sendall(pack(command, arg0, arg1, data, **kw))

    def read_exact(self, n):
        b = b""
        while len(b) < n:
            p = self.s.recv(n - len(b))
            if not p:
                raise EOFError("closed after %d of %d bytes" % (len(b), n))
            b += p
        return b

    def recv(self):
        h = self.read_exact(24)
        command, arg0, arg1, length, check, magic = struct.unpack("<6I", h)
        assert magic == command ^ 0xffffffff, "bad magic from the daemon"
        data = self.read_exact(length)
        self.last_check = check
        return command, arg0, arg1, data

    def closed(self, seconds=3.0):
        """True when the daemon closes the connection within that time (what it still sends is dropped)"""
        self.s.settimeout(seconds)
        try:
            while True:
                if not self.s.recv(65536):
                    return True
        except (ConnectionResetError, BrokenPipeError):
            return True
        except socket.timeout:
            return False

    def quiet(self, seconds=0.3):
        """True when nothing comes for that long"""
        self.s.settimeout(seconds)
        try:
            b = self.s.recv(1)
            self.pending = b
            return False
        except socket.timeout:
            return True
        finally:
            self.s.settimeout(5.0)

    def hello(self, version=V_NEW, maxdata=1 << 20, banner=b"host::features=" + FEATURES.encode()):
        self.send(CNXN, version, maxdata, banner, checksum=True)
        command, v, m, data = self.recv()
        assert command == CNXN
        self.version, self.maxdata, self.banner = v, m, data
        self.checksum = v < V_NEW
        return v, m, data

    def open(self, service, terminate=True):
        local = self.next_id
        self.next_id += 1
        self.send(OPEN, local, 0, service.encode() + (b"\0" if terminate else b""))
        command, arg0, arg1, data = self.recv()
        if command == CLSE:
            assert arg1 == local
            return None
        assert command == OKAY and arg1 == local, (command, arg0, arg1)
        return Stream(self, local, arg0)


class Stream:
    """one stream, for tests that use one at a time"""

    def __init__(self, raw, local, remote):
        self.raw, self.local, self.remote = raw, local, remote
        self.buf = b""
        self.eof = False
        self.sizes = []

    def pump(self):
        command, arg0, arg1, data = self.raw.recv()
        if command == WRTE and arg1 == self.local:
            assert arg0 == self.remote
            if self.raw.checksum:
                assert self.raw.last_check == sum(data) & 0xffffffff, "the daemon's checksum is wrong"
            self.buf += data
            self.sizes.append(len(data))
            self.raw.send(OKAY, self.local, self.remote)
        elif command == CLSE and arg1 == self.local:
            self.eof = True
        elif command == OKAY and arg1 == self.local:
            return "okay"
        return None

    def write(self, data):
        self.raw.send(WRTE, self.local, self.remote, data)
        while self.pump() != "okay":
            assert not self.eof, "closed instead of acknowledged"

    def read(self, n):
        while len(self.buf) < n and not self.eof:
            self.pump()
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def read_all(self):
        while not self.eof:
            self.pump()
        out, self.buf = self.buf, b""
        return out

    def close(self):
        self.raw.send(CLSE, self.local, self.remote)
