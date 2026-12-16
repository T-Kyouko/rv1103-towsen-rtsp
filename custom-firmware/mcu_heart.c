/*
 * mcu_heart - emulate app_boot's MCU heartbeat so the vendor MCU (in the
 * AIC8800 WiFi module) does not watchdog-reset the camera, without running
 * any app_* binary.
 *
 * Reverse engineered from app_boot (FUN_0003caf8 mo_mcu_init,
 * FUN_0003ca64 thread_mcu_heart, FUN_000d1504 mo_oslink_cmd_send,
 * FUN_000d18d8 netlink send):
 *
 *   socket(AF_NETLINK=16, SOCK_RAW=3, proto=30), bind nl_pid=100
 *   frame = nlmsghdr{len, type=0, flags=0, seq=0, pid=100}
 *         + inner[0]=0x68, inner[1..2]=len16(payload+5), inner[3]=cmd,
 *           inner[4]=0, inner[5..]=payload
 *   sendto(fd, frame, nlmsg_len, 0, sockaddr_nl{family=16,pid=0,groups=0}, 12)
 *   nlmsg_len = 48 if payload+5 < 0x20 else 16+payload+5
 *
 * Init (app_boot order): set_if_up iot0/lo, bind, cmd 0x25, 0x23,
 * 0x3d{b0..} SetBatLed, 0xb0, 0x20 GetVersion, 0x21 GetStatus.
 * Heart thread: sleep 1; loop { send 0xb0; every 5th also send 0x2d
 * (GetData poll, MCU replies event 0x22); sleep 1 }.
 *
 * We additionally drain MCU events and apply net-info events
 * (0x51: ip/mask/gw/dns @+5, 0x54: +dns2 @+21) to iot0 via ifconfig/route,
 * which is what app_boot did with ioctls. WiFi disconnect ACK (0x61)
 * is merely logged - we never reboot.
 *
 * Built freestanding: arm-linux-gnu-gcc -static -nostdlib -Os
 */

#define NR_read        3
#define NR_write       4
#define NR_open        5
#define NR_close       6
#define NR_lseek      19
#define NR_fork        2                 /* ARM __NR_fork (57 is x86!) */
#define NR_execve     11
#define NR_ioctl      54
#define NR_poll      168
#define NR_nanosleep 162
#define NR_socket    281
#define NR_bind      282
#define NR_sendto    290
#define NR_recvfrom  291
#define NR_exit_group 248
#define NR_settimeofday 13   /* ARM EABI */
#define NR_unlink      10

#define AF_NETLINK 16
#define AF_INET    2
#define SOCK_RAW   3
#define SOCK_DGRAM 2
#define NL_PROTO   30
#define NL_PID     100

#define SIOCGIFFLAGS 0x8913
#define SIOCSIFFLAGS 0x8914
#define SIOCGIFADDR  0x8915
#define IFF_UP       0x1

typedef unsigned long size_t;

static long sys3(long nr, long a, long b, long c)
{
    register long r0 __asm__("r0") = a;
    register long r1 __asm__("r1") = b;
    register long r2 __asm__("r2") = c;
    register long r7 __asm__("r7") = nr;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory", "cc");
    return r0;
}

static long sys4(long nr, long a, long b, long c, long d)
{
    register long r0 __asm__("r0") = a;
    register long r1 __asm__("r1") = b;
    register long r2 __asm__("r2") = c;
    register long r3 __asm__("r3") = d;
    register long r7 __asm__("r7") = nr;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r7) : "memory", "cc");
    return r0;
}

static long sys5(long nr, long a, long b, long c, long d, long e)
{
    register long r0 __asm__("r0") = a;
    register long r1 __asm__("r1") = b;
    register long r2 __asm__("r2") = c;
    register long r3 __asm__("r3") = d;
    register long r4 __asm__("r4") = e;
    register long r7 __asm__("r7") = nr;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r7) : "memory", "cc");
    return r0;
}

static long sys6(long nr, long a, long b, long c, long d, long e, long f)
{
    register long r0 __asm__("r0") = a;
    register long r1 __asm__("r1") = b;
    register long r2 __asm__("r2") = c;
    register long r3 __asm__("r3") = d;
    register long r4 __asm__("r4") = e;
    register long r5 __asm__("r5") = f;
    register long r7 __asm__("r7") = nr;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(r7) : "memory", "cc");
    return r0;
}

void *memset(void *d, int c, size_t n)
{
    unsigned char *p = d;
    while (n--) *p++ = (unsigned char)c;
    return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
    unsigned char *p = d;
    const unsigned char *q = s;
    while (n--) *p++ = *q++;
    return d;
}

size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }

/* libgcc division-by-zero trap lands here (linked -lgcc, no libc) */
int raise(int sig) { (void)sig; for (;;) sys3(NR_exit_group, 128, 0, 0); }

static size_t slen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }

static void out(const char *s) { sys3(NR_write, 1, (long)s, (long)slen(s)); }

static void outnum(long v)
{
    char b[24];
    int i = (int)sizeof(b) - 1, neg = v < 0;
    unsigned long u = neg ? (unsigned long)(-v) : (unsigned long)v;
    b[i] = '\0';
    if (!u) b[--i] = '0';
    while (u) { b[--i] = (char)('0' + (u % 10)); u /= 10; }
    if (neg) b[--i] = '-';
    out(&b[i]);
}

static void outhex(unsigned v)
{
    char b[3] = { "0123456789abcdef"[(v >> 4) & 15], "0123456789abcdef"[v & 15], 0 };
    out(b);
}

static void msleep(long ms)
{
    struct { long sec, nsec; } ts;
    ts.sec = ms / 1000;
    ts.nsec = (ms % 1000) * 1000000L;
    sys3(NR_nanosleep, (long)&ts, 0, 0);
}

/* ---------- if_up (mirrors app_boot FUN_0003a958) ---------- */

static void set_if_up(const char *name)
{
    char ifr[40];
    long fd = sys3(NR_socket, AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;
    memset(ifr, 0, sizeof(ifr));
    memcpy(ifr, name, slen(name));
    if (sys3(NR_ioctl, fd, SIOCGIFFLAGS, (long)ifr) == 0) {
        short flags = *(short *)(ifr + 16);
        *(short *)(ifr + 16) = flags | IFF_UP;
        sys3(NR_ioctl, fd, SIOCSIFFLAGS, (long)ifr);
    }
    sys3(NR_close, fd, 0, 0);
}

/* Does the interface currently hold a non-zero IPv4 address?
 * Used to supervise the link: the camera may sit somewhere unreachable,
 * so it must recover by itself when the AP or lease disappears. */
static int if_has_ip(const char *name)
{
    char ifr[40];
    long fd = sys3(NR_socket, AF_INET, SOCK_DGRAM, 0);
    int ok = 0;
    if (fd < 0) return 0;
    memset(ifr, 0, sizeof(ifr));
    memcpy(ifr, name, slen(name));
    if (sys3(NR_ioctl, fd, SIOCGIFADDR, (long)ifr) == 0) {
        /* ifr[16..] is the returned struct sockaddr_in: addr at +20 */
        if (*(unsigned *)(ifr + 20) != 0) ok = 1;
    }
    sys3(NR_close, fd, 0, 0);
    return ok;
}

static void run_shell(const char *cmd)
{
    long pid;
    out("run_shell: fork...\n");
    pid = sys3(NR_fork, 0, 0, 0);
    out("run_shell: fork ret="); outnum(pid); out("\n");
    if (pid == 0) {
        char *argv[4];
        char *envp[2];
        argv[0] = "sh"; argv[1] = "-c"; argv[2] = (char *)cmd; argv[3] = 0;
        envp[0] = "PATH=/bin:/sbin:/usr/bin:/usr/sbin:/moobox/bin";
        envp[1] = 0;
        sys3(NR_execve, (long)"/bin/sh", (long)argv, (long)envp);
        sys3(NR_exit_group, 127, 0, 0);
    }
    /* parent: fire and forget (init reaps) */
}

static void fmt_ip(char *dst, const unsigned char *p)
{
    int n = 0, i;
    for (i = 0; i < 4; i++) {
        int v = p[i];
        char tmp[4]; int t = 0;
        if (v == 0) tmp[t++] = '0';
        while (v) { tmp[t++] = (char)('0' + v % 10); v /= 10; }
        while (t) dst[n++] = tmp[--t];
        if (i < 3) dst[n++] = '.';
    }
    dst[n] = 0;
}

static char cfg_ip[16], cfg_mask[16], cfg_gw[16], cfg_dns[16]; /* optional static-IP override from wifi.conf */
static void get_if_ip_str(const char *name, char *out16)
{
    char ifr[40];
    long fd = sys3(NR_socket, AF_INET, SOCK_DGRAM, 0);
    out16[0] = 0;
    if (fd < 0) return;
    memset(ifr, 0, sizeof(ifr));
    memcpy(ifr, name, slen(name));
    if (sys3(NR_ioctl, fd, SIOCGIFADDR, (long)ifr) == 0 && *(unsigned *)(ifr + 20) != 0)
        fmt_ip(out16, (unsigned char *)(ifr + 20));
    sys3(NR_close, fd, 0, 0);
}
static int valid_ip(const char *s);
static void copy_str(char *dst, const char *src);

static void apply_netinfo(const unsigned char *a, int has_dns2)
{
    char ip[16], mask[16], gw[16], dns[16], dns2[16], cmd[256];
    char *w = cmd;
    const char *pre = "ifconfig iot0 ";
    const char *mid1 = " netmask ";
    const char *mid2 = "; route add default gw ";
    const char *mid3 = " 2>/dev/null; echo nameserver ";
    const char *mid4 = " > /tmp/resolv.conf; echo nameserver ";
    const char *suf = " >> /tmp/resolv.conf";
    const char *s;

    fmt_ip(ip, a); fmt_ip(mask, a + 4); fmt_ip(gw, a + 8); fmt_ip(dns, a + 12);
    if (has_dns2) fmt_ip(dns2, a + 16);
    /* wifi.conf static override: replace DHCP values field by field when
     * valid dotted quads are configured (ip= is the key that enables it). */
    if (valid_ip(cfg_ip)) {
        copy_str(ip, cfg_ip);
        if (valid_ip(cfg_mask)) copy_str(mask, cfg_mask);
        if (valid_ip(cfg_gw)) copy_str(gw, cfg_gw);
        if (valid_ip(cfg_dns)) copy_str(dns, cfg_dns);
        out("static ip from wifi.conf overriding DHCP\n");
    }

    for (s = pre; *s; s++) *w++ = *s;
    for (s = ip; *s; s++) *w++ = *s;
    for (s = mid1; *s; s++) *w++ = *s;
    for (s = mask; *s; s++) *w++ = *s;
    for (s = mid2; *s; s++) *w++ = *s;
    for (s = gw; *s; s++) *w++ = *s;
    for (s = mid3; *s; s++) *w++ = *s;
    for (s = dns; *s; s++) *w++ = *s;
    if (has_dns2) {
        for (s = mid4; *s; s++) *w++ = *s;
        for (s = dns2; *s; s++) *w++ = *s;
    }
    for (s = suf; *s; s++) *w++ = *s;
    *w = 0;

    out("apply netinfo: "); out(cmd); out("\n");
    run_shell(cmd);
}

/* ---------- netlink MCU channel ---------- */

static long nlfd = -1;
static unsigned long ev_counts[256];
static unsigned long tx_b0 = 0, tx_2d = 0;
static int creds_valid = 0;
static unsigned char creds_pl[129];
static int got_netinfo = 0;
static int disconn_seen = 0;   /* MCU reported WiFi disconnect (EV 0x61) */
static int persist_wanted = 0; /* wifi.conf asked us to copy creds to mtd5 */
static int persist_force = 0;  /* rewrite even if the block already matches */

/* Battery / radio status from the MCU's status reply (event 0x22). Field
 * offsets taken from stock app_boot's oslink dispatcher (FUN_0003aeec), where
 * payload base = frame + 5: state u8 @+6, percent u16 @+7, vbat i32 @+9,
 * ibat i32 @+13, rssi i8 @+18. */
static int bat_pct = -1;       /* raw MCU 'battery_perc' field (not a %) */
static int bat_state = -1;     /* 1 in use, 2 charging, 3 charged/full */
static long bat_vbat = 0;      /* millivolts reported by the MCU */
static long bat_ibat = 0;      /* current reported by the MCU */
static int bat_rssi = 0;
static int bat_temp_adc = -9999;  /* pir_temp_adc: i16 @EV22 payload+44, raw ADC */
static long boot_code = -1;       /* EV21 boot reason (01 poweroff 02 poweron
                                     06 reset 21 wifi 81 pir 85 ring) */
static long boot_ring = -1;       /* EV21 ring/button field */
static int pir_enable = -1;       /* EV21 PIR_Enable byte */
static long md_time = -1;         /* EV21 MD_TIME field */
static int led_last_auto = -2;    /* last automatic SetBatLed mode sent */

static int decode_bat_state(int raw)
{
    /* stock FUN_00039d50 bitfield logic (bits 0..2) */
    int b0 = raw & 1, b1 = (raw >> 1) & 1, b2 = (raw >> 2) & 1;
    if (b1 && b0 && !b2) return 1;
    if (!b1 && b0) return 2;
    if (b1 && !b0) return 3;
    return 1;
}

static const char *boot_name(long c)
{
    switch (c) {
    case 0x00: return "poweron";
    case 0x01: return "poweroff";
    case 0x02: return "poweron";
    case 0x06: return "reset";
    case 0x21: return "wifi";
    case 0x81: return "pir";
    case 0x85: return "ring";
    default: return "?";
    }
}

static void app_str(char *b, int *n, const char *s)
{
    while (*s) b[(*n)++] = *s++;
}

static void app_num(char *b, int *n, long v)
{
    char t[12];
    int k = 0;
    unsigned long u = v < 0 ? (unsigned long)(-v) : (unsigned long)v;
    if (v < 0) b[(*n)++] = '-';
    if (!u) t[k++] = '0';
    while (u) { t[k++] = (char)('0' + (u % 10)); u /= 10; }
    while (k) b[(*n)++] = t[--k];
}

/* Publish the latest MCU status to /tmp/bat.txt so it can be read over
 * telnet (or served by anything that can read a file). */
static void bat_write_file(void)
{
    char b[320];
    int n = 0;
    long fd;
    if (bat_state < 0) return;
    app_str(b, &n, "state=");   app_num(b, &n, bat_state); b[n++] = '\n';
    app_str(b, &n, "state_dec="); app_num(b, &n, decode_bat_state(bat_state)); b[n++] = '\n';
    if (bat_temp_adc != -9999) { app_str(b, &n, "pir_temp_adc="); app_num(b, &n, bat_temp_adc); b[n++] = '\n'; }
    if (boot_code >= 0) { app_str(b, &n, "boot="); app_num(b, &n, boot_code); b[n++] = '\n'; }
    if (boot_ring >= 0) { app_str(b, &n, "ring="); app_num(b, &n, boot_ring); b[n++] = '\n'; }
    if (pir_enable >= 0) { app_str(b, &n, "pir_enable="); app_num(b, &n, pir_enable); b[n++] = '\n'; }
    if (md_time >= 0) { app_str(b, &n, "md_time="); app_num(b, &n, md_time); b[n++] = '\n'; }
    app_str(b, &n, "vbat_mv="); app_num(b, &n, bat_vbat); b[n++] = '\n';
    app_str(b, &n, "curr=");    app_num(b, &n, bat_ibat); b[n++] = '\n';
    app_str(b, &n, "rssi=");    app_num(b, &n, bat_rssi); b[n++] = '\n';
    app_str(b, &n, "bat_raw="); app_num(b, &n, bat_pct); b[n++] = '\n';
    fd = sys3(NR_open, (long)"/tmp/bat.txt", 0x241, 0644);
    if (fd >= 0) {
        sys3(NR_write, fd, (long)b, n);
        sys3(NR_close, fd, 0, 0);
    }
}

/* Param partition (mtd5, "param") credential layout, from app_boot:
 *   base + 0    = 1                 (configured flag)
 *   base + 1    = SSID  [128 bytes]
 *   base + 129  = PSK   [128 bytes]
 *   base + 257  = 1                 (second flag)
 * Only the 4 KiB erase block holding this region is rewritten. */
#define PARAM_BASE   1024
#define PARAM_BLKSZ  4096
#define MEMERASE     0x40084d02

/* --- WiFi credentials -------------------------------------------------
 * Sources, in priority order:
 *  1. /tmp/sdcard/wifi.conf (user-provisioned from the SD card; the
 *     supported way to (re)provision after flashing custom firmware,
 *     since the vendor app cannot provision this firmware):
 *         ssid=<network name>
 *         psk=<password>
 *     (# comments and blank lines ignored; CR/LF tolerated.)
 *  2. /dev/mtd5 param partition (stock provisioning): SSID @1025, PSK @1153.
 * Re-evaluated every 30s until EV_NET arrives, so a late-mounted SD card
 * or a wifi.conf dropped in later still takes effect. PSK is never logged.
 */
static int ci_eq(const char *a, const char *b, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        int ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return 0;
    }
    return 1;
}

static int valid_ip(const char *s)
{
    int parts = 0, val = 0, digits = 0;
    if (!s[0]) return 0;
    for (;; s++) {
        if (*s >= '0' && *s <= '9') { val = val * 10 + (*s - '0'); digits++; if (val > 255) return 0; }
        else if (*s == '.') { if (!digits) return 0; parts++; val = 0; digits = 0; }
        else if (*s == 0) break;
        else return 0;
    }
    return parts == 3 && digits > 0;
}

static void copy_str(char *dst, const char *src)
{
    int i = 0;
    while (src[i] && i < 15) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

static int sd_creds(char *ssid, char *psk)
{
    long fd = sys3(NR_open, (long)"/tmp/sdcard/wifi.conf", 0, 0);
    char line[160];
    int n = 0, have_s = 0;
    cfg_ip[0] = cfg_mask[0] = cfg_gw[0] = cfg_dns[0] = 0;
    persist_wanted = 0;
    persist_force = 0;
    if (fd < 0) return 0;
    memset(ssid, 0, 64);
    memset(psk, 0, 64);
    for (;;) {
        char c;
        long r = sys3(NR_read, fd, (long)&c, 1);
        if (r <= 0 || c == '\n') {
            int end = n, i = 0;
            while (end > 0 && (line[end-1] == '\r' || line[end-1] == ' ' || line[end-1] == '\t')) end--;
            line[end] = 0;
            while (i < end && (line[i] == ' ' || line[i] == '\t')) i++;
            if (i < end && line[i] != '#') {
                char *val = 0, *dst = 0;
                int dstmax = 63;
                if (end - i >= 5 && ci_eq(line + i, "ssid=", 5)) { val = line + i + 5; dst = ssid; }
                else if (end - i >= 4 && ci_eq(line + i, "psk=", 4)) { val = line + i + 4; dst = psk; }
                else if (end - i >= 3 && ci_eq(line + i, "ip=", 3)) { val = line + i + 3; dst = cfg_ip; dstmax = 15; }
                else if (end - i >= 5 && ci_eq(line + i, "mask=", 5)) { val = line + i + 5; dst = cfg_mask; dstmax = 15; }
                else if (end - i >= 3 && ci_eq(line + i, "gw=", 3)) { val = line + i + 3; dst = cfg_gw; dstmax = 15; }
                else if (end - i >= 4 && ci_eq(line + i, "dns=", 4)) { val = line + i + 4; dst = cfg_dns; dstmax = 15; }
                else if (end - i >= 8 && ci_eq(line + i, "persist=", 8)) {
                    /* persist=1 asks us to copy these credentials into the
                     * param partition so the SD card can be removed. */
                    char *v = line + i + 8;
                    while (*v == ' ' || *v == '\t') v++;
                    if (*v == '1' || *v == 'y' || *v == 'Y' || *v == 't' || *v == 'T')
                        persist_wanted = 1;
                    else if (*v == 'f' || *v == 'F') {
                        persist_wanted = 1;
                        persist_force = 1;
                    }
                }
                if (val) {
                    int k = 0, j = 0;
                    while (val[k] == ' ' || val[k] == '\t') k++;
                    while (val[k] && j < dstmax) dst[j++] = val[k++];
                    dst[j] = 0;
                    if (dst == ssid) have_s = 1;
                }
            }
            n = 0;
            if (r <= 0) break;
            continue;
        }
        if (n < (int)sizeof(line) - 1) line[n++] = c;
    }
    sys3(NR_close, fd, 0, 0);
    return have_s && ssid[0];
}

static int load_creds(char *ssid, char *psk)   /* 1 = sdcard, 2 = mtd5, 0 = none */
{
    long fd;
    if (sd_creds(ssid, psk)) return 1;
    memset(ssid, 0, 64); memset(psk, 0, 64);
    fd = sys3(NR_open, (long)"/dev/mtd5", 0, 0);
    if (fd >= 0) {
        sys3(NR_lseek, fd, 1025, 0);
        sys3(NR_read, fd, (long)ssid, 63);
        sys3(NR_lseek, fd, 1153, 0);
        sys3(NR_read, fd, (long)psk, 63);
        sys3(NR_close, fd, 0, 0);
        ssid[63] = 0; psk[63] = 0;
    }
    return ssid[0] ? 2 : 0;
}

static void send_cmd(unsigned char cmd, const void *payload, int plen)
{
    unsigned char buf[2048];

    int inner = plen + 5;
    int total = inner < 0x20 ? 0x30 : inner + 16;
    unsigned char *p = buf + 16;

    memset(buf, 0, sizeof(buf));
    /* nlmsghdr */
    *(unsigned *)(buf) = (unsigned)total;
    *(unsigned short *)(buf + 4) = 0;     /* type */
    *(unsigned short *)(buf + 6) = 0;     /* flags */
    *(unsigned *)(buf + 8) = 0;           /* seq */
    *(unsigned *)(buf + 12) = NL_PID;     /* pid */
    /* inner oslink frame */
    p[0] = 0x68;
    p[1] = (unsigned char)(inner & 0xff);
    p[2] = (unsigned char)((inner >> 8) & 0xff);
    p[3] = cmd;
    p[4] = 0;
    if (plen > 0) memcpy(p + 5, payload, (size_t)plen);

    {
        unsigned char dst[12];
        memset(dst, 0, sizeof(dst));
        *(unsigned short *)dst = AF_NETLINK;
        sys6(NR_sendto, nlfd, (long)buf, total, 0, (long)dst, 12);
    }
    msleep(10);
}

/* drain for ms milliseconds, dispatching events; returns EV 0x22 count seen */
static int drain(long ms)
{
    unsigned char buf[2048];
    int got22 = 0;
    long waited = 0;

    while (waited < ms) {
        struct { long fd; short events, revents; } pfd;
        long slice = 100;
        if (waited + slice > ms) slice = ms - waited;
        pfd.fd = nlfd; pfd.events = 1; pfd.revents = 0; /* POLLIN */
        {
            long r = sys3(NR_poll, (long)&pfd, 1, slice);
            if (r < 0) { msleep(50); waited += 50; continue; }
            if (r == 0) { waited += slice; continue; }
        }
        {
            long r;
            memset(buf, 0, 64);
            r = sys6(NR_recvfrom, nlfd, (long)buf, (long)sizeof(buf), 0, 0, 0);
            if (r <= 16) { msleep(20); waited += 20; continue; }
            {
                unsigned nlen = *(unsigned *)buf;
                const unsigned char *in = buf + 16;
                unsigned char type;
                if (nlen < 21 || nlen > (unsigned)r + 16) { waited += 20; continue; }
                type = in[3];
                ev_counts[type]++;
                out("EV "); outhex(type); out(" nl="); outnum(nlen); out("\n");
                if (type == 0x22) {
                    got22++;
                    /* dump the status payload once in a while so the field
                     * layout can be verified against real values */
                    if ((got22 % 12) == 1) {
                        int k;
                        out("EV22 raw:");
                        for (k = 5; k < 56; k++) { out(" "); outhex(in[k]); }
                        out("\n");
                    }
                    /* status reply carries the battery and RSSI */
                    if (nlen >= 16 + 5 + 24) {
                        bat_state = in[11];
                        bat_pct = in[12] | (in[13] << 8);
                        bat_vbat = (long)(in[14] | (in[15] << 8) | (in[16] << 16) | (in[17] << 24));
                        bat_ibat = (long)(in[18] | (in[19] << 8) | (in[20] << 16) | (in[21] << 24));
                        bat_rssi = (signed char)in[23];
                        if (nlen >= 67) /* extended payload: pir_temp_adc i16 @P+44 */
                            bat_temp_adc = (short)(in[49] | (in[50] << 8));
                        bat_write_file();
                    }
                } else if (type == 0x23) {          /* MCU time reply: u32 epoch @P+0 */
                    if (nlen >= 25) {
                        unsigned long epoch = in[5] | (in[6] << 8) | (in[7] << 16) | ((unsigned long)in[8] << 24);
                        if (epoch > 1577836800UL && epoch < 4102444800UL) {
                            long tv[2];
                            tv[0] = (long)epoch; tv[1] = 0;
                            long r = sys3(NR_settimeofday, (long)tv, 0, 0);
                            out("EV23 time sync epoch="); outnum((long)epoch);
                            out(" settimeofday ret="); outnum(r); out("\n");
                        } else {
                            out("EV23 time implausible epoch="); outnum((long)epoch);
                            out(" raw:");
                            { int k; for (k = 5; k < 17; k++) { out(" "); outhex(in[k]); } }
                            out("\n");
                        }
                    }
                } else if (type == 0x21) {          /* boot status: BOOT u32 @P+4, Ring u32 @P+8, PIR_Enable u8 @P+12, MD_TIME u32 @P+13 */
                    if (nlen >= 38) {
                        boot_code = (long)(in[9] | (in[10] << 8) | (in[11] << 16) | (in[12] << 24));
                        boot_ring = (long)(in[13] | (in[14] << 8) | (in[15] << 16) | (in[16] << 24));
                        pir_enable = in[17];
                        md_time = (long)(in[18] | (in[19] << 8) | (in[20] << 16) | (in[21] << 24));
                        out("EV21 boot="); outnum(boot_code); out(" ("); out(boot_name(boot_code)); out(")");
                        out(" ring="); outnum(boot_ring);
                        out(" pir_enable="); outnum(pir_enable);
                        out(" md_time="); outnum(md_time); out("\n");
                        bat_write_file();
                    }
                } else if (type == 0x51) {          /* EVENT_NET */
                    got_netinfo = 1;
                    if (nlen >= 37) apply_netinfo(in + 5, 0);
                    { unsigned char one = 1; send_cmd(0x62, &one, 1); } /* app_boot net-up ack */
                } else if (type == 0x54) {          /* EVENT_NET2 */
                    got_netinfo = 1;
                    if (nlen >= 41) apply_netinfo(in + 5, 1);
                    { unsigned char one = 1; send_cmd(0x62, &one, 1); } /* app_boot net-up ack */
                } else if (type == 0x80) {          /* ACK */
                    out("ACK sub="); outhex(in[5]);
                    if (nlen >= 26) { out(" ret="); outnum(*(int *)(in + 6)); }
                    out("\n");
                } else if (type == 0x61) {
                    out("EV wifi-disconnect(0x61) -> will reconnect\n");
                    disconn_seen = 1;
                }
            }
        }
    }
    return got22;
}

static long mcu_rtc_last_set = 0;
static void summary(void)
{
    int i;
    out("heart up: tx_b0="); outnum((long)tx_b0);
    out(" tx_2d="); outnum((long)tx_2d);
    out(" ev22="); outnum((long)ev_counts[0x22]);
    out(" ev51="); outnum((long)ev_counts[0x51]);
    out(" ev54="); outnum((long)ev_counts[0x54]);
    out(" ev80="); outnum((long)ev_counts[0x80]);
    out(" | st="); outnum(bat_state);
    out(" vbat_mv="); outnum(bat_vbat);
    out(" curr="); outnum(bat_ibat);
    out(" rssi="); outnum(bat_rssi);
    out(" bat_raw="); outnum(bat_pct);
    out("\n");
    (void)i;
}

/* Copy credentials into the param partition so the SD card can be removed.
 * Opt-in only (wifi.conf line "persist=1"). Rewrites just the 4 KiB erase
 * block that holds the credentials, byte for byte identical apart from those
 * fields, then reads it back to verify. Skips the write entirely when the
 * block already holds the requested credentials (no needless erase/wear).
 * NOTE: the param partition also holds SN/MAC; we never touch those fields,
 * which is why the whole block is read first and written back unmodified
 * except for the credential bytes. */
static int persist_to_mtd5(const char *ssid, const char *psk)
{
    static unsigned char blk[PARAM_BLKSZ];
    static unsigned char chk[PARAM_BLKSZ];
    unsigned int ei[2];
    long fd;
    int i, same = 1;

    fd = sys3(NR_open, (long)"/dev/mtd5", 0, 0);   /* O_RDONLY for compare */
    if (fd < 0) { out("persist: cannot open /dev/mtd5\n"); return -1; }
    sys3(NR_lseek, fd, 0, 0);
    if (sys3(NR_read, fd, (long)blk, PARAM_BLKSZ) != PARAM_BLKSZ) {
        out("persist: cannot read param block\n");
        sys3(NR_close, fd, 0, 0);
        return -2;
    }
    sys3(NR_close, fd, 0, 0);

    if (blk[PARAM_BASE] != 1 || blk[PARAM_BASE + 257] != 1) same = 0;
    /* compare against the 64-byte credential buffers (fully zeroed by the
     * loaders); the remaining bytes of each 128-byte field must be zero */
    for (i = 0; same && i < 64; i++)
        if (blk[PARAM_BASE + 1 + i] != (unsigned char)ssid[i]) same = 0;
    for (i = 64; same && i < 128; i++)
        if (blk[PARAM_BASE + 1 + i] != 0) same = 0;
    for (i = 0; same && i < 64; i++)
        if (blk[PARAM_BASE + 129 + i] != (unsigned char)psk[i]) same = 0;
    for (i = 64; same && i < 128; i++)
        if (blk[PARAM_BASE + 129 + i] != 0) same = 0;
    if (same && !persist_force) {
        out("persist: mtd5 already holds these credentials, skipping write\n");
        return 0;
    }

    /* patch the credentials into the copy of the block */
    blk[PARAM_BASE] = 1;
    memset(blk + PARAM_BASE + 1, 0, 128);
    for (i = 0; i < 127 && ssid[i]; i++) blk[PARAM_BASE + 1 + i] = (unsigned char)ssid[i];
    memset(blk + PARAM_BASE + 129, 0, 128);
    for (i = 0; i < 127 && psk[i]; i++) blk[PARAM_BASE + 129 + i] = (unsigned char)psk[i];
    blk[PARAM_BASE + 257] = 1;

    fd = sys3(NR_open, (long)"/dev/mtd5", 2, 0);   /* O_RDWR */
    if (fd < 0) { out("persist: cannot open /dev/mtd5 for write\n"); return -3; }
    ei[0] = 0; ei[1] = PARAM_BLKSZ;
    if (sys3(NR_ioctl, fd, MEMERASE, (long)ei) != 0) {
        out("persist: MEMERASE failed\n");
        sys3(NR_close, fd, 0, 0);
        return -4;
    }
    sys3(NR_lseek, fd, 0, 0);
    if (sys3(NR_write, fd, (long)blk, PARAM_BLKSZ) != PARAM_BLKSZ) {
        out("persist: write failed\n");
        sys3(NR_close, fd, 0, 0);
        return -5;
    }
    sys3(NR_close, fd, 0, 0);

    /* read back and verify */
    fd = sys3(NR_open, (long)"/dev/mtd5", 0, 0);
    if (fd < 0) { out("persist: verify open failed\n"); return -6; }
    sys3(NR_lseek, fd, 0, 0);
    if (sys3(NR_read, fd, (long)chk, PARAM_BLKSZ) != PARAM_BLKSZ) {
        out("persist: verify read failed\n");
        sys3(NR_close, fd, 0, 0);
        return -7;
    }
    sys3(NR_close, fd, 0, 0);
    for (i = 0; i < PARAM_BLKSZ; i++) {
        if (chk[i] != blk[i]) {
            out("persist: VERIFY MISMATCH at "); outnum(i); out("\n");
            return -8;
        }
    }
    out("persist: credentials written to /dev/mtd5 and verified\n");
    return 0;
}

/* Read the current credentials and ask the MCU to (re)connect. Called at
 * boot and on every recovery attempt, so a wifi.conf that shows up later
 * (late SD mount, card inserted, or edited in place) is picked up. */
static void wifi_connect_now(void)
{
    char ssid[64], psk[64];
    int src = load_creds(ssid, psk);
    if (!src) {
        out("no creds (no sdcard wifi.conf, mtd5 empty)\n");
        return;
    }
    {
        unsigned char pl[129];
        memset(pl, 0, sizeof(pl));
        memcpy(pl, ssid, slen(ssid));
        memcpy(pl + 64, psk, slen(psk));
        pl[128] = 0;
        out("oslink WIFI_CONNECT ssid="); out(ssid);
        out(src == 1 ? " src=sdcard\n" : " src=mtd5\n");
        send_cmd(0x60, pl, 129);
        creds_valid = 1;
        memcpy(creds_pl, pl, 129);
        /* opt-in: copy SD credentials into the param partition so the card
         * can be taken out afterwards. Never runs for mtd5-sourced creds. */
        if (src == 1 && persist_wanted) persist_to_mtd5(ssid, psk);
    }
}

void _start(void)
{

    long tries;

    out("mcu_heart: starting\n");

    for (tries = 0; tries < 20; tries++) {
        set_if_up("iot0");
        set_if_up("lo");
        msleep(200);
    }
    set_if_up("iot0");
    set_if_up("lo");

    /* open netlink, bind pid 100; retry while app_boot still holds it */
    for (;;) {
        unsigned char sa[12];
        nlfd = sys3(NR_socket, AF_NETLINK, SOCK_RAW, NL_PROTO);
        if (nlfd < 0) { out("socket failed\n"); msleep(1000); continue; }
        memset(sa, 0, sizeof(sa));
        *(unsigned short *)sa = AF_NETLINK;
        *(unsigned *)(sa + 4) = NL_PID;
        if (sys3(NR_bind, nlfd, (long)sa, 12) == 0) break;
        out("bind pid100 busy, retry\n");
        sys3(NR_close, nlfd, 0, 0);
        msleep(1000);
    }
    out("bound pid100, init handshake\n");

    /* mirrors mo_mcu_init + CheckVersion + GetStatus */
    send_cmd(0x25, 0, 0);
    send_cmd(0x23, 0, 0);
    {
        unsigned char b = 0;
        send_cmd(0x3d, &b, 1);       /* SetBatLed(0) */
    }
    send_cmd(0xb0, 0, 0);
    send_cmd(0x20, 0, 0);            /* GetVersion */
    send_cmd(0x21, 0, 0);            /* GetStatus */
    drain(500);

    /*
     * WiFi connect via oslink cmd 0x60 (mirrors app_boot FUN_0003cca0):
     * payload = ssid[64] + psk[64] + type(0) = 129 bytes, creds read at
     * runtime: /tmp/sdcard/wifi.conf (ssid=/psk=) takes precedence,
     * else /dev/mtd5 (param partition): SSID @1025, PSK @1153.
     * The MCU associates + DHCPs itself and replies with EV_NET (0x51/0x54),
     * which drain() applies to iot0.
     */
    wifi_connect_now();

    out("entering 1Hz heartbeat loop\n");
    {
        long i = 0;
        long down = 1;   /* ticks without an address; 1 so first retry is at 30s */
        for (;;) {
            out("iter "); outnum(i); out("\n");
            send_cmd(0xb0, 0, 0);
            tx_b0++;
            if (i % 5 == 0) {
                send_cmd(0x2d, 0, 0);
                tx_2d++;
            }
            drain(1000);

            /* ---- link supervision / self-heal ----
             * The camera can be mounted out of reach, so it must come back
             * on its own: the MCU tells us when the AP drops (EV 0x61), and
             * we also poll iot0 for a live address in case the lease is
             * lost silently. Every retry re-reads the credentials, so a
             * wifi.conf that appears later (late SD mount, card inserted,
             * or edited) is picked up without a reboot. */
            if (disconn_seen) {
                disconn_seen = 0;
                out("reconnect after disconnect event\n");
                got_netinfo = 0;
                down = 0;
                wifi_connect_now();
            }
            if (!if_has_ip("iot0")) {
                if (got_netinfo) {
                    out("iot0 lost its address -> reconnect\n");
                    got_netinfo = 0;
                    down = 0;
                }
                down++;
                if (down == 1 || (down % 30) == 0) {
                    out("link down for "); outnum(down); out("s, retrying\n");
                    wifi_connect_now();
                }
            } else if (down > 1) {
                out("iot0 back up after "); outnum(down); out("s\n");
                down = 0;
            } else {
                down = 0;
            }
            /* Static-IP supervision: wifi.conf may only become readable
             * after first connect (late SD mount at boot) or be edited on
             * a running camera. Every 30s re-read it; if a valid static
             * ip= differs from the current address, reconnect so the
             * override is applied via the normal EV_NET path. */
            /* Manual LED trigger (empirical/debug + future alert hook):
             * if /tmp/setled exists, its first integer is sent as
             * SetBatLed (oslink 0x3d) and the file is removed. */
            {
                long lfd = sys3(NR_open, (long)"/tmp/setled", 0, 0);
                if (lfd >= 0) {
                    char lb[8];
                    long lr = sys3(NR_read, lfd, (long)lb, 7);
                    sys3(NR_close, lfd, 0, 0);
                    sys3(NR_unlink, (long)"/tmp/setled", 0, 0);
                    if (lr > 0) {
                        int v = 0, any = 0, k;
                        lb[lr] = 0;
                        for (k = 0; lb[k]; k++) {
                            if (lb[k] >= '0' && lb[k] <= '9') { v = v * 10 + (lb[k] - '0'); any = 1; }
                            else if (any) break;
                        }
                        if (any) {
                            unsigned char bc = (unsigned char)v;
                            send_cmd(0x3d, &bc, 1);
                            led_last_auto = -2;
                            out("LED SetBatLed manual="); outnum(v); out("\n");
                        }
                    }
                }
            }
            if ((i % 30) == 29) {
                char ss[64], ps[64], cur[16];
                load_creds(ss, ps);
                if (valid_ip(cfg_ip)) {
                    get_if_ip_str("iot0", cur);
                    int same = 1, k;
                    for (k = 0; k < 16; k++) if (cur[k] != cfg_ip[k]) { same = 0; break; }
                    if (!same) {
                        out("static ip pending ("); out(cur); out(" -> "); out(cfg_ip); out("), reconnecting\n");
                        got_netinfo = 0;
                        wifi_connect_now();
                    }
                }
            }
            i++;
            if (i % 60 == 0) summary();
        }
    }
}
