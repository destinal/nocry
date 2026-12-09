/*
 * nocry-mcu: the controller chips of a Creality printer (mcu0 on the mainboard, noz0 on the
 * tool head, bed0 under the bed), from the board's own Linux: say what is there, save a
 * chip's whole flash, write a program into a chip. See docs/mcu.md.
 *
 * The chips sit behind Creality's serial boot loader (first 12 KiB of flash; 115200 8N1;
 * handshake 0x75; commands version 0, upload 1, start 2, page size 3; the program starts at
 * 0x08003000). The loader cannot read flash back. Two ways to save a chip:
 *
 *   swd     K1 family mainboard chip only: its debug port is wired to the SoC (SWCLK PA06,
 *           SWDIO PA10). The whole flash is read without writing anything to the chip.
 *   loader  every other chip: a 56-byte program (nocry-mcu-peek.S) is written over the start
 *           of the chip's own (its stack pointer, reset vector and 12 fault vectors; no code).
 *           It sends the flash on the loader's serial line and then restarts the chip, so
 *           the loader answers again. The flash is read twice and compared; the 56 bytes
 *           are rebuilt from the rest of the image and written back. Every Creality Klipper
 *           build holds each of them a second time.
 *
 * Getting a chip into its loader (it listens for about 16 s after a reset):
 *   gpio     K1 family: chip power PB28 and reset PA07, low for a second
 *   klipper  any chip whose program runs: Klipper's own "reset" command (230400 baud)
 *   power    ask for the printer to be switched off and on
 *
 * The way of reading a chip through its loader, the rebuilding of the 56 bytes and the reading
 * over SWD come from the scribbler project's gd32dump (tools/gd32dump there), by the same author.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <dirent.h>
#include <termios.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <zlib.h>
#ifdef __linux__
#include <linux/gpio.h>
#endif

#define VERSION    "0.2"
#define FLASH_BASE 0x08000000u
#define APP_BASE   0x08003000u
#define APP_OFF    0x3000u
#define STREAM_LEN 56
#define HOLD_PIDFILE "/tmp/nocry-mcu-hold.pid"

/* The 56-byte program, nocry-mcu-peek.S assembled at 0x08003000 (Thumb-1, so it also runs on
 * a Cortex-M0+/M23): sends memory on the loader's serial port, then restarts the chip.
 * Filled in before the upload: the words at 0x24 (serial port base), 0x2C (end address) and
 * 0x30 (minus the length); the halfwords at 0x12 (str r2,[r0,#DATA]), 0x0E and 0x14
 * (ldr r3,[r0,#STAT]). */
static const uint8_t peek_bin[STREAM_LEN] = {
  0x00,0x04,0x00,0x20, 0x09,0x30,0x00,0x08, 0x06,0x48,0x08,0x49,
  0x08,0x4c,0x03,0x68, 0x0a,0x5d,0x42,0x60, 0x03,0x68,0x5b,0x06,
  0xfc,0xd5,0x64,0x1c, 0xf8,0xd1,0x05,0x48, 0x01,0x49,0x01,0x60,
  0x00,0x44,0x00,0x40, 0x04,0x00,0xfa,0x05, 0x00,0x00,0x08,0x08,
  0x00,0x00,0xf8,0xff, 0x0c,0xed,0x00,0xe0
};

/* ---------- what each board family has ---------- */
struct port { const char *family, *chip, *tty; int swd; };
static const struct port ports[] = {
  /* K1, K1 Max, K1C, K1 SE, Ender-3 V3 (mainboards CR4CU220812S10/11/12) */
  { "k1",     "mcu0", "/dev/ttyS7", 1 },    /* UART7: PA08/PA09 */
  { "k1",     "noz0", "/dev/ttyS1", 0 },    /* UART1: PC23/PC24 */
  { "k1",     "bed0", "/dev/ttyS9", 0 },    /* UART9: PB30/PB31 */
  /* Nebula Pad family: the printer's own boards, reached through the pad's ribbon */
  { "nebula", "mcu0", "/dev/ttyS1", 0 },    /* every printer: KE, CR-10 SE, Ender-5 Max, the retail Pad's */
  { "nebula", "noz0", "/dev/ttyS7", 0 },    /* CR-10 SE, Ender-5 Max */
  { "nebula", "bed0", "/dev/ttyS6", 0 },    /* UART6: PA06/PA07; Ender-5 Max (leveling_mcu) */
};
#define MAXPORTS 8
static struct port tab[MAXPORTS]; static int ntab;      /* this board's: from the table, or --port */

/* What the last part of a loader ID says about the chip, for the 56-byte program: the layout
 * of its serial ports' registers, the port its loader most likely talks on (the one its
 * Klipper program uses: PA2/PA3 or PA9/PA10) and the other one, where it keeps its flash
 * size, and that size as Creality's builds for it are configured. */
struct kind { const char *sfx, *chip; int e23; uint32_t usart, usart_alt, size_reg; unsigned kib; };
static const struct kind kinds[] = {
  { "G32", "GD32F303 (512 KiB)",  0, 0x40004400u, 0x40013800u, 0x1FFFF7E0u, 512 },
  { "G31", "GD32F30x",            0, 0x40004400u, 0x40013800u, 0x1FFFF7E0u, 0   },
  { "G30", "GD32F303 (128 KiB)",  0, 0x40004400u, 0x40013800u, 0x1FFFF7E0u, 128 },
  { "G21", "GD32E230 (64 KiB)",   1, 0x40013800u, 0x40004400u, 0x1FFFF7E0u, 64  },
  { "S06", "STM32G071 (128 KiB)", 1, 0x40004400u, 0x40013800u, 0x1FFF75E0u, 128 },
};

/* ---------- options ---------- */
static const char *family = 0, *tty = 0, *chip = 0, *outdir = ".", *fwdir = 0, *prog_out = 0, *loader_image = 0, *loader_dir = 0;
static const char *reset_mode = "auto", *method = "auto";
static uint32_t opt_usart = 0, opt_kib = 0;
static int opt_style = -1, force = 0, keep_dumper = 0, busy_check = 1, nohw = 0, wait_power = 60, verify_swd = 1, quiet = 0;
static int fd = -1;

static double now(void){ struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return t.tv_sec + t.tv_nsec/1e9; }
static void msleep(int ms){ struct timespec t = { ms/1000, (ms%1000)*1000000L }; nanosleep(&t,0); }
static void say(const char *fmt, ...) __attribute__((format(printf,1,2)));
static void say(const char *fmt, ...){ if(quiet) return; va_list a; va_start(a,fmt); vfprintf(stderr,fmt,a); fputc('\n',stderr); va_end(a); fflush(stderr); }
static void die(int code, const char *fmt, ...) __attribute__((format(printf,2,3), noreturn));
static void keep_lines_held(void);
static void die(int code, const char *fmt, ...){
  va_list a; va_start(a,fmt); fprintf(stderr,"nocry-mcu: "); vfprintf(stderr,fmt,a); fputc('\n',stderr); va_end(a);
  keep_lines_held(); exit(code);
}

/* ---------- the SoC's pins (X2000: port n at 0x10010000 + n * 0x100) ---------- */
static volatile uint32_t *gpio_regs;
static int gpio_map(void){
  if(gpio_regs) return 0;
  if(nohw) return -1;
  int m = open("/dev/mem",O_RDWR|O_SYNC); if(m < 0) return -1;
  void *p = mmap(0,0x1000,PROT_READ|PROT_WRITE,MAP_SHARED,m,0x10010000); close(m);
  if(p == MAP_FAILED) return -1;
  gpio_regs = p; return 0;
}
/* give pins of a port to one of the SoC's own functions (0 to 3), as the pin controller does */
static void pin_function(int port, uint32_t mask, int func){
  if(gpio_map()) return;
  volatile uint32_t *r = gpio_regs + port*0x100/4;
  r[0x18/4] = mask;                           /* INTC: not an interrupt */
  r[0x28/4] = mask;                           /* MSKC: a device function */
  r[(func & 2 ? 0x34 : 0x38)/4] = mask;       /* PAT1 */
  r[(func & 1 ? 0x44 : 0x48)/4] = mask;       /* PAT0 */
}
/* The bed lines: on a K1 UART9 on PB30/PB31 (function 3), on a Nebula Pad board (Ender-5 Max)
 * UART6 on PA06/PA07 (function 1). The recovery system's one kernel serves both families and
 * leaves those pins alone, each family having other things there (on a K1 PA06/PA07 are the
 * mainboard chip's SWCLK and reset); so they are set here, for their own family only. */
static void tty_pins(void){
  if(!family || !tty) return;
  if(!strcmp(family,"k1") && !strcmp(tty,"/dev/ttyS9")) pin_function(1, 3u<<30, 3);
  if(!strcmp(family,"nebula") && !strcmp(tty,"/dev/ttyS6")) pin_function(0, 3u<<6, 1);
}

/* ---------- serial ---------- */
static speed_t cur_baud;
static void set_baud(speed_t b){
  struct termios t; if(tcgetattr(fd,&t)) return; cfmakeraw(&t);
  cfsetispeed(&t,b); cfsetospeed(&t,b);
  t.c_cflag |= CLOCAL|CREAD; t.c_cflag &= ~(CRTSCTS|CSTOPB|PARENB); t.c_cc[VMIN]=0; t.c_cc[VTIME]=0;
  tcsetattr(fd,TCSANOW,&t); tcflush(fd,TCIOFLUSH); cur_baud = b;
}
static void close_tty(void){ if(fd >= 0){ close(fd); fd = -1; } }
static void open_tty(void){
  close_tty(); tty_pins();
  fd = open(tty, O_RDWR|O_NOCTTY|O_NONBLOCK);
  if(fd < 0) die(1,"%s: %s", tty, strerror(errno));
  set_baud(B115200);
}
static void wr(const void *p, int n){
  const uint8_t *b = p;
  while(n > 0){ int k = write(fd,b,n); if(k > 0){ b += k; n -= k; } else if(errno != EAGAIN) die(1,"write: %s",strerror(errno)); else msleep(1); }
  tcdrain(fd);
}
/* read exactly n bytes, or fewer if timeout_ms passes with nothing new */
static int rd(uint8_t *b, int n, int timeout_ms){
  int got = 0; double last = now();
  while(got < n){
    fd_set r; FD_ZERO(&r); FD_SET(fd,&r); struct timeval tv = {0,20000};
    if(select(fd+1,&r,0,0,&tv) > 0){ int k = read(fd,b+got,n-got); if(k > 0){ got += k; last = now(); } }
    if((now()-last)*1000 > timeout_ms) break;
  }
  return got;
}
static uint8_t check(const uint8_t *p, int n){ unsigned s = 0; while(n--) s += *p++; return (uint8_t)~s; }
static void cmd(uint8_t c){ uint8_t f[2] = { c, (uint8_t)~c }; wr(f,2); }
static int answer(int timeout_ms){ uint8_t a[2]; if(rd(a,2,timeout_ms) < 2) return -1; return a[0] << 8 | a[1]; }

/* make sure nobody else (Klipper) has the port open */
static void tty_free_or_die(void){
  char want[256]; if(!realpath(tty,want)) snprintf(want,sizeof want,"%s",tty);
  DIR *d = opendir("/proc"); struct dirent *e; if(!d) return;
  while((e = readdir(d))){
    if(e->d_name[0] < '1' || e->d_name[0] > '9' || atoi(e->d_name) == getpid()) continue;
    char p[300]; snprintf(p,sizeof p,"/proc/%s/fd",e->d_name);
    DIR *f = opendir(p); struct dirent *g; if(!f) continue;
    while((g = readdir(f))){
      char l[600], t[256]; snprintf(l,sizeof l,"%s/%s",p,g->d_name);
      ssize_t k = readlink(l,t,sizeof t-1); if(k <= 0) continue; t[k] = 0;
      if(!strcmp(t,want)){
        char c[64] = "?"; snprintf(p,sizeof p,"/proc/%s/comm",e->d_name);
        FILE *cf = fopen(p,"r"); if(cf){ if(fgets(c,sizeof c,cf)) c[strcspn(c,"\n")] = 0; fclose(cf); }
        die(1,"%s is in use by process %s (%s). Stop it first.", tty, e->d_name, c);
      }
    }
    closedir(f);
  }
  closedir(d);
}

/* ---------- reset by the K1 family's lines: power PB28 = gpiochip1:28, reset PA07 = gpiochip0:7 ---------- */
static int pwr_fd = -1, rst_fd = -1, gpio_mode;   /* gpio_mode 1: we hold the lines */
#ifdef __linux__
static int line_req(const char *dev, unsigned line, int out, int val, const char *who){
  int c = open(dev,O_RDONLY); if(c < 0) return -1;
  struct gpio_v2_line_request r; memset(&r,0,sizeof r);
  r.offsets[0] = line; r.num_lines = 1; snprintf(r.consumer,sizeof r.consumer,"%s",who);
  r.config.flags = out ? GPIO_V2_LINE_FLAG_OUTPUT : GPIO_V2_LINE_FLAG_INPUT;
  if(out){
    r.config.num_attrs = 1; r.config.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
    r.config.attrs[0].attr.values = val ? 1 : 0; r.config.attrs[0].mask = 1;
  }
  int k = ioctl(c,GPIO_V2_GET_LINE_IOCTL,&r); int er = errno; close(c);
  if(k < 0){ errno = er; return -1; }
  return r.fd;
}
static void line_set(int lfd, int v){ struct gpio_v2_line_values x = { v ? 1 : 0, 1 }; ioctl(lfd,GPIO_V2_LINE_SET_VALUES_IOCTL,&x); }
#else
static int line_req(const char *dev, unsigned line, int out, int val, const char *who){ (void)dev; (void)line; (void)out; (void)val; (void)who; errno = ENOSYS; return -1; }
static void line_set(int lfd, int v){ (void)lfd; (void)v; }
#endif
/* stop an earlier run's holder of the lines */
static void release_holder(void){
  FILE *f = fopen(HOLD_PIDFILE,"r"); int pid;
  if(!f) return;
  if(fscanf(f,"%d",&pid) == 1 && pid > 1){
    char p[64], c[64] = ""; snprintf(p,sizeof p,"/proc/%d/comm",pid);
    FILE *cf = fopen(p,"r");
    if(cf){ if(fgets(c,sizeof c,cf) && !strncmp(c,"nocry-mcu",9)) kill(pid,SIGKILL); fclose(cf); }
  }
  fclose(f); unlink(HOLD_PIDFILE); msleep(200);
}
static int gpio_claim(void){
  if(gpio_mode) return 0;
  if(nohw || !family || strcmp(family,"k1")) return -1;
  release_holder();
  pwr_fd = line_req("/dev/gpiochip1",28,1,1,"nocry-mcu");
  rst_fd = pwr_fd >= 0 ? line_req("/dev/gpiochip0",7,1,1,"nocry-mcu") : -1;
  if(pwr_fd < 0 || rst_fd < 0){ if(pwr_fd >= 0){ close(pwr_fd); pwr_fd = -1; } return -1; }
  gpio_mode = 1; return 0;
}
static int gpio_reset(void){
  if(gpio_claim()) return -1;
  line_set(pwr_fd,0); line_set(rst_fd,0); msleep(1000);
  line_set(pwr_fd,1); line_set(rst_fd,1);
  return 0;
}
/* The lines must stay driven after we end (Creality's mcu_reset.sh leaves them so too): a
 * small process keeps them. The next run takes them over. */
static void keep_lines_held(void){
  if(!gpio_mode) return;
  gpio_mode = 0;
  pid_t p = fork();
  if(p == 0){
    setsid();
    /* keep only the two line handles: no inherited file (a caller's output, the serial line) stays open */
    for(int i = 0; i < 1024; i++) if(i != pwr_fd && i != rst_fd) close(i);
    FILE *f = fopen(HOLD_PIDFILE,"w"); if(f){ fprintf(f,"%d\n",getpid()); fclose(f); }
    for(;;) pause();
  }
}

/* ---------- Klipper's "reset" command, for a chip whose program runs ---------- */
static uint16_t kcrc(const uint8_t *b, int n){
  uint16_t crc = 0xffff;
  while(n--){ uint8_t d = *b++ ^ (crc & 0xff); d ^= d << 4; crc = ((uint16_t)d << 8 | crc >> 8) ^ (d >> 4) ^ ((uint16_t)d << 3); }
  return crc;
}
static int vlq_put(uint8_t *p, uint32_t v){
  int32_t sv = (int32_t)v; uint8_t *s = p;
  if(sv >= (3L<<26) || sv < -(1L<<26)) *p++ = (v>>28) | 0x80;
  if(sv >= (3L<<19) || sv < -(1L<<19)) *p++ = ((v>>21) & 0x7f) | 0x80;
  if(sv >= (3L<<12) || sv < -(1L<<12)) *p++ = ((v>>14) & 0x7f) | 0x80;
  if(sv >= (3L<<5)  || sv < -(1L<<5))  *p++ = ((v>>7) & 0x7f) | 0x80;
  *p++ = v & 0x7f; return (int)(p - s);
}
static int vlq_get(const uint8_t *p, const uint8_t *end, uint32_t *out){
  const uint8_t *s = p; if(p >= end) return -1;
  uint8_t c = *p++; uint32_t v = c & 0x7f;
  if((c & 0x60) == 0x60) v |= (uint32_t)-0x20;
  while(c & 0x80){ if(p >= end) return -1; c = *p++; v = (v << 7) | (c & 0x7f); }
  *out = v; return (int)(p - s);
}
static uint8_t kseq = 0x10, kbuf[512]; static int kn;
static void ksend(const uint8_t *payload, int n){
  uint8_t m[80]; m[0] = n + 5; m[1] = kseq; memcpy(m+2,payload,n);
  uint16_t c = kcrc(m,n+2); m[n+2] = c >> 8; m[n+3] = c & 0xff; m[n+4] = 0x7e;
  wr(m,n+5);
}
/* next whole message block from the chip within timeout_ms; its payload length, or -1 */
static int krecv(uint8_t *payload, int timeout_ms){
  double t0 = now();
  for(;;){
    while(kn >= 5){
      int len = kbuf[0];
      if(len < 5 || len > 64 || (kbuf[1] & 0xf0) != 0x10){ memmove(kbuf,kbuf+1,--kn); continue; }
      if(kn < len) break;
      uint16_t c = kcrc(kbuf,len-3);
      if(kbuf[len-1] != 0x7e || kbuf[len-3] != (c >> 8) || kbuf[len-2] != (c & 0xff)){ memmove(kbuf,kbuf+1,--kn); continue; }
      kseq = kbuf[1];                      /* the chip's next expected number */
      int pn = len - 5; memcpy(payload,kbuf+2,pn);
      kn -= len; memmove(kbuf,kbuf+len,kn);
      return pn;
    }
    double left = timeout_ms/1000.0 - (now()-t0); if(left <= 0) return -1;
    fd_set r; FD_ZERO(&r); FD_SET(fd,&r); struct timeval tv = {0,10000};
    if(select(fd+1,&r,0,0,&tv) > 0){ int k = read(fd,kbuf+kn,sizeof kbuf-kn); if(k > 0) kn += k; }
  }
}
/* The chip's own description of its program (Klipper's data dictionary, JSON). 0 if it has none. */
static char *dict; static size_t dict_len;
static char *klipper_identify(void){
  uint8_t *z = malloc(1<<18); size_t zn = 0; int fails = 0;
  if(!z) return 0;
  kn = 0; kseq = 0x10;
  while(zn < (1<<18) - 64){
    uint8_t req[16], p[80]; int n = 0, got = 0;
    req[n++] = 1; n += vlq_put(req+n,(uint32_t)zn); n += vlq_put(req+n,40);
    ksend(req,n);
    double t0 = now();
    while(now()-t0 < 0.25){
      int pn = krecv(p,50); if(pn < 0) continue;
      const uint8_t *q = p, *e = p + pn;
      while(q < e){                        /* a block may hold several messages */
        uint32_t id, off; int k = vlq_get(q,e,&id); if(k < 0) break; q += k;
        if(id != 0) break;                 /* not identify_response: something else we do not parse */
        k = vlq_get(q,e,&off); if(k < 0) break; q += k;
        if(q >= e) break;
        int dn = *q++; if(q + dn > e) break;
        if(off == zn){ memcpy(z+zn,q,dn); zn += dn; got = dn < 40 ? 2 : 1; }
        q += dn;
      }
      if(got) break;
    }
    if(got == 2) break;
    if(!got && ++fails > (zn ? 20 : 6)){ free(z); return 0; }
    if(got) fails = 0;
  }
  size_t cap = 1<<20; char *out = malloc(cap); if(!out){ free(z); return 0; }
  z_stream s; memset(&s,0,sizeof s);
  if(inflateInit(&s) != Z_OK){ free(z); free(out); return 0; }
  s.next_in = z; s.avail_in = zn; s.next_out = (uint8_t *)out; s.avail_out = cap - 1;
  int rc = inflate(&s,Z_FINISH); dict_len = s.total_out; inflateEnd(&s); free(z);
  if(rc != Z_STREAM_END){ free(out); return 0; }
  out[dict_len] = 0; return out;
}
/* "key": NUMBER or "key": "TEXT" in the dictionary; into val */
static int dict_get(const char *key, char *val, size_t n){
  char pat[80]; snprintf(pat,sizeof pat,"\"%s\"",key); val[0] = 0;
  if(!dict) return -1;
  for(const char *p = dict; (p = strstr(p,pat)); p += strlen(pat)){
    const char *q = p + strlen(pat); while(*q == ' ') q++;
    if(*q != ':') continue;
    q++; while(*q == ' ') q++;
    size_t i = 0;
    if(*q == '"'){ for(q++; *q && *q != '"' && i < n-1; q++) val[i++] = *q; }
    else for(; (*q == '-' || (*q >= '0' && *q <= '9')) && i < n-1; q++) val[i++] = *q;
    val[i] = 0; if(i) return 0;
  }
  return -1;
}
/* 0: the reset command was sent to a running Klipper program */
static int klipper_reset(void){
  static const speed_t bauds[] = { B230400, B115200 };
  for(unsigned b = 0; b < sizeof bauds/sizeof *bauds; b++){
    set_baud(bauds[b]);
    free(dict); dict = klipper_identify();
    if(!dict) continue;
    char v[24];
    if(dict_get("reset",v,sizeof v)){ set_baud(B115200); return -1; }
    uint8_t p[8]; int n = vlq_put(p,(uint32_t)atoi(v));
    for(int i = 0; i < 3; i++){ ksend(p,n); msleep(20); }
    msleep(150);                             /* let it restart before the next byte */
    set_baud(B115200); return 0;
  }
  set_baud(B115200); return -1;
}

/* ---------- the loader ---------- */
static uint8_t version[25];
static char lid[13], lver[13];
static int valid_version(const uint8_t *v){
  for(int i = 0; i < 12; i++) if(v[i] < 0x20 || v[i] > 0x7e) return 0;
  return v[12] == '-';
}
static int try_version(uint8_t v[25], int timeout_ms){
  uint8_t b[26]; tcflush(fd,TCIFLUSH); cmd(0x00);
  if(rd(b,26,timeout_ms) != 26 || check(b,25) != b[25] || !valid_version(b)) return -1;
  memcpy(v,b,25); return 0;
}
/* Success is exactly one byte, 0x75, in a quiet 150 ms window: a byte left over from a
 * stream (which can be 0x75 too) arrives with others and does not count. */
static int handshake(double seconds){
  double t0 = now();
  while(now()-t0 < seconds){
    tcflush(fd,TCIFLUSH);
    uint8_t h = 0x75, a[64]; wr(&h,1);
    int n = 0; double w0 = now();
    while(now()-w0 < 0.15 && n < 64){
      fd_set r; FD_ZERO(&r); FD_SET(fd,&r); struct timeval tv = {0,10000};
      if(select(fd+1,&r,0,0,&tv) > 0){ int k = read(fd,a+n,64-n); if(k > 0) n += k; }
    }
    if(n == 1 && a[0] == 0x75){ tcflush(fd,TCIFLUSH); return 0; }
  }
  return -1;
}
static void set_ids(void){
  memcpy(lid,version,12); lid[12] = 0; memcpy(lver,version+13,12); lver[12] = 0;
  for(int i = 0; i < 12; i++) if(lver[i] < 0x20 || lver[i] > 0x7e || lver[i] == '/') lver[i] = '?';
}
static int app_valid(void){ return lver[4] == '_' && lver[8] == '_'; }
static const char *entered;   /* how the loader was reached */
/* Bring the chip on the open port into its loader's command loop and read its version.
 * did_gpio: the K1's lines were switched already by this run (all its chips restarted). */
static int enter_loader(int *did_gpio, int may_ask){
  int want_gpio = !strcmp(reset_mode,"auto") || !strcmp(reset_mode,"gpio");
  int want_klip = !strcmp(reset_mode,"auto") || !strcmp(reset_mode,"klipper");
  int want_pwr  = (!strcmp(reset_mode,"auto") && may_ask) || !strcmp(reset_mode,"power") || !strcmp(reset_mode,"none");
  set_baud(B115200);
  /* a chip a run before this one left in its loader answers at once */
  if(*did_gpio <= 0 && try_version(version,400) == 0){ entered = "already in its loader"; set_ids(); return 0; }
  /* one that was switched on less than 16 s ago still waits for the handshake */
  if(*did_gpio <= 0 && handshake(0.4) == 0 && try_version(version,1500) == 0){ entered = "just switched on"; set_ids(); return 0; }
  if(want_gpio){
    if(*did_gpio == 0) *did_gpio = gpio_reset() == 0 ? 1 : -1;
    if(*did_gpio > 0 && handshake(3) == 0 && try_version(version,1500) == 0){ entered = "reset line"; set_ids(); return 0; }
    if(!strcmp(reset_mode,"gpio")) return -1;
  }
  if(want_klip){
    if(klipper_reset() == 0 && handshake(4) == 0 && try_version(version,1500) == 0){ entered = "Klipper reset"; set_ids(); return 0; }
    if(try_version(version,400) == 0){ entered = "already in its loader"; set_ids(); return 0; }
    if(!strcmp(reset_mode,"klipper")) return -1;
  }
  if(want_pwr && wait_power > 0){
    say("  no answer on %s. Switch the printer's power off and on now (waiting %d s)", tty, wait_power);
    if(handshake(wait_power) == 0 && try_version(version,1500) == 0){ entered = "power-on"; set_ids(); return 0; }
  }
  return -1;
}
static int page_size(void){
  uint8_t b[2]; cmd(0x03);
  if(rd(b,2,1500) != 2 || check(b,1) != b[1]) return -1;
  return b[0];
}
/* 0, or the loader's answer (or -1 for none) */
static int upload_once(const uint8_t *data, uint32_t len, int chunk, int progress){
  cmd(0x01); int a = answer(1500);
  if(a != 0x758a) return a ? a : -1;
  uint8_t l[5] = { len, len>>8, len>>16, len>>24, 0 }; l[4] = check(l,4);
  wr(l,5); a = answer(1500);
  if(a != 0x758a) return a ? a : -1;
  uint8_t *f = malloc(chunk+1); double shown = 0;
  for(uint32_t off = 0; off < len; off += chunk){
    uint32_t n = len - off < (uint32_t)chunk ? len - off : (uint32_t)chunk;
    memcpy(f,data+off,n); f[n] = check(data+off,n);
    wr(f,n+1);
    a = answer(n == (uint32_t)chunk ? 5000 : 6000);    /* a short chunk ends after ~1 s of silence */
    int last = off + n >= len;
    if(a != (last ? 0x20df : 0x758a)){ free(f); return a ? a : -1; }
    if(progress && (now()-shown >= 0.5 || last)){ shown = now(); say("  written %u of %u KiB", (off+n+1023)/1024, (len+1023)/1024); }
  }
  free(f); return 0;
}
static void upload(const uint8_t *data, uint32_t len){
  int a = upload_once(data,len,2048,0);
  if(a) die(3,"upload not accepted (%04x)%s", a & 0xffff, a == 0x21de ? ": flash write failed" : "");
}
static void start_app(void){
  for(int attempt = 0; ; attempt++){
    cmd(0x02); int a = answer(1500);
    if(a == 0x758a) return;
    if(a >= 0) die(3,"the loader will not start the program (%04x): it does not count as valid", a & 0xffff);
    /* no answer at all. Is the loader still there? Then the command was lost: once more. If it
     * is not, the chip has left its loader, which is what the command asks for */
    /* A loader that was restarted meanwhile (the K1's supply line is one for all its chips: a
     * power cycle for one puts the others back at their start) takes no command before its
     * handshake: give it that, then the command again. */
    uint8_t v[25];
    if(try_version(v,400) != 0 && handshake(1.0) != 0){ say("  the loader did not confirm the start and no longer answers: taken as started"); return; }
    if(attempt) die(3,"the loader does not answer the start command (it answers others)");
  }
}
static const struct kind *kind_of(const char *id){
  for(unsigned i = 0; i < sizeof kinds/sizeof *kinds; i++) if(!strncmp(id+9,kinds[i].sfx,3)) return &kinds[i];
  return 0;
}

/* ---------- the 56-byte program ---------- */
static const uint32_t sizes_kib[] = { 16,32,64,128,256,384,512,768,1024,1536,2048,3072 };
static uint32_t pk_usart; static int pk_e23;
static void peek_make(uint8_t *p, uint32_t addr, uint32_t len){
  uint32_t end = addr + len, neg = 0u - len;
  memcpy(p,peek_bin,STREAM_LEN);
  memcpy(p+0x24,&pk_usart,4); memcpy(p+0x2C,&end,4); memcpy(p+0x30,&neg,4);
  if(pk_e23){ uint16_t st = 0x6000 | (0x28/4)<<6 | 0<<3 | 2, ld = 0x6800 | (0x1C/4)<<6 | 0<<3 | 3; memcpy(p+0x0E,&ld,2); memcpy(p+0x12,&st,2); memcpy(p+0x14,&ld,2); }
}
/* Start the program that is in the chip and take what it sends: len bytes, then the chip
 * restarts into its loader. Returns the bytes that came; *back = the loader answered after. */
static uint32_t peek_run(uint8_t *out, uint32_t len, int progress, int *back){
  start_app();
  uint32_t n = 0; double last = now(), t0 = now(), shown = now();
  while(n < len){
    fd_set r; FD_ZERO(&r); FD_SET(fd,&r); struct timeval tv = {0,100000};
    if(select(fd+1,&r,0,0,&tv) > 0){ ssize_t k = read(fd,out+n,len-n); if(k > 0){ n += k; last = now(); } }
    if(now()-last > (n ? 2 : 4)) break;
    if(progress && now()-shown >= 1){ shown = now(); say("  read %u of %u KiB (%.0f s)", n/1024, len/1024, now()-t0); }
  }
  *back = handshake(6) == 0;
  return n;
}
/* the loader again after a program that did not bring the chip back by itself */
static void back_or_die(int back){
  int did_gpio = 0;
  if(back) return;
  if(enter_loader(&did_gpio,1)) die(4,"the chip no longer answers. The 56-byte reader is still in it, in place of the start of its own program: restart the printer and run `nocry-mcu repair` with this chip's image, or write its program again");
}
/* len bytes of the chip's memory; 0, or -1 when nothing or too little came (*got = how much) */
static int peek(uint32_t addr, uint8_t *out, uint32_t len, int progress, uint32_t *got){
  uint8_t prog[STREAM_LEN]; int back;
  peek_make(prog,addr,len);
  upload(prog,STREAM_LEN);
  *got = peek_run(out,len,progress,&back);
  back_or_die(back);
  return *got == len ? 0 : -1;
}

/* ---------- rebuilding the 56 bytes ---------- */
static int movw_imm(uint16_t a, uint16_t b){ return ((a&0xf)<<12)|(((a>>10)&1)<<11)|(((b>>12)&7)<<8)|(b&0xff); }
/* In every Creality Klipper build the reset handler is "cpsid i; r3 = SP; r2 = start;
 * mov sp, r3; bx r2" (which gives the SP and the reset address), and vectors 0x08-0x37 hold
 * the default handler, which the rest of the table repeats. 0 on success. */
static int rebuild(const uint8_t *img, uint32_t S, uint8_t *out, char *why, size_t whylen){
  const uint8_t *app = img + APP_OFF; uint32_t alen = S - APP_OFF;
  uint32_t best = 0; int bestn = 0;
  for(uint32_t i = 0x38; i < 0x200; i += 4){
    uint32_t v; memcpy(&v,app+i,4); if(!v) continue; int c = 0;
    for(uint32_t j = 0x38; j < 0x200; j += 4){ uint32_t w; memcpy(&w,app+j,4); c += (w == v); }
    if(c > bestn){ bestn = c; best = v; }
  }
  if(bestn < 4){ snprintf(why,whylen,"no repeated default handler in the vector table"); return -1; }
  int hits = 0; uint32_t sp = 0, reset = 0;
  for(uint32_t i = 0x200; i+28 <= alen; i += 2){
    if(app[i] != 0x72 || app[i+1] != 0xb6) continue;
    int k = -1;
    for(int j = 2; j <= 24; j += 2) if(!memcmp(app+i+j,"\x9d\x46\x10\x47",4)){ k = j; break; }
    if(k < 0) continue;
    uint32_t s = 0; int ok = 0;
    if(app[i+2] == 0x02 && app[i+3] == 0x4b){ uint32_t lit = (i+2+4+8) & ~3u; if(lit+4 <= alen){ memcpy(&s,app+lit,4); ok = 1; } }
    else {
      int lo = -1, hi = -1;
      for(int j = 2; j+4 <= k; j += 2){
        uint16_t a = app[i+j] | app[i+j+1]<<8, b = app[i+j+2] | app[i+j+3]<<8;
        if((a & 0xfbf0) == 0xf240 && ((b>>8)&0xf) == 3) lo = movw_imm(a,b);
        if((a & 0xfbf0) == 0xf2c0 && ((b>>8)&0xf) == 3) hi = movw_imm(a,b);
      }
      if(lo >= 0 && hi >= 0){ s = (uint32_t)hi<<16 | lo; ok = 1; }
    }
    if(ok){ hits++; sp = s; reset = APP_BASE + i + 1; }
  }
  if(hits != 1){ snprintf(why,whylen,"found %d Klipper reset handlers, expected exactly 1", hits); return -1; }
  if((sp & 0xff000000u) != 0x20000000u && (sp & 0xff000000u) != 0x24000000u){ snprintf(why,whylen,"implausible initial SP %08x",sp); return -1; }
  memcpy(out,&sp,4); memcpy(out+4,&reset,4);
  for(int i = 8; i < STREAM_LEN; i += 4) memcpy(out+i,&best,4);
  return 0;
}
static uint8_t *read_file(const char *p, long *len){
  FILE *f = fopen(p,"rb"); if(!f) return 0;
  fseek(f,0,SEEK_END); long l = ftell(f); fseek(f,0,SEEK_SET);
  uint8_t *b = malloc(l > 0 ? l : 1);
  if(l <= 0 || fread(b,1,l,f) != (size_t)l){ free(b); b = 0; }
  fclose(f); if(b) *len = l; return b;
}
/* Creality's file for this exact loader ID and version in --fw-dir (or one folder below) */
static uint8_t *find_fw(const char *name, long *len, char *path, size_t plen){
  if(!fwdir) return 0;
  char p[512]; DIR *d = opendir(fwdir); struct dirent *e;
  snprintf(p,sizeof p,"%s/%s",fwdir,name);
  for(;;){
    uint8_t *b = read_file(p,len);
    if(b){ if(d) closedir(d); snprintf(path,plen,"%s",p); return b; }
    if(!d) return 0;
    do { e = readdir(d); } while(e && e->d_name[0] == '.');
    if(!e){ closedir(d); return 0; }
    snprintf(p,sizeof p,"%s/%s/%s",fwdir,e->d_name,name);
  }
}
static void save(const char *path, const uint8_t *b, uint32_t n){
  FILE *f = fopen(path,"wb"); if(!f || fwrite(b,1,n,f) != n || fclose(f)) die(1,"%s: %s",path,strerror(errno));
}

/* ---------- reading over SWD (K1 mainboard chip: SWCLK = PA06, SWDIO = PA10) ---------- */
#ifdef __linux__
static int swd_dfd = -1, swd_cfd = -1;
#define SWCLK (1u<<6)
#define SWDIO (1u<<10)
static void sdly(void){ (void)gpio_regs[0]; (void)gpio_regs[0]; }
static void swd_cfg(int out){
  struct gpio_v2_line_config c; memset(&c,0,sizeof c);
  c.flags = out ? GPIO_V2_LINE_FLAG_OUTPUT : GPIO_V2_LINE_FLAG_INPUT;
  if(out){ c.num_attrs = 1; c.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES; c.attrs[0].attr.values = 1; c.attrs[0].mask = 1; }
  ioctl(swd_dfd,GPIO_V2_LINE_SET_CONFIG_IOCTL,&c);
}
static void wb(int b){ gpio_regs[b ? 0x44/4 : 0x48/4] = SWDIO; sdly(); gpio_regs[0x44/4] = SWCLK; sdly(); gpio_regs[0x48/4] = SWCLK; }
static int rb(void){ sdly(); int b = (gpio_regs[0] & SWDIO) != 0; gpio_regs[0x44/4] = SWCLK; sdly(); gpio_regs[0x48/4] = SWCLK; return b; }
static void wbs(uint32_t v, int n){ while(n--){ wb(v&1); v >>= 1; } }
static uint32_t rbs(int n){ uint32_t v = 0; for(int i = 0; i < n; i++) v |= (uint32_t)rb() << i; return v; }
static int sx1(int ap, int rnw, int a, uint32_t *d){
  int a2 = (a>>2)&1, a3 = (a>>3)&1, par = (ap+rnw+a2+a3)&1;
  wbs(1 | ap<<1 | rnw<<2 | a2<<3 | a3<<4 | par<<5 | 1u<<7, 8);
  swd_cfg(0); rb(); int ack = rbs(3);
  if(ack == 1){
    if(rnw){ uint32_t v = rbs(32); int p = rb(); rb(); swd_cfg(1); if((__builtin_popcount(v)&1) != p){ wbs(0,8); return 8; } *d = v; }
    else { rb(); swd_cfg(1); wbs(*d,32); wb(__builtin_popcount(*d)&1); }
  } else { rb(); swd_cfg(1); }
  wbs(0,8); return ack;
}
/* A debug port that is not there (tests): $NOCRY_MCU_SWD_SIM names a file that is the chip's
 * flash. Models what the code below relies on: posted reads, TAR auto-increment, access size,
 * and the flash controller (unlock keys, page erase, halfwords that can only be written when
 * erased). */
static const char *sim_path; static uint8_t *sim_fl; static uint32_t sim_size, sim_csw, sim_tar, sim_post, sim_fctl, sim_fstat, sim_faddr; static int sim_key, sim_halt;
static uint32_t sim_rd(uint32_t a){
  uint32_t v = 0;
  if(a >= FLASH_BASE && a + 4 <= FLASH_BASE + sim_size) memcpy(&v,sim_fl + (a - FLASH_BASE),4);
  else if(a == 0x1FFFF7E0u) v = sim_size >> 10;
  else if(a == 0x4002200Cu) v = sim_fstat;
  else if(a == 0x40022010u) v = sim_fctl | (sim_key == 2 ? 0 : 0x80);
  else if(a == 0xE000EDF0u) v = sim_halt ? 0x00030003 : 0;
  return v;
}
static void sim_wr(uint32_t a, uint32_t v, int size){
  if(a >= FLASH_BASE && a < FLASH_BASE + sim_size){
    uint8_t *q = sim_fl + ((a - FLASH_BASE) & ~1u);
    if(size != 1 || sim_key != 2 || !(sim_fctl & 1) || !sim_halt || q[0] != 0xff || q[1] != 0xff){ sim_fstat |= 4; return; }
    uint16_t h = (uint16_t)(v >> ((a & 2)*8)); memcpy(q,&h,2); sim_fstat |= 0x20;
  }
  else if(a == 0x40022004u){ if(v == 0x45670123u && sim_key == 0) sim_key = 1; else if(v == 0xCDEF89ABu && sim_key == 1) sim_key = 2; else sim_key = 0; }
  else if(a == 0x4002200Cu) sim_fstat &= ~(v & 0x34);
  else if(a == 0x40022014u) sim_faddr = v;
  else if(a == 0x40022010u){
    if(sim_key != 2) return;
    if(v & 0x80){ sim_key = 0; sim_fctl = 0; return; }
    sim_fctl = v & 0x7f;
    if((v & 0x42) == 0x42 && sim_faddr >= FLASH_BASE && sim_faddr < FLASH_BASE + sim_size){ memset(sim_fl + ((sim_faddr - FLASH_BASE) & ~0x7ffu),0xff,0x800); sim_fstat |= 0x20; sim_fctl &= ~0x40u; }
  }
  else if(a == 0xE000EDF0u) sim_halt = (v >> 16) == 0xA05F && (v & 3) == 3;
  else if(a == 0xE000ED0Cu && (v >> 16) == 0x05FA && (v & 4)){ sim_key = 0; sim_fctl = 0; }
}
static int sim_sx(int ap, int rnw, int a, uint32_t *d){
  int size = sim_csw & 7, step = (sim_csw & 0x10) ? 1 << size : 0;
  if(!ap){
    if(rnw){ *d = a == 0 ? 0x2BA01477u : a == 4 ? 0xF0000000u : a == 0xC ? sim_post : 0; }
    return 1;
  }
  if(a == 0){ if(rnw){ *d = sim_post; sim_post = sim_csw; } else sim_csw = *d; }
  else if(a == 4){ if(rnw){ *d = sim_post; sim_post = sim_tar; } else sim_tar = *d; }
  else if(a == 0xC){
    if(rnw){ *d = sim_post; sim_post = sim_rd(sim_tar); }
    else sim_wr(sim_tar,*d,size);
    sim_tar += step;
  }
  return 1;
}
static void sim_load(void){
  long n = 0; FILE *f = fopen(sim_path,"rb"); if(!f) return;
  fseek(f,0,SEEK_END); n = ftell(f); rewind(f);
  sim_fl = malloc(n); sim_size = (uint32_t)n; if(fread(sim_fl,1,n,f) != (size_t)n) sim_size = 0; fclose(f);
}
static void sim_store(void){ FILE *f = sim_fl ? fopen(sim_path,"wb") : 0; if(f){ fwrite(sim_fl,1,sim_size,f); fclose(f); } free(sim_fl); sim_fl = 0; }

static int sx(int ap, int rnw, int a, uint32_t *d){ int k = 0; if(sim_path) return sim_sx(ap,rnw,a,d); for(int t = 0; t < 200; t++){ k = sx1(ap,rnw,a,d); if(k != 2) break; } return k; }
static uint32_t swd_idcode;
static int swd_open(void){
  if(sim_path){ uint32_t x = 0x23000012; sim_load(); if(!sim_size) return -1; swd_idcode = 0x2BA01477u; sim_halt = 0; sx(1,0,0,&x); return 0; }
  if(gpio_map()) return -1;
  swd_cfd = line_req("/dev/gpiochip0",6,1,0,"nocry-mcu-swd"); if(swd_cfd < 0) return -1;
  swd_dfd = line_req("/dev/gpiochip0",10,1,1,"nocry-mcu-swd"); if(swd_dfd < 0){ close(swd_cfd); swd_cfd = -1; return -1; }
  wbs(~0u,32); wbs(~0u,28); wbs(0xE79E,16); wbs(~0u,32); wbs(~0u,28); wbs(0,8);
  uint32_t v, x;
  if(sx(0,1,0,&v) != 1) return -1;                                 /* IDCODE */
  swd_idcode = v;
  x = 0x1E; sx(0,0,0,&x); x = 0x50000000; sx(0,0,4,&x);            /* clear errors, power up */
  for(int i = 0; i < 100; i++){ if(sx(0,1,4,&v) == 1 && (v & 0xA0000000u) == 0xA0000000u) break; }
  x = 0; sx(0,0,8,&x); x = 0x23000012; if(sx(1,0,0,&x) != 1) return -1;   /* SELECT; CSW: 32-bit, auto-increment */
  return 0;
}
static void swd_close(void){
  if(sim_path){ sim_store(); return; }
  if(swd_dfd >= 0){ swd_cfg(0); close(swd_dfd); swd_dfd = -1; }
  if(swd_cfd >= 0){ struct gpio_v2_line_config cc; memset(&cc,0,sizeof cc); cc.flags = GPIO_V2_LINE_FLAG_INPUT; ioctl(swd_cfd,GPIO_V2_LINE_SET_CONFIG_IOCTL,&cc); close(swd_cfd); swd_cfd = -1; }
}
/* words: a multiple of 256 words, or fewer than 256 */
static int swd_read(uint32_t addr, uint8_t *out, uint32_t len, int progress){
  double shown = 0;
  for(uint32_t off = 0; off < len; off += 1024){
    uint32_t w[256], dummy, x = addr + off; int nw = (len - off >= 1024 ? 1024 : len - off) / 4;
    if(sx(1,0,4,&x) != 1 || sx(1,1,0xC,&dummy) != 1) return -1;
    for(int i = 0; i < nw; i++) if((i < nw-1 ? sx(1,1,0xC,&w[i]) : sx(0,1,0xC,&w[i])) != 1) return -1;
    memcpy(out+off,w,nw*4);
    if(progress && now()-shown >= 1){ shown = now(); say("  read %u of %u KiB", off/1024, len/1024); }
  }
  return 0;
}
#else
static int swd_open(void){ return -1; }
static void swd_close(void){}
static int swd_read(uint32_t addr, uint8_t *out, uint32_t len, int progress){ (void)addr; (void)out; (void)len; (void)progress; return -1; }
#endif
/* the whole flash over SWD (malloc), its size from the chip; 0 if this chip cannot be read so */
static uint8_t *swd_flash(uint32_t *size_out){
  if(swd_open()){ swd_close(); return 0; }
  uint8_t s[4]; uint8_t *img = 0;
  if(swd_read(0x1FFFF7E0u,s,4,0) == 0){
    uint32_t kib = s[0] | s[1] << 8;
    if(kib >= 16 && kib <= 4096 && (img = malloc(kib*1024))){
      if(swd_read(FLASH_BASE,img,kib*1024,1)){ free(img); img = 0; } else *size_out = kib*1024;
    }
  }
  swd_close(); return img;
}

/* ---------- writing the flash over SWD (K1 mainboard chip) ----------
 * The core is stopped at its reset vector (so nothing of the chip's program runs, no watchdog
 * is started), the flash controller of a GD32F30x/STM32F1 is driven through memory accesses:
 * 2 KiB pages, halfword programming. Only pages that differ are touched; each is read back. */
#define FMC_KEY 0x40022004u
#define FMC_STAT 0x4002200Cu
#define FMC_CTL 0x40022010u
#define FMC_ADDR 0x40022014u
#define DHCSR 0xE000EDF0u
#define DEMCR 0xE000EDFCu
#define AIRCR 0xE000ED0Cu
#define SWD_PAGE 2048u
static int swd_w32(uint32_t addr, uint32_t v){ uint32_t x = addr; if(sx(1,0,4,&x) != 1) return -1; x = v; return sx(1,0,0xC,&x) == 1 ? 0 : -1; }
static int swd_r32(uint32_t addr, uint32_t *v){ uint32_t x = addr, d; return sx(1,0,4,&x) == 1 && sx(1,1,0xC,&d) == 1 && sx(0,1,0xC,v) == 1 ? 0 : -1; }
static int swd_csw(uint32_t v){ return sx(1,0,0,&v) == 1 ? 0 : -1; }
/* clear the errors that stick in the debug port after a fault (ABORT: STKCMPCLR WDERRCLR STKERRCLR ORUNERRCLR) */
static void swd_abort(void){ uint32_t ab = 0x1E; if(!sim_path) sx(0,0,0,&ab); }
/* stop the core at the first instruction after a reset */
static int swd_halt(void){
  uint32_t v = 0;
  swd_w32(DHCSR,0xA05F0003u); swd_w32(DEMCR,1); swd_w32(AIRCR,0x05FA0004u);
  if(!sim_path) msleep(100);
  for(int t = 0; t < 20; t++){
    if(swd_r32(DHCSR,&v) == 0 && (v & 0x20000)) return 0;
    swd_abort(); swd_w32(DHCSR,0xA05F0003u); if(!sim_path) msleep(20);
  }
  return -1;
}
static void swd_run(void){ swd_w32(FMC_CTL,0x80); swd_w32(DEMCR,0); swd_w32(DHCSR,0xA05F0000u); swd_w32(AIRCR,0x05FA0004u); if(!sim_path) msleep(200); }
static int fmc_wait(uint32_t *st){
  double t = now() + 3;
  do { if(swd_r32(FMC_STAT,st)) return -1; if(!(*st & 1)) return 0; } while(now() < t);
  return -1;
}
/* cur: what the flash holds (kept up to date); want: what it shall hold. Returns pages written, -1 on failure */
static int swd_program(uint8_t *cur, const uint8_t *want, uint32_t size){
  uint32_t st = 0, differ = 0, done = 0; int pages = 0; double shown = 0;
  for(uint32_t o = 0; o < size; o += SWD_PAGE) if(memcmp(cur+o,want+o,SWD_PAGE)) differ++;
  if(!differ) return 0;
  if(swd_halt()){ say("  the chip's core cannot be stopped over the debug port"); return -1; }
  swd_w32(FMC_KEY,0x45670123u); swd_w32(FMC_KEY,0xCDEF89ABu);
  if(swd_r32(FMC_CTL,&st) || (st & 0x80)){ say("  the chip's flash controller does not unlock"); return -1; }
  for(uint32_t o = 0; o < size; o += SWD_PAGE){
    if(!memcmp(cur+o,want+o,SWD_PAGE)) continue;
    int ok = 0;
    for(int attempt = 0; attempt < 3 && !ok; attempt++){
      int erase = attempt > 0;
      for(uint32_t i = 0; i < SWD_PAGE && !erase; i += 2) if(memcmp(cur+o+i,want+o+i,2) && (cur[o+i] != 0xff || cur[o+i+1] != 0xff)) erase = 1;
      swd_abort();                                                  /* errors that stuck in the debug port from an attempt before */
      swd_csw(0x23000012u);
      if(fmc_wait(&st)) continue;                                   /* a halfword of the attempt before may still be under way: nothing is sent into that */
      swd_w32(FMC_STAT,0x34);
      if(erase){
        swd_w32(FMC_CTL,2); swd_w32(FMC_ADDR,FLASH_BASE+o); swd_w32(FMC_CTL,0x42);
        if(fmc_wait(&st) || (st & 0x14)){ swd_w32(FMC_CTL,0); continue; }
        swd_w32(FMC_CTL,0); memset(cur+o,0xff,SWD_PAGE);
      }
      swd_w32(FMC_CTL,1); swd_csw(0x23000011u);                    /* halfwords, address counts up */
      uint32_t next = 0xffffffffu; int bad = 0;
      for(uint32_t i = 0; i < SWD_PAGE && !bad; i += 2){
        if(!memcmp(cur+o+i,want+o+i,2)) continue;
        uint32_t a = FLASH_BASE + o + i, x = a, d = (uint32_t)(want[o+i] | want[o+i+1] << 8) << ((a & 2)*8);
        if(a != next || !(a & 0x3ff)){ if(sx(1,0,4,&x) != 1) bad = 1; }   /* the counter only runs inside 1 KiB */
        if(!bad && sx(1,0,0xC,&d) != 1) bad = 1;
        /* a halfword takes the chip 47.5 us typically, 215 us at most (GD32F303xB data sheet,
         * table 4-21): ask the controller, with the halfword access that is set, until it is done */
        for(double t = now() + 1; !bad; ){
          uint32_t q = FMC_STAT, dummy, b;
          if(sx(1,0,4,&q) != 1 || sx(1,1,0xC,&dummy) != 1 || sx(0,1,0xC,&b) != 1) bad = 1;
          else if(!(b & 1)) break;
          else if(now() > t) bad = 1;
        }
        next = 0xffffffffu;                                         /* the address register now points elsewhere */
      }
      swd_csw(0x23000012u);
      if(fmc_wait(&st)) bad = 1;
      swd_w32(FMC_CTL,0);
      /* a fault in the read-back is a failed attempt like any other: the next one erases the page and starts again */
      if(swd_read(FLASH_BASE+o,cur+o,SWD_PAGE,0)){ memset(cur+o,0,SWD_PAGE); continue; }
      ok = !bad && !memcmp(cur+o,want+o,SWD_PAGE);
    }
    if(!ok){ say("  the page at %08x does not take what is written to it", FLASH_BASE+o); swd_w32(FMC_CTL,0x80); return -1; }
    pages++; done++;
    if(now()-shown >= 1){ shown = now(); say("  written %u of %u KiB", done*SWD_PAGE/1024, differ*SWD_PAGE/1024); }
  }
  swd_w32(FMC_CTL,0x80);
  return pages;
}

/* a loader ID or program version inside an image: "mcu0_120_G32" */
static int find_id(const uint8_t *b, long n, char id[13]){
  for(long i = 0; i + 12 <= n; i++){
    const uint8_t *q = b + i; int k, ok = q[4] == '_' && q[8] == '_' && q[9] >= 'A' && q[9] <= 'Z';
    for(k = 0; ok && k < 4; k++) ok = (q[k] >= 'a' && q[k] <= 'z') || (q[k] >= '0' && q[k] <= '9');
    for(k = 5; ok && k < 8; k++) ok = q[k] >= '0' && q[k] <= '9';
    for(k = 10; ok && k < 12; k++) ok = (q[k] >= 'A' && q[k] <= 'Z') || (q[k] >= '0' && q[k] <= '9');
    if(ok){ memcpy(id,q,12); id[12] = 0; return 1; }
  }
  id[0] = 0; return 0;
}
/* does this flash start with one of Creality's loaders? its ID then */
static int loader_in(const uint8_t *b, long n, char id[13]){
  uint32_t w[2];
  id[0] = 0;
  if(n < (long)APP_OFF) return 0;
  memcpy(w,b,8);
  if((w[0] & 3) || w[0] < 0x20000000u || w[0] > 0x20100000u || !(w[1] & 1) || w[1] < FLASH_BASE || w[1] >= APP_BASE) return 0;
  return find_id(b,APP_OFF,id);
}
/* a program's own length: the upper half of the word after its version text (Creality's programs
   all carry it; the lower half is a checksum), or 0 when that is not a plausible length within MAX */
static uint32_t header_len(const uint8_t *prog, uint32_t max){
  uint32_t w = prog[0x20C] | prog[0x20D] << 8 | (uint32_t)prog[0x20E] << 16 | (uint32_t)prog[0x20F] << 24, h = w >> 16;
  return h >= 0x210 && !(h & 3) && h <= max ? h : 0;
}
/* the program inside a whole image, as Creality's files hold it: its own length from its header;
   without one, from 0x3000 to its last byte. What follows a program in the flash can be the rest
   of an earlier, longer one and is not part of it */
static uint32_t program_len(const uint8_t *img, uint32_t S){
  uint32_t n = S;
  if(S > APP_OFF + 0x210 && (n = header_len(img + APP_OFF, S - APP_OFF))) return n;
  n = S;
  while(n > APP_OFF && img[n-1] == 0xff) n--;
  n = (n + 3) & ~3u; if(n > S) n = S;
  return n > APP_OFF ? n - APP_OFF : 0;
}
/* a name that is not taken, or that holds exactly these bytes already: NAME.bin, NAME-2.bin ... */
static void free_name(char *p, size_t n, const char *dir, const char *stem, const uint8_t *b, uint32_t len){
  for(int k = 1; k < 1000; k++){
    if(k == 1) snprintf(p,n,"%s/%s.bin",dir,stem); else snprintf(p,n,"%s/%s-%d.bin",dir,stem,k);
    long have = 0; uint8_t *old = read_file(p,&have);
    if(!old) return;
    int same = have == (long)len && !memcmp(old,b,len); free(old);
    if(same) return;
  }
}

static int app_version_at(const uint8_t *v);

/* ---------- commands ---------- */
static const struct port *port_of(void){
  for(int i = 0; i < ntab; i++)
    if(chip ? !strcmp(tab[i].chip,chip) : (tty && !strcmp(tab[i].tty,tty))) return &tab[i];
  return 0;
}
static void pick_port(void){
  const struct port *p = port_of();
  if(chip && !p) die(1,"this board has no chip \"%s\" (see `nocry-mcu ports`); or give --tty", chip);
  if(p) tty = p->tty;
  if(!tty) die(1,"which chip? give --chip NAME or --tty DEV");
}
static void print_info(const struct port *p){
  const struct kind *k = kind_of(lid);
  printf("chip=%.4s\n", lid);
  printf("tty=%s\n", tty);
  printf("loader=%s\n", lid);
  printf("app=%s\n", app_valid() ? lver : "");
  printf("kind=%s\n", k ? k->chip : "unknown");
  printf("read=%s\n", p && p->swd && (!nohw || sim_path) && strcmp(method,"loader") ? "swd" : app_valid() && k ? "loader" : "no");
  printf("write=%s\n", p && p->swd && (!nohw || sim_path) && strcmp(method,"loader") ? "full" : "program");
  printf("entered=%s\n", entered ? entered : "");
}

static int do_ports(void){
  for(int i = 0; i < ntab; i++) printf("%s\t%s\t%s\n", tab[i].chip, tab[i].tty, tab[i].swd ? "swd" : "loader");
  return 0;
}

/* every chip that answers; all are started again */
static int do_scan(void){
  int did_gpio = 0, found = 0;
  struct { char id[13], ver[13]; const char *how; int ok; } r[MAXPORTS];
  memset(r,0,sizeof r);
  /* first hold every chip in its loader (after the K1's reset they wait 16 s only), then ask */
  for(int i = 0; i < ntab; i++){
    tty = tab[i].tty;
    if(access(tty,F_OK)) continue;
    if(busy_check) tty_free_or_die();
    open_tty();
    if(enter_loader(&did_gpio,0) == 0){ r[i].ok = 1; strcpy(r[i].id,lid); strcpy(r[i].ver,lver); r[i].how = entered; }
    close_tty();
  }
  for(int i = 0; i < ntab; i++){
    if(!r[i].ok) continue;
    tty = tab[i].tty; open_tty();
    strcpy(lid,r[i].id); strcpy(lver,r[i].ver); entered = r[i].how;
    /* a reset for a later chip can have restarted this one's loader: it then wants its handshake again */
    { uint8_t v[25]; if(try_version(v,300) != 0) handshake(1.0); }
    if(found++) printf("\n");
    print_info(&tab[i]);
    if(app_valid()) start_app();
    close_tty();
  }
  for(int i = 0; i < ntab; i++){
    if(r[i].ok || !tab[i].swd || (nohw && !sim_path) || !strcmp(method,"loader")) continue;
    uint32_t S = 0; uint8_t *img = swd_flash(&S); char id[13] = "";
    if(!img) continue;
    loader_in(img,S,id);
    if(found++) printf("\n");
    printf("chip=%s\ntty=%s\nloader=%s\napp=\nkind=\nread=swd\nwrite=full\nstate=%s\n", tab[i].chip, tab[i].tty, id,
           *id ? "its loader is there but does not answer" : "it holds no loader");
    free(img);
  }
  keep_lines_held();
  if(!found) die(2,"no chip answered (%s)", family && !strcmp(family,"k1") ? "is the board powered?" : "is the printer switched on, and the ribbon cable in?");
  return 0;
}

static void enter_or_die(void){
  int did_gpio = 0;
  pick_port();
  if(busy_check) tty_free_or_die();
  open_tty();
  if(enter_loader(&did_gpio,1)) die(2,"no answer from the chip's loader on %s", tty);
}

static int do_info(void){
  enter_or_die();
  print_info(port_of());
  if(app_valid()) start_app();
  keep_lines_held();
  return 0;
}

static int out_is_dir(void){ struct stat st; return stat(outdir,&st) == 0 && S_ISDIR(st.st_mode); }
static void out_path(char *p, size_t n, const char *suffix){
  if(out_is_dir()) snprintf(p,n,"%s/%s-%s%s.bin",outdir,lid,app_valid() ? lver : "noapp",suffix);
  else if(*suffix) snprintf(p,n,"%s%s",outdir,suffix);
  else snprintf(p,n,"%s",outdir);
}
/* What a backup leaves: the whole flash (loader and program), and the program alone as
 * Creality's own files hold it. In a folder: <loader ID>-<version>-full.bin and
 * <loader ID>-<version>.bin, never over a file that holds something else. */
static void save_backup(const uint8_t *img, uint32_t S, const char *how){
  char full[600], prog[600] = "", stem[80]; uint32_t pl = app_valid() ? program_len(img,S) : 0;
  if(out_is_dir()){
    snprintf(stem,sizeof stem,"%s-%s-full",lid,app_valid() ? lver : "noapp"); free_name(full,sizeof full,outdir,stem,img,S);
    if(pl){ snprintf(stem,sizeof stem,"%s-%s",lid,lver); free_name(prog,sizeof prog,outdir,stem,img+APP_OFF,pl); }
  } else {
    snprintf(full,sizeof full,"%s",outdir);
    if(pl && prog_out) snprintf(prog,sizeof prog,"%s",prog_out);
  }
  save(full,img,S);
  if(*prog) save(prog,img+APP_OFF,pl);
  printf("file=%s\nbytes=%u\nloader=%s\napp=%s\nmethod=%s\n", full, S, lid, app_valid() ? lver : "", how);
  if(*prog) printf("program_file=%s\nprogram_bytes=%u\n", prog, pl);
}

static int do_backup(void){
  pick_port();
  const struct port *p = port_of();
  int can_swd = p && p->swd && (!nohw || sim_path) && strcmp(method,"loader"), did = 0, silent = 0;
  if(busy_check) tty_free_or_die();
  if(can_swd && access(tty,F_OK)) silent = 1;
  else { open_tty(); if(enter_loader(&did,can_swd ? 0 : 1)){ if(!can_swd) die(2,"no answer from the chip's loader on %s", tty); silent = 1; } }
  if(silent){
    /* nothing answers on the serial line, but the debug port may: save what the chip holds */
    say("The chip's loader does not answer; reading the flash over the debug port");
    uint32_t S = 0; uint8_t *img = swd_flash(&S);
    if(!img) die(2,"the chip answers neither on %s nor on its debug port", tty);
    if(!loader_in(img,S,lid)) snprintf(lid,sizeof lid,"%.4s_000_UNK",p->chip);
    lver[0] = 0; if(S > APP_OFF + 0x20C && app_version_at(img+APP_OFF+0x200)){ memcpy(lver,img+APP_OFF+0x200,12); lver[12] = 0; }
    keep_lines_held();
    save_backup(img,S,"swd");
    printf("answers=no\n");
    return 0;
  }
  const struct kind *k = kind_of(lid);
  char name[600];
  say("Loader %s, program %s (%s)", lid, app_valid() ? lver : "none", entered);

  if(p && p->swd && strcmp(method,"loader")){
    say("Reading the flash over the debug port (nothing is written to the chip)");
    uint32_t S = 0; uint8_t *img = swd_flash(&S);
    if(img){
      uint8_t *again = malloc(S);
      /* the same read twice: a bit lost on the wires shows */
      if(!again || swd_open() || swd_read(FLASH_BASE,again,S,0) || memcmp(img,again,S)){ swd_close(); die(4,"two reads over the debug port differ"); }
      swd_close(); free(again);
      if(app_valid()) start_app();
      keep_lines_held();
      save_backup(img,S,"swd");
      return 0;
    }
    if(!strcmp(method,"swd")) die(4,"the chip's debug port does not answer");
    say("  the debug port does not answer; reading through the loader instead");
  } else if(!strcmp(method,"swd")) die(1,"only the K1 family's mainboard chip (mcu0) can be read over its debug port");

  if(!app_valid()) die(2,"the chip holds no valid program ('_' missing in its version): through the loader there is nothing to save, and no way to read the loader itself");
  if(!k && !(opt_usart && opt_style >= 0 && opt_kib)) die(2,"loader %s is of a kind this tool does not know; give --usart, --usart-style and --flash-kib to try", lid);

  /* Which serial port the loader talks on, and the flash size: the chip is asked for the two
   * bytes in which it keeps its size. The port its Klipper program uses first, then the other. */
  uint32_t ports2[2] = { opt_usart ? opt_usart : k->usart, opt_usart ? 0 : k->usart_alt }, got = 0, kib = 0;
  uint32_t size_reg = k ? k->size_reg : 0x1FFFF7E0u;
  pk_e23 = opt_style >= 0 ? opt_style : k->e23;
  say("Writing the 56-byte reader in place of the start of the chip's program");
  uint8_t sz[2]; int found = 0;
  for(int t = 0; t < 2 && !found && ports2[t]; t++){
    pk_usart = ports2[t];
    if(peek(size_reg,sz,2,0,&got) == 0) found = 1;
    else if(t == 0 && ports2[1]) say("  nothing came on serial port %08x; trying %08x", ports2[0], ports2[1]);
  }
  if(!found) die(4,"the reader sent nothing on the loader's serial line. It is still in the chip, in place of the start of the chip's program: write that back with `nocry-mcu repair`, or write the chip's program again");
  uint32_t reg_kib = sz[0] | sz[1] << 8;
  for(unsigned i = 0; i < sizeof sizes_kib/sizeof *sizes_kib; i++) if(sizes_kib[i] == reg_kib) kib = reg_kib;
  if(opt_kib) kib = opt_kib;
  else if(!kib && k && k->kib){ kib = k->kib; say("  the chip gives no usable flash size (%u); taking %u KiB, as Creality's builds for it do", reg_kib, kib); }
  else if(k && k->kib && kib != k->kib) say("  note: the chip says %u KiB of flash; Creality's builds for it assume %u", kib, k->kib);
  if(!kib) die(4,"the chip gives no usable flash size (%u). The reader is still in it; run this again with --flash-kib N", reg_kib);
  uint32_t S = kib*1024;
  say("Reading %u KiB of flash on serial port %08x, twice (about %u s)", kib, pk_usart, 2*S/11520 + 4);
  uint8_t *img = malloc(S), *again = malloc(S), dumper[STREAM_LEN]; int back;
  if(!img || !again) die(1,"out of memory");
  peek_make(dumper,FLASH_BASE,S);
  upload(dumper,STREAM_LEN);
  got = peek_run(img,S,1,&back); back_or_die(back);
  if(got != S && getenv("NOCRY_MCU_PARTIAL")) save(getenv("NOCRY_MCU_PARTIAL"),img,got);    /* for finding where bytes went missing */
  if(got != S) die(4,"the reader stopped after %u of %u bytes. It is still in the chip (see `nocry-mcu repair`)%s", got, S, opt_kib ? ": is --flash-kib right?" : "");
  got = peek_run(again,S,1,&back); back_or_die(back);
  if(got != S || memcmp(img,again,S)) die(4,"two reads of the flash differ: the serial line is unreliable. The reader is still in the chip (see `nocry-mcu repair`)");
  free(again);
  if(S <= APP_OFF + 0x400 || memcmp(img+APP_OFF,dumper,STREAM_LEN)) die(4,"the image does not hold the reader at 0x08003000: this is not the chip's flash as expected. The reader is still in the chip");
  say("  two reads agree");

  uint8_t orig[STREAM_LEN]; char whyr[128] = "", fwname[64], fwpath[600] = ""; long fwlen = 0;
  int rb_ok = rebuild(img,S,orig,whyr,sizeof whyr) == 0;
  snprintf(fwname,sizeof fwname,"%s-%s.bin",lid,lver);
  uint8_t *fw = find_fw(fwname,&fwlen,fwpath,sizeof fwpath);
  int fw_rest_ok = fw && fwlen > STREAM_LEN && APP_OFF+fwlen <= S && !memcmp(fw+STREAM_LEN,img+APP_OFF+STREAM_LEN,fwlen-STREAM_LEN);
  if(rb_ok && fw_rest_ok && memcmp(fw,orig,STREAM_LEN)){
    out_path(name,sizeof name,"-as-read"); save(name,img,S);
    die(5,"the rebuilt first bytes and Creality's %s disagree. Nothing written back; the reader stays in the chip, what was read is in %s", fwpath, name);
  }
  if(rb_ok) say("  first 56 bytes rebuilt%s", fw_rest_ok ? "; Creality's file for this version agrees" : "");
  else if(fw_rest_ok){ say("  first 56 bytes taken from %s, whose other bytes match", fwpath); memcpy(orig,fw,STREAM_LEN); }
  else {
    out_path(name,sizeof name,"-as-read"); save(name,img,S);
    die(5,"cannot rebuild the chip's first 56 bytes (%s). The reader stays in the chip; what was read is in %s", whyr, name);
  }
  memcpy(img+APP_OFF,orig,STREAM_LEN);
  if(keep_dumper){ keep_lines_held(); save_backup(img,S,"loader"); printf("reader=left\n"); return 0; }

  /* the chip is in its loader (it restarted itself after the second read) */
  uint8_t before[25], v2[25]; memcpy(before,version,25);
  upload(orig,STREAM_LEN);
  if(try_version(v2,1500) || memcmp(v2,before,25)) die(6,"the chip's version reads differently after writing its first bytes back");
  start_app();
  keep_lines_held();
  save_backup(img,S,"loader");
  return 0;
}

static int app_version_at(const uint8_t *v){
  for(int i = 0; i < 12; i++) if(v[i] < 0x20 || v[i] > 0x7e) return 0;
  return v[4] == '_' && v[8] == '_';
}
/* A program file: Creality's (from 0x08003000) or a whole-flash image as `backup` saves them.
 * Returns the program part; checks that it could start. */
static const uint8_t *load_app(const char *file, long *alen, int *whole){
  static uint8_t *b; long len = 0;
  b = read_file(file,&len); if(!b) die(1,"%s: cannot read it", file);
  long base;
  if(len >= APP_OFF+0x20C && app_version_at(b+APP_OFF+0x200)) base = APP_OFF;
  else if(len >= 0x20C && app_version_at(b+0x200)) base = 0;
  else die(5,"%s: not a chip program (no version text like mcu0_004_000 at 0x200, or at 0x3200 of a whole-flash image)", file);
  const uint8_t *o = b + base; long n = len - base;
  if(base){   /* a whole-flash image: the program's own length, else up to its erased end */
    uint32_t h = header_len(o, (uint32_t)n);
    if(h) n = h; else { while(n > 0x400 && o[n-1] == 0xff) n--; n = (n + 2047) & ~2047L; if(n > len - base) n = len - base; }
  }
  if(!memcmp(o+8,peek_bin+8,6)) die(5,"%s holds the 56-byte reader, not a chip's own first bytes (an -as-read image)", file);
  uint32_t w[STREAM_LEN/4], end = APP_BASE + (uint32_t)n; memcpy(w,o,STREAM_LEN);
  if((w[0] & 3) || w[0] < 0x20000000u || w[0] > 0x20100000u) die(5,"%s: its stack pointer %08x is not a RAM address; not a program these chips could start", file, w[0]);
  if(!(w[1] & 1) || w[1] < APP_BASE || w[1] >= end) die(5,"%s: its start address %08x is not inside the program", file, w[1]);
  *alen = n; *whole = base != 0; return o;
}

static int do_flash(const char *file){
  long alen; int whole;
  const uint8_t *app = load_app(file,&alen,&whole);
  char fver[13]; memcpy(fver,app+0x200,12); fver[12] = 0;
  enter_or_die();
  const struct port *p = port_of();
  say("Loader %s, program %s (%s); the file holds %s (%ld bytes)", lid, app_valid() ? lver : "none", entered, fver, alen);
  /* a program for another kind of chip would drive the wrong pins */
  if(strncmp(fver,lid,4) && !force) die(5,"the file is a program for %.4s, the chip is %.4s; nothing written (--force to write it anyway)", fver, lid);
  const char *base = strrchr(file,'/'); base = base ? base+1 : file;
  if(strlen(base) > 13 && base[4] == '_' && base[8] == '_' && base[12] == '-' && strncmp(base,lid,12) && !force)
    die(5,"the file's name says it is for loader %.12s, this chip's is %s (another board revision or chip type); nothing written (--force to write it anyway)", base, lid);
  uint8_t *buf = malloc(alen + 2); memcpy(buf,app,alen);
  if(alen & 1) buf[alen++] = 0xff;                    /* the loader writes whole halfwords */
  int ps = page_size(); if(ps < 1 || ps > 8) ps = 2;
  int a = 0;
  for(int attempt = 1; attempt <= 3; attempt++){
    say("Writing %s (%ld bytes)%s", fver, alen, attempt > 1 ? ", again" : "");
    a = upload_once(buf,(uint32_t)alen,ps*1024,1);
    if(!a) break;
    say("  the loader answered %04x", a & 0xffff);
    if(a == 0x21de) break;                            /* the flash itself failed */
    /* after a refused chunk the loader is back at its commands, or lost: reset to be sure */
    int did_gpio = 0; msleep(1500);
    if(enter_loader(&did_gpio,1)) die(6,"the chip stopped answering during the write. Its program is incomplete; run this again");
  }
  if(a) die(6,"writing failed (%04x)%s. The chip's program is incomplete; run this again", a & 0xffff, a == 0x21de ? ": the chip reports a flash error" : "");
  uint8_t v2[25];
  if(try_version(v2,1500)) die(6,"the chip does not report a version after the write");
  if(memcmp(v2+13,fver,12)) die(6,"after the write the chip reports %.12s, not %s", (char *)v2+13, fver);
  int verified = 0;
  if(p && p->swd && verify_swd && strcmp(method,"loader")){
    uint8_t *back = malloc(alen);
    if(back && swd_open() == 0 && swd_read(APP_BASE,back,(uint32_t)(alen & ~3L),0) == 0){
      if(memcmp(back,buf,alen & ~3L)){ swd_close(); die(7,"read back over the debug port, the chip's program differs from the file"); }
      verified = 1; say("  read back over the debug port: equal to the file");
    } else say("  the debug port does not answer; not read back");
    swd_close(); free(back);
  }
  start_app();
  keep_lines_held();
  printf("loader=%s\napp=%s\nbytes=%ld\nwrote=program\nmethod=loader\nverified=%s\n", lid, fver, alen, verified ? "swd" : "version");
  return 0;
}

/* a whole image with this loader ID among the -full.bin files of a folder (malloc), or 0 */
static uint8_t *loader_from_dir(const char *dir, const char *want, long *len, char *path, size_t plen){
  DIR *d = opendir(dir); struct dirent *e; uint8_t *b = 0;
  if(!d) return 0;
  while(!b && (e = readdir(d))){
    size_t n = strlen(e->d_name); char id[13];
    if(n < 9 || strcmp(e->d_name + n - 4,".bin") || !strstr(e->d_name,"-full")) continue;
    snprintf(path,plen,"%s/%s",dir,e->d_name);
    b = read_file(path,len);
    if(b && !(loader_in(b,*len,id) && !strcmp(id,want))){ free(b); b = 0; }
  }
  closedir(d);
  return b;
}

/* Put a chip back as a file says. A chip that can be written over its debug port (K1 mcu0)
 * takes a whole image, loader included, and needs no working loader for that; a program file
 * goes in beside the loader that is in the chip, or beside the loader of a whole image
 * (--loader-image, --loader-dir) when the chip holds none. Every other chip takes the program
 * part through its loader. */
static int do_restore(const char *file){
  pick_port();
  const struct port *p = port_of();
  if(!(p && p->swd && (!nohw || sim_path) && strcmp(method,"loader"))) return do_flash(file);

  long len = 0; uint8_t *b = read_file(file,&len); if(!b) die(1,"%s: cannot read it", file);
  const char *base = strrchr(file,'/'); base = base ? base+1 : file;
  char fid[13] = "", cid[13] = "", nid[13] = "", lsrc[600] = "";
  int named = strlen(base) > 13 && base[4] == '_' && base[8] == '_' && base[12] == '-';
  if(named){ memcpy(nid,base,12); nid[12] = 0; }
  int full = len >= (long)(APP_OFF + 0x20C) && loader_in(b,len,fid);

  say("Reading the chip's flash over the debug port");
  uint32_t S = 0; uint8_t *cur = swd_flash(&S);
  if(!cur){
    if(!strcmp(method,"swd")) die(4,"the chip's debug port does not answer");
    say("  the debug port does not answer; writing the program through the loader instead");
    return do_flash(file);
  }
  if(S < 256*1024 || S > 512*1024 || (S % SWD_PAGE)) die(5,"a chip with %u KiB of flash: writing over the debug port is only known for 256 to 512 KiB (2 KiB pages)", S >> 10);
  int has_loader = loader_in(cur,S,cid);
  uint8_t *want = malloc(S); if(!want) die(1,"out of memory");
  memcpy(want,cur,S);
  const char *wrote; char fver[13] = "";

  if(full){
    if((uint32_t)len != S) die(5,"%s is an image of %ld KiB, the chip has %u KiB; nothing written", file, len >> 10, S >> 10);
    if(strncmp(fid,p->chip,4) && !force) die(5,"the image is of a %.4s chip, this is %s; nothing written (--force to write it anyway)", fid, p->chip);
    if(has_loader && strcmp(fid,cid) && !force) die(5,"the image's loader is %s, the chip's is %s (another board revision or chip type); nothing written (--force to write it anyway)", fid, cid);
    memcpy(want,b,S); wrote = "full";
    if(app_version_at(b+APP_OFF+0x200)){ memcpy(fver,b+APP_OFF+0x200,12); fver[12] = 0; }
    say("Whole image: loader %s, program %s", fid, *fver ? fver : "none");
  } else {
    long alen; int whole;
    const uint8_t *app = load_app(file,&alen,&whole);
    memcpy(fver,app+0x200,12); fver[12] = 0;
    if(strncmp(fver,p->chip,4) && !force) die(5,"the file is a program for %.4s, the chip is %s; nothing written (--force to write it anyway)", fver, p->chip);
    if(APP_OFF + (uint32_t)alen > S) die(5,"the program does not fit the chip's flash");
    if(has_loader){
      if(named && strcmp(nid,cid) && !force) die(5,"the file's name says it is for loader %s, this chip's is %s (another board revision or chip type); nothing written (--force to write it anyway)", nid, cid);
      strcpy(fid,cid); wrote = "program";
      say("Program %s beside the chip's loader %s", fver, cid);
    } else {
      long ll = 0; uint8_t *li = 0;
      if(loader_image){ li = read_file(loader_image,&ll); snprintf(lsrc,sizeof lsrc,"%s",loader_image); if(!li || !loader_in(li,ll,fid)) die(5,"%s: not a whole image with one of Creality's loaders", loader_image); }
      else if(loader_dir && named) li = loader_from_dir(loader_dir,nid,&ll,lsrc,sizeof lsrc);
      if(!li) die(5,"the chip holds no loader, and %s is a program alone. Give a whole image of such a chip (a -full.bin from a backup%s) and the loader is taken from it; nothing written", file, named ? "" : "; the program file must keep Creality's name so the right one is found");
      loader_in(li,ll,fid);
      if(strncmp(fid,p->chip,4) && !force) die(5,"the loader in %s is of a %.4s chip, this is %s; nothing written", lsrc, fid, p->chip);
      if(named && strcmp(nid,fid) && !force) die(5,"the program's name says it is for loader %s, %s holds loader %s; nothing written (--force to write it anyway)", nid, lsrc, fid);
      memset(want,0xff,S); memcpy(want,li,APP_OFF); wrote = "full"; free(li);
      say("The chip holds no loader: loader %s from %s, program %s", fid, lsrc, fver);
    }
    memcpy(want+APP_OFF,app,alen);
  }

  int pages = 0;
  if(!memcmp(cur,want,S)) say("The chip holds exactly this already; nothing to write");
  else {
    uint32_t differ = 0; for(uint32_t o = 0; o < S; o += SWD_PAGE) if(memcmp(cur+o,want+o,SWD_PAGE)) differ++;
    say("Writing %u KiB over the debug port (the pages that differ)", differ*SWD_PAGE/1024);
    if(swd_open()){ swd_close(); die(4,"the chip's debug port does not answer"); }
    pages = swd_program(cur,want,S);
    if(pages >= 0){                                                 /* the whole flash read back; a fault in that read is read again */
      int r = -1; for(int t = 0; t < 3 && r; t++){ swd_abort(); swd_csw(0x23000012u); r = swd_read(FLASH_BASE,cur,S,0); }
      if(r || memcmp(cur,want,S)) pages = -1;
    }
    if(pages < 0){ swd_run(); swd_close(); die(6,"writing over the debug port failed. The chip's flash is incomplete; run this again (the debug port does not need the chip's loader)"); }
    say("  read back: equal to the file");
    swd_run(); swd_close();
  }
  /* does the loader answer now? */
  int answers = 0;
  if(!access(tty,F_OK)){
    int did_gpio = 0; open_tty();
    if(enter_loader(&did_gpio,0) == 0){ answers = 1; if(app_valid()) start_app(); }
  }
  keep_lines_held();
  printf("loader=%s\napp=%s\nbytes=%u\nwrote=%s\nmethod=swd\npages=%d\nverified=swd\nanswers=%s\n", fid, fver, S, wrote, pages, answers ? "yes" : "no");
  return 0;
}

/* what a file is, for lists: kind=full|program, loader= (inside a whole image, else from Creality's file name), app= */
static int do_describe(const char *file){
  long len = 0; uint8_t *b = read_file(file,&len); char id[13] = "", ver[13] = "";
  if(!b) die(1,"%s: cannot read it", file);
  const char *base = strrchr(file,'/'); base = base ? base+1 : file;
  const char *kind = 0;
  if(len >= (long)(APP_OFF + 0x20C) && (loader_in(b,len,id) || app_version_at(b+APP_OFF+0x200))){
    kind = *id ? "full" : "program-of-image";
    if(app_version_at(b+APP_OFF+0x200)) memcpy(ver,b+APP_OFF+0x200,12);
  } else if(len >= 0x20C && app_version_at(b+0x200)){ kind = "program"; memcpy(ver,b+0x200,12); }
  if(!kind) die(5,"%s: neither a chip's program nor an image of a chip's flash", file);
  if(!*id && strlen(base) > 13 && base[4] == '_' && base[8] == '_' && base[12] == '-'){ memcpy(id,base,12); id[12] = 0; }
  printf("kind=%s\nloader=%s\napp=%s\nbytes=%ld\n", kind, id, ver, len);
  return 0;
}

/* write only the first 56 bytes back, from an image of this chip: for one left with the reader */
static int do_repair(const char *file){
  long alen; int whole;
  const uint8_t *app = load_app(file,&alen,&whole);
  enter_or_die();
  if(memcmp(app+0x200,lver,12)) die(5,"the file's program is %.12s, the chip's is %s: not this chip's image; nothing written", (const char *)app+0x200, lver);
  uint8_t before[25], v2[25]; memcpy(before,version,25);
  upload(app,STREAM_LEN);
  if(try_version(v2,1500) || memcmp(v2,before,25)) die(6,"the chip's version reads differently after the write");
  start_app();
  keep_lines_held();
  printf("loader=%s\napp=%s\n", lid, lver);
  return 0;
}

static void usage(void){
  fprintf(stderr,
    "nocry-mcu " VERSION ": a Creality printer's controller chips\n"
    "usage: nocry-mcu [options] COMMAND\n"
    "  ports                 the chips a board of this family can have: name, serial line, how it is read\n"
    "  scan                  every chip that answers: loader ID, program version (key=value lines)\n"
    "  info                  the same for one chip\n"
    "  backup                save the chip's flash into --out: in a folder as <loader ID>-<version>-full.bin (whole\n"
    "                        flash) and <loader ID>-<version>.bin (the program, as Creality's files); or --out FILE\n"
    "                        for the whole flash and --program-out FILE for the program\n"
    "  flash FILE            write a program through the loader: Creality's file, or the program part of a saved image\n"
    "  restore FILE          put the chip back as FILE says: a whole image goes in whole where the chip can be\n"
    "                        written over its debug port (K1 mcu0, loader included, no working loader needed);\n"
    "                        a program file, or any file for another chip, goes in through the loader\n"
    "  describe FILE         what a file is: kind=full|program, loader=, app=\n"
    "  repair FILE           write back only the first 56 bytes, from this chip's saved image\n"
    "options:\n"
    "  --family k1|nebula    the board family (or NOCRY_FAMILY)\n"
    "  --chip NAME           mcu0, noz0 or bed0;  --tty DEV   a serial line instead\n"
    "  --port NAME=DEV       a chip's serial line, in place of the family's table (may be repeated)\n"
    "  --out PATH            where `backup` writes (default: the current folder)\n"
    "  --loader-image FILE   restore: a whole image whose loader is used when the chip holds none\n"
    "  --loader-dir DIR      restore: a folder of -full.bin images to find that loader in\n"
    "  --fw-dir DIR          Creality's chip programs (/usr/share/klipper/fw of a firmware), to check a backup against\n"
    "  --reset M             auto (default), gpio, klipper, power (wait for the printer to be switched on), none\n"
    "  --wait N              seconds to wait for the power to be switched (default 60; 0: do not ask)\n"
    "  --method M            auto (default), swd, loader\n"
    "  --usart ADDR --usart-style f1|e23 --flash-kib N     for a chip kind not in the table\n"
    "  --force               write a program whose name or version text belongs to another chip\n"
    "  --keep-reader         backup: leave the 56-byte reader in the chip (tests)\n"
    "  --no-busy-check --no-hw                               tests\n");
  exit(1);
}

int main(int argc, char **argv){
  const char *command = 0, *file = 0;
  family = getenv("NOCRY_FAMILY");
  if(!family){            /* the rescue images say in their device tree which boards they are built for */
    char m[96] = ""; FILE *f = fopen("/proc/device-tree/model","r");
    if(f){ if(!fgets(m,sizeof m,f)) m[0] = 0; fclose(f); }
    if(strstr(m,"nocry-rescue (Creality K1")) family = "k1"; else if(strstr(m,"nocry-rescue (Creality Nebula")) family = "nebula";
  }
  for(int i = 1; i < argc; i++){
    const char *a = argv[i]; const char *v = i+1 < argc ? argv[i+1] : 0;
    if(!strcmp(a,"--family") && v){ family = v; i++; }
    else if(!strcmp(a,"--tty") && v){ tty = v; i++; }
    else if(!strcmp(a,"--chip") && v){ chip = v; i++; }
    else if(!strcmp(a,"--port") && v){        /* NAME=DEV: a chip's serial line, in place of the table's */
      const char *eq = strchr(v,'='); if(!eq || eq == v || ntab >= MAXPORTS) die(1,"--port NAME=DEV");
      tab[ntab].family = "given"; tab[ntab].chip = strndup(v,eq-v); tab[ntab].tty = eq+1; tab[ntab++].swd = 0; i++;
    }
    else if(!strcmp(a,"--out") && v){ outdir = v; i++; }
    else if(!strcmp(a,"--fw-dir") && v){ fwdir = v; i++; }
    else if(!strcmp(a,"--program-out") && v){ prog_out = v; i++; }
    else if(!strcmp(a,"--loader-image") && v){ loader_image = v; i++; }
    else if(!strcmp(a,"--loader-dir") && v){ loader_dir = v; i++; }
    else if(!strcmp(a,"--reset") && v){ reset_mode = v; i++; }
    else if(!strcmp(a,"--method") && v){ method = v; i++; }
    else if(!strcmp(a,"--wait") && v){ wait_power = atoi(v); i++; }
    else if(!strcmp(a,"--usart") && v){ opt_usart = strtoul(v,0,0); i++; }
    else if(!strcmp(a,"--usart-style") && v){ if(!strcmp(v,"e23")) opt_style = 1; else if(!strcmp(v,"f1")) opt_style = 0; else die(1,"--usart-style: f1 or e23"); i++; }
    else if(!strcmp(a,"--flash-kib") && v){ opt_kib = strtoul(v,0,0); if(opt_kib < 16 || opt_kib > 4096) die(1,"--flash-kib: 16 to 4096"); i++; }
    else if(!strcmp(a,"--force")) force = 1;
    else if(!strcmp(a,"--keep-reader")) keep_dumper = 1;
    else if(!strcmp(a,"--no-busy-check")) busy_check = 0;
    else if(!strcmp(a,"--no-hw")) nohw = 1;
    else if(!strcmp(a,"--no-verify")) verify_swd = 0;
    else if(!strcmp(a,"--quiet")) quiet = 1;
    else if(a[0] == '-') usage();
    else if(!command) command = a;
    else if(!file) file = a;
    else usage();
  }
  if(!command) usage();
  if(strcmp(reset_mode,"auto") && strcmp(reset_mode,"gpio") && strcmp(reset_mode,"klipper") && strcmp(reset_mode,"power") && strcmp(reset_mode,"none")) die(1,"--reset: auto, gpio, klipper, power or none");
  if(strcmp(method,"auto") && strcmp(method,"swd") && strcmp(method,"loader")) die(1,"--method: auto, swd or loader");
  if(family && strcmp(family,"k1") && strcmp(family,"nebula")) die(1,"--family: k1 or nebula");
  if(!ntab) for(int i = 0; i < (int)(sizeof ports/sizeof *ports); i++) if(family && !strcmp(ports[i].family,family)) tab[ntab++] = ports[i];
  if(!strcmp(command,"describe") && file) return do_describe(file);
  if(!ntab && !tty) die(1,"which board family? give --family k1|nebula (or --tty DEV, or --port NAME=DEV)");
  sim_path = getenv("NOCRY_MCU_SWD_SIM");
  if(sim_path) for(int i = 0; i < ntab; i++) if(!strcmp(tab[i].chip,"mcu0")) tab[i].swd = 1;
  setvbuf(stdout,0,_IOLBF,0);
  if(!strcmp(command,"ports")) return do_ports();
  if(!strcmp(command,"scan")) return do_scan();
  if(!strcmp(command,"info")) return do_info();
  if(!strcmp(command,"backup")) return do_backup();
  if(!strcmp(command,"flash") && file) return do_flash(file);
  if(!strcmp(command,"restore") && file) return do_restore(file);
  if(!strcmp(command,"describe") && file) return do_describe(file);
  if(!strcmp(command,"repair") && file) return do_repair(file);
  usage();
  return 1;
}
