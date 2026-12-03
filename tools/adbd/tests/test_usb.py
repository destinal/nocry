# SPDX-License-Identifier: MIT
"""The USB transport without USB.  The daemon is given three descriptors in the place of
FunctionFS' ep0, ep1 and ep2 (--usb-fds); the test holds the other ends and plays the kernel and
the host: it reads what the daemon writes to ep0, sends the events a gadget's life has, and
speaks adb over the two endpoints.  The sockets keep packet boundaries, as USB transfers do, so
the test also sees that a header and its payload are separate transfers.

What this cannot show is the kernel's side: see docs/usb-test.md for the test on a board."""
import os
import signal
import socket
import struct
import subprocess
import unittest

from harness import CLSE, CNXN, FEATURES, OKAY, OPEN, WRTE, Daemon, Raw, children_of, pack, wait_for

BIND, UNBIND, ENABLE, DISABLE, SETUP, SUSPEND, RESUME = range(7)

INTERFACE = bytes([9, 4, 0, 0, 2, 0xff, 0x42, 0x01, 1])


def endpoints(size, companion=b""):
    return (bytes([7, 5, 0x01, 2]) + struct.pack("<H", size) + b"\0" + companion +
            bytes([7, 5, 0x82, 2]) + struct.pack("<H", size) + b"\0" + companion)


SS_COMPANION = bytes([6, 0x30, 0, 0, 0, 0])
DESCRIPTORS = (struct.pack("<6I", 3, 105, 1 | 2 | 4, 3, 3, 5) +
               INTERFACE + endpoints(64) + INTERFACE + endpoints(512) + INTERFACE + endpoints(1024, SS_COMPANION))
STRINGS = struct.pack("<4IH", 2, 32, 1, 1, 0x0409) + b"ADB Interface\0"


class Gadget:
    def __init__(self, *args, tcp=False):
        pairs = [socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET) for i in range(3)]
        self.ep0, self.out, self.inn = (p[0] for p in pairs)
        theirs = [p[1] for p in pairs]
        self.d = Daemon("--usb-fds", ",".join(str(s.fileno()) for s in theirs), *args, tcp=tcp, pass_fds=[s.fileno() for s in theirs])
        for s in theirs:
            s.close()
        for s in (self.ep0, self.out, self.inn):
            s.settimeout(5)
        self.next_id = 1

    def event(self, kind, setup=bytes(8)):
        self.ep0.send(setup + bytes([kind, 0, 0, 0]))

    def send(self, command, arg0, arg1, data=b"", piece=16384):
        """as a host sends: the header is one transfer, the payload the next"""
        msg = pack(command, arg0, arg1, data, checksum=False)
        self.out.send(msg[:24])
        for i in range(0, len(data), piece):
            self.out.send(data[i:i + piece])

    def recv(self):
        """one message; with it the sizes of the transfers the payload came in"""
        h = self.inn.recv(1 << 20)
        assert len(h) == 24, "a transfer of %d bytes where a header was due" % len(h)
        command, arg0, arg1, length, check, magic = struct.unpack("<6I", h)
        assert magic == command ^ 0xffffffff
        data, sizes = b"", []
        while len(data) < length:
            p = self.inn.recv(1 << 20)
            assert p, "the daemon closed the endpoint"
            sizes.append(len(p))
            data += p
        assert len(data) == length
        self.sizes = sizes
        return command, arg0, arg1, data

    def quiet(self, sock, seconds=0.3):
        sock.settimeout(seconds)
        try:
            sock.recv(65536)
            return False
        except socket.timeout:
            return True
        finally:
            sock.settimeout(5)

    def hello(self):
        self.send(CNXN, 0x01000001, 1 << 20, b"host::features=shell_v2")
        command, version, maxdata, banner = self.recv()
        assert command == CNXN, command
        return version, maxdata, banner

    def open(self, service):
        local = self.next_id
        self.next_id += 1
        self.send(OPEN, local, 0, service.encode() + b"\0")
        command, arg0, arg1, _ = self.recv()
        assert (command, arg1) == (OKAY, local), (command, arg0, arg1)
        return local, arg0

    def read_all(self, local, remote):
        out = b""
        while True:
            command, arg0, arg1, data = self.recv()
            if command == CLSE:
                return out
            assert command == WRTE and arg1 == local
            out += data
            self.send(OKAY, local, remote)

    def run(self, command):
        local, remote = self.open("shell:" + command)
        return self.read_all(local, remote)

    def pumps(self):
        return children_of(self.d.pid)

    def close(self):
        for s in (self.ep0, self.out, self.inn):
            s.close()
        self.d.remove()


class Usb(unittest.TestCase):
    def gadget(self, *args, **kw):
        g = Gadget(*args, **kw)
        self.addCleanup(g.close)
        return g

    def test_descriptors(self):
        g = self.gadget()
        # two writes, each a whole blob: the descriptors, then the strings - before anything else
        self.assertEqual(g.ep0.recv(4096), DESCRIPTORS)
        self.assertEqual(g.ep0.recv(4096), STRINGS)
        self.assertTrue(g.quiet(g.ep0))
        # what a host and a driver match on
        self.assertEqual(DESCRIPTORS[24 + 5:24 + 8], bytes([0xff, 0x42, 0x01]))
        # nothing on the endpoints and no pumps before the host has configured the interface
        self.assertEqual(g.pumps(), [])
        g.event(BIND)
        self.assertTrue(g.quiet(g.inn))
        self.assertEqual(g.pumps(), [])
        # and no network listener: USB alone was asked for
        try:
            out = subprocess.run(["ss", "-ltnpH"], capture_output=True, text=True).stdout
            self.assertEqual([x for x in out.splitlines() if "pid=%d," % g.d.pid in x], [])
        except FileNotFoundError:
            pass

    def test_life_of_a_gadget(self):
        g = self.gadget()
        g.ep0.recv(4096), g.ep0.recv(4096)
        g.event(BIND)
        g.event(ENABLE)
        self.assertTrue(wait_for(lambda: len(g.pumps()) == 2))
        version, maxdata, banner = g.hello()
        self.assertEqual((version, maxdata), (0x01000001, 1 << 20))
        self.assertRegex(banner, b"^device::nocry\\.instance=[0-9a-f]{32};features=" + FEATURES.encode() + b"$")
        self.assertEqual(g.run("echo over usb"), b"over usb\n")

        # payloads larger than one read: any cut on the way in, at most 16384 a write on the way out,
        # every write but the last a multiple of all bulk packet sizes so the host sees one transfer
        local, remote = g.open("exec:cat")
        body = os.urandom(300000)
        for piece in (16384, 512, 4096 + 512):
            g.send(WRTE, local, remote, body, piece=piece)
            got, okay = b"", False
            while len(got) < len(body) or not okay:
                command, arg0, arg1, data = g.recv()
                if command == OKAY:
                    okay = True
                    continue
                self.assertEqual(command, WRTE)
                self.assertLessEqual(max(g.sizes), 16384)
                self.assertTrue(all(n % 1024 == 0 for n in g.sizes[:-1]), g.sizes)
                got += data
                g.send(OKAY, local, remote)
            self.assertEqual(got, body)
        # a zero-length packet, as a host sends after a transfer that is a multiple of the packet size
        g.out.send(pack(WRTE, local, remote, b"", checksum=False, length=1024)[:24])
        g.out.send(b"z" * 1024)
        g.out.send(b"")
        self.assertEqual(g.recv()[0], OKAY)
        self.assertEqual(g.recv()[3], b"z" * 1024)
        g.send(OKAY, local, remote)

        # suspend and resume: the stream is still there
        g.event(SUSPEND)
        g.event(RESUME)
        g.send(WRTE, local, remote, b"after resume")
        self.assertEqual(g.recv()[0], OKAY)
        self.assertEqual(g.recv()[3], b"after resume")
        g.send(OKAY, local, remote)

        # control requests: none are adb's, so each is refused.  For one without a data stage to
        # the host that is a write of nothing, which this socket shows as an empty packet.
        g.event(SETUP, struct.pack("<BBHHH", 0xc1, 1, 0, 0, 8))   # device to host
        g.event(SETUP, struct.pack("<BBHHH", 0x41, 2, 0, 0, 0))   # host to device
        self.assertEqual(g.ep0.recv(100), b"")
        self.assertTrue(g.quiet(g.ep0))
        self.assertEqual(g.run("echo after setup"), b"after setup\n")

        # the cable is pulled in the middle of a message: the host's half message, our streams and the
        # pumps all go; the next ENABLE starts clean
        g.out.send(pack(WRTE, local, remote, b"", checksum=False, length=5000)[:24])
        g.event(DISABLE)
        self.assertTrue(wait_for(lambda: g.pumps() == []), g.pumps())
        self.assertTrue(g.quiet(g.inn))
        g.event(ENABLE)
        self.assertTrue(wait_for(lambda: len(g.pumps()) == 2))
        self.assertEqual(g.hello()[0], 0x01000001)
        g.send(WRTE, local, remote, b"to a stream of the last life")  # ignored: that stream is closed
        self.assertEqual(g.run("echo second life"), b"second life\n")

        # the board turns USB host and back (or the gadget is set up anew): UNBIND, then BIND and ENABLE.
        # ep0 stays as it is; the descriptors are not written again.
        g.event(DISABLE)
        g.event(UNBIND)
        self.assertTrue(wait_for(lambda: g.pumps() == []))
        g.event(BIND)
        g.event(ENABLE)
        self.assertTrue(wait_for(lambda: len(g.pumps()) == 2))
        g.hello()
        self.assertEqual(g.run("echo third life"), b"third life\n")
        # ENABLE without a DISABLE before it (a bus reset): the same as both
        old = sorted(p[0] for p in g.pumps())
        g.event(ENABLE)
        self.assertTrue(wait_for(lambda: len(g.pumps()) == 2 and not set(old) & {p[0] for p in g.pumps()}))
        g.hello()
        self.assertEqual(g.run("echo fourth life"), b"fourth life\n")
        self.assertTrue(g.quiet(g.ep0))
        log = g.d.log_text()
        # every event is in the log with the time since boot, and so is what was written to ep0
        for name in ("BIND", "UNBIND", "ENABLE", "DISABLE", "SETUP", "SUSPEND", "RESUME"):
            self.assertRegex(log, r"usb: \[\d+\.\d{3}\] %s\b" % name)
        self.assertRegex(log, r"usb: \[\d+\.\d{3}\] ep0: descriptors written \(105 bytes")
        self.assertRegex(log, r"usb: \[\d+\.\d{3}\] ep0: strings written \(32 bytes\)")
        self.assertEqual(log.count("descriptors written"), 1)

        # the function is taken away: the daemon ends (with a mount it would open it again)
        g.ep0.close()
        self.assertEqual(g.d.proc.wait(5), 0)

    def test_out_of_step(self):
        g = self.gadget()
        g.event(BIND)
        g.event(ENABLE)
        # transfers that are no message header: dropped until one is
        g.out.send(os.urandom(100))
        g.out.send(os.urandom(24))
        g.out.send(os.urandom(2000))
        g.out.send(b"x" * 24)
        self.assertEqual(g.hello()[0], 0x01000001)
        self.assertEqual(g.run("echo found the way back"), b"found the way back\n")
        self.assertIn("not a message header", g.d.log_text())
        # a header that announces more than there is: 2 MiB
        g.out.send(pack(WRTE, 1, 1, b"", checksum=False, length=2 << 20)[:24])
        g.hello()
        self.assertEqual(g.run("echo and again"), b"and again\n")

    def test_pump_dies(self):
        g = self.gadget()
        g.event(BIND)
        g.event(ENABLE)
        g.hello()
        self.assertTrue(wait_for(lambda: len(g.pumps()) == 2))
        old = [p[0] for p in g.pumps()]
        os.kill(old[0], signal.SIGKILL)
        # while the host is still there a new pair is started, a second later
        self.assertTrue(wait_for(lambda: len(g.pumps()) == 2 and not set(old) & {p[0] for p in g.pumps()}, 5), g.pumps())
        g.hello()
        self.assertEqual(g.run("echo new pumps"), b"new pumps\n")

    def test_usb_and_tcp_together(self):
        g = self.gadget(tcp=True)
        g.event(BIND)
        g.event(ENABLE)
        g.hello()
        r = Raw(g.d.port)
        r.hello()
        s = r.open("exec:cat")
        local, remote = g.open("exec:cat")
        s.write(b"from tcp")
        g.send(WRTE, local, remote, b"from usb")
        self.assertEqual(g.recv()[0], OKAY)
        self.assertEqual(g.recv()[3], b"from usb")
        self.assertEqual(s.read(8), b"from tcp")
        # the cable goes; the network host is not disturbed
        g.event(DISABLE)
        s.write(b"still here")
        self.assertEqual(s.read(10), b"still here")
        r.close()


if __name__ == "__main__":
    unittest.main(verbosity=2)
