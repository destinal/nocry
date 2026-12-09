# How the hardware answers when the SPL polls it.  Loaded by splemu.py.
# Everything not listed reads back what was written (0 before the first write).
for u in range(5):
    MODEL[0xb0030014 + u * 0x1000] = lambda v: 0x60 | (1 if conin else 0)    # UART: transmitter empty; data ready if input waits
MODEL[0xb00000d4] = lambda v: 0xf0000000                       # clock dividers: change done, all stable
def _ost_lo(v):
    ticks[0] += 240; return ticks[0] & 0xffffffff              # system timer: moves 10 us per read
MODEL[0xb2000010] = _ost_lo
MODEL[0xb2000014] = lambda v: ticks[0] >> 32
MODEL[0xb3012004] = lambda v: v | 1                            # memory PHY PLL locked
MODEL[0xb34f0018] = lambda v: v & ~1                           # memory controller: command done
MODEL[0xb30110c8] = lambda v: v | 8                            # memory PHY: PLL locked
MODEL[0xb30110cc] = lambda v: 3                                # memory PHY: calibration done (16-bit bus: group A)
MODEL[0xb2200020] = lambda v: 2 if core1['started'] else 0     # core 1 is asleep again
for _r in (0xb0000010, 0xb0000014, 0xb0000018):
    MODEL[_r] = lambda v: v | 8 if v & 1 else v                # PLL: "on" follows "enable"
# eMMC host: the routines around it are replaced, but a sector write polls these itself
MODEL[0xb3450030] = lambda v: 0x33            # command done, transfer done, buffer ready
# The touch chip on I2C4, bit-banged by the SPL on port C: PC25 clock, PC26 data, both open
# drain (PAT1 set = released to the pull-up, clear = driven low). The bus is followed edge by
# edge from the SPL's writes to PAT1; the chip answers as a real one would, so the SPL's own
# I2C code is what is tested. Chips: NS2009 at 0x48 (Nebula Pad; a command byte, then two
# bytes of a 12-bit reading), a Goodix GT9xx at 0x5d or 0x14 (K1; 16-bit register addresses,
# 0x814e: bit 7 a new frame, bits 0-3 the touch points) or a TLSC6x at 0x2e (some K1 boards;
# 8-bit register addresses, 0x02: touch points). Nothing holds the clock low.
class _Chip:
    def __init__(self, addr, wide): self.addr, self.wide, self.ptr, self.got = addr, wide, 0, []
    def begin(self): self.got = []
    def write(self, b):
        self.got.append(b)
        n = 2 if self.wide else 1
        if len(self.got) == n: self.ptr = self.got[0] << 8 | self.got[1] if self.wide else self.got[0]
        elif len(self.got) > n: self.put(self.ptr, b); self.ptr += 1
    def read(self):
        v = self.get(self.ptr); self.ptr += 1; return v & 0xff
    def put(self, r, b): out('# touch chip %#x: register %#x <- %#x' % (self.addr, r, b))
class _NS2009(_Chip):
    def __init__(self): super().__init__(0x48, False)
    def get(self, r):
        z = args.touch if self.got and self.got[0] == 0xe0 else 0
        return (z >> 4) if r == self.got[0] else (z & 0xf) << 4
    def read(self):
        v = self.get(self.ptr); self.ptr = -1; return v & 0xff
# --touch-taps: one entry per reading of the touch points (a finger or not), in order
_taps = [int(x) for x in args.touch_taps.split(',') if x.strip()] if args.touch_taps else None
def _finger():
    if _taps is None: return 1 if args.touch > 0 else 0
    return _taps.pop(0) if _taps else 0
class _GT9xx(_Chip):
    def get(self, r):
        return (0x80 | _finger()) if r == 0x814e else 0
class _TLSC(_Chip):
    def get(self, r):
        return _finger() if r == 0x02 else 0
_chip = args.touch_chip or ('ns2009' if args.family == 'nebula' else 'gt9xx-5d')
_CHIPS = {}
if _chip == 'ns2009': _CHIPS[0x48] = _NS2009()
elif _chip.startswith('gt9xx'): _CHIPS[int(_chip[-2:], 16)] = _GT9xx(int(_chip[-2:], 16), True)
elif _chip == 'tlsc6x': _CHIPS[0x2e] = _TLSC(0x2e, False)
_bus = dict(scl=1, sda=1, out=1, st='idle', n=0, b=0, ack=False, nak=False, dev=None, byte=0)
def _start():
    _bus.update(st='addr', n=0, b=0, ack=False, out=1)
def _rising(sda):
    if _bus['ack']:
        if _bus['st'] == 'rd': _bus['nak'] = bool(sda)
    elif _bus['st'] in ('addr', 'wr'):
        _bus['b'] = _bus['b'] << 1 | sda; _bus['n'] += 1
    elif _bus['st'] == 'rd':
        _bus['n'] += 1
def _falling():
    st = _bus['st']
    if _bus['ack']:
        _bus['ack'] = False; _bus['out'] = 1
        if st == 'rdgo' or (st == 'rd' and not _bus['nak']):
            _bus['st'] = 'rd'; _bus['byte'] = _bus['dev'].read(); _bus['n'] = 0; _bus['out'] = _bus['byte'] >> 7 & 1
        elif st == 'rd':
            _bus['st'] = 'done'
        return
    if st in ('addr', 'wr') and _bus['n'] == 8:
        b = _bus['b']; _bus['n'] = 0; _bus['b'] = 0
        if st == 'addr':
            dev = _CHIPS.get(b >> 1)
            if not dev: _bus['st'] = 'done'; return
            _bus['dev'] = dev
            if b & 1: _bus['st'] = 'rdgo'
            else: _bus['st'] = 'wr'; dev.begin()
        else:
            _bus['dev'].write(b)
        _bus['out'] = 0; _bus['ack'] = True
    elif st == 'rd':
        if _bus['n'] == 8: _bus['out'] = 1; _bus['ack'] = True; _bus['nak'] = False
        else: _bus['out'] = _bus['byte'] >> (7 - _bus['n']) & 1
def _lines(pat1):
    scl, sda = pat1 >> 25 & 1, pat1 >> 26 & 1
    if scl and _bus['scl'] and sda != _bus['sda']:
        if not sda and _bus['out']: _start()
        elif sda: _bus.update(st='idle', out=1, ack=False)
    if scl and not _bus['scl']: _rising(sda & _bus['out'])
    if not scl and _bus['scl']: _falling()
    _bus['scl'], _bus['sda'] = scl, sda
GPIO_HOOKS[0xb0010230] = _lines
def _gpc_pin(v):
    p = regs.get(0xb0010230, 0xffffffff)
    return (p & (1 << 25)) | ((p >> 26 & 1 & _bus['out']) << 26)
MODEL[0xb0010200] = _gpc_pin
