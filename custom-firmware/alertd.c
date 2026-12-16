/* alertd - camera alerting daemon for the BCR2 V10 custom firmware.
 *
 * Monitors battery (MCU /tmp/bat.txt), SD storage, AI person detections
 * (/tmp/ai_last.txt) and boot, and notifies via any configured channels:
 *   - HTTP webhook (plain http:// URLs only: LAN services like a self-hosted
 *     ntfy/Gotify/Home Assistant webhook, or a script on a LAN host)
 *   - email via a plain SMTP relay on the LAN (no TLS/auth - point it at a
 *     local postfix/ISP relay; email-to-SMS gateway addresses work too)
 *   - speaker tones through app_media's audio-output IPC (no TTS engine
 *     exists on the camera, so alerts are tone patterns)
 *
 * Config: /tmp/sdcard/alert.conf (key=value, # comments), defaults below.
 *   webhook=http://<lan-host>:8123/api/webhook/camera
 *   email=you@example.com
 *   smtp=<lan-host>               (optional :port, default 25)
 *   from=camera@local             (optional)
 *   speak=1  vol=60               (speaker tones; vol 0..100-ish)
 *                              DEFAULT OFF (see speak_tone warning)
 *   ping=300                      (heartbeat webhook every N s, 0=off)
 *   person_alert=1 sd_alert=1 battery_alert=1
 * With no config at all it still runs and plays speaker tones; network
 * channels stay off until configured.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <math.h>
#include <time.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <arpa/inet.h>

static char CFG_WEBHOOK[256] = "";
static char CFG_EMAIL[128] = "";
static char CFG_SMTP[128] = "";
static char CFG_FROM[128] = "camera@local";
static int CFG_SPEAK = 0, CFG_VOL = 60, CFG_PING = 300; /* tones default OFF: AO_START currently kills the video feed (see speak_tone) */
static int CFG_PERSON = 1, CFG_SD = 1, CFG_BATT = 1, CFG_LOADED = 0;
static int CFG_SPK_PERSON = 1, CFG_SPK_BATT = 1, CFG_SPK_SD = 1, CFG_SPK_BOOT = 1;
static int CFG_PERSON_CD = 60;

static double mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static double uptime_s(void)
{
    FILE *f = fopen("/proc/uptime", "r");
    double u = 0;
    if (f) { if (fscanf(f, "%lf", &u) != 1) u = 0; fclose(f); }
    return u;
}

static int kv_get(const char *path, const char *key, char *out, int max)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[512];
    int lk = (int)strlen(key);
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || !*p) continue;
        if (strncmp(p, key, lk) == 0 && p[lk] == '=') {
            p += lk + 1;
            int n = 0;
            while (*p && *p != '\n' && *p != '\r' && n < max - 1) {
                if (n == 0 && (*p == ' ' || *p == '\t')) { p++; continue; }
                out[n++] = *p++;
            }
            /* trim trailing spaces */
            while (n > 0 && (out[n-1] == ' ' || out[n-1] == '\t')) n--;
            out[n] = 0;
            fclose(f);
            return 0;
        }
    }
    fclose(f);
    return -1;
}

static void load_config(void)
{
    const char *path = "/tmp/sdcard/alert.conf";
    struct stat st;
    if (stat(path, &st) != 0) return; /* SD not mounted yet; retry next loop */
    char v[256];
    CFG_WEBHOOK[0] = CFG_EMAIL[0] = CFG_SMTP[0] = 0;
    CFG_FROM[0] = 0;
    strcpy(CFG_FROM, "camera@local");
    CFG_SPEAK = 0; CFG_VOL = 60; CFG_PING = 300;
    CFG_PERSON = CFG_SD = CFG_BATT = 1;
    CFG_SPK_PERSON = CFG_SPK_BATT = CFG_SPK_SD = CFG_SPK_BOOT = 1;
    CFG_PERSON_CD = 60;
    if (kv_get(path, "webhook", v, sizeof(v)) == 0) snprintf(CFG_WEBHOOK, sizeof(CFG_WEBHOOK), "%s", v);
    if (kv_get(path, "email", v, sizeof(v)) == 0) snprintf(CFG_EMAIL, sizeof(CFG_EMAIL), "%s", v);
    if (kv_get(path, "smtp", v, sizeof(v)) == 0) snprintf(CFG_SMTP, sizeof(CFG_SMTP), "%s", v);
    if (kv_get(path, "from", v, sizeof(v)) == 0 && v[0]) snprintf(CFG_FROM, sizeof(CFG_FROM), "%s", v);
    if (kv_get(path, "speak", v, sizeof(v)) == 0) CFG_SPEAK = atoi(v);
    if (kv_get(path, "vol", v, sizeof(v)) == 0) CFG_VOL = atoi(v);
    if (kv_get(path, "ping", v, sizeof(v)) == 0) CFG_PING = atoi(v);
    if (kv_get(path, "person_alert", v, sizeof(v)) == 0) CFG_PERSON = atoi(v);
    if (kv_get(path, "sd_alert", v, sizeof(v)) == 0) CFG_SD = atoi(v);
    if (kv_get(path, "battery_alert", v, sizeof(v)) == 0) CFG_BATT = atoi(v);
    if (kv_get(path, "speak_person", v, sizeof(v)) == 0) CFG_SPK_PERSON = atoi(v);
    if (kv_get(path, "speak_battery", v, sizeof(v)) == 0) CFG_SPK_BATT = atoi(v);
    if (kv_get(path, "speak_sd", v, sizeof(v)) == 0) CFG_SPK_SD = atoi(v);
    if (kv_get(path, "speak_boot", v, sizeof(v)) == 0) CFG_SPK_BOOT = atoi(v);
    if (kv_get(path, "person_cooldown", v, sizeof(v)) == 0) CFG_PERSON_CD = atoi(v);
    int was = CFG_LOADED;
    CFG_LOADED = 1;
    if (!was)
        fprintf(stderr, "alertd: config webhook=%s email=%s smtp=%s speak=%d (person=%d batt=%d sd=%d boot=%d) ping=%d person_cd=%d\n",
                CFG_WEBHOOK[0] ? CFG_WEBHOOK : "(off)", CFG_EMAIL[0] ? CFG_EMAIL : "(off)",
                CFG_SMTP[0] ? CFG_SMTP : "(off)", CFG_SPEAK,
                CFG_SPK_PERSON, CFG_SPK_BATT, CFG_SPK_SD, CFG_SPK_BOOT,
                CFG_PING, CFG_PERSON_CD);
}

/* ---------------- small TCP helpers ---------------- */
static int tcp_connect_host(const char *host, int port)
{
    struct hostent *he = gethostbyname(host);
    if (!he) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv = { 5, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    memcpy(&sa.sin_addr, he->h_addr_list[0], he->h_length);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) { close(fd); return -1; }
    return fd;
}

static int send_all(int fd, const void *buf, int len)
{
    const char *p = buf;
    while (len > 0) {
        int r = (int)send(fd, p, len, MSG_NOSIGNAL);
        if (r <= 0) return -1;
        p += r; len -= r;
    }
    return 0;
}

static int recv_line(int fd, char *buf, int max)
{
    int n = 0;
    while (n < max - 1) {
        int r = (int)recv(fd, buf + n, 1, 0);
        if (r <= 0) return -1;
        if (buf[n] == '\n') { n++; break; }
        n++;
    }
    buf[n] = 0;
    return n;
}

/* ---------------- webhook (plain HTTP POST) ---------------- */
static int send_webhook(const char *event, const char *subject, const char *body)
{
    const char *url = CFG_WEBHOOK;
    if (strncmp(url, "http://", 7) != 0) return -1;
    url += 7;
    const char *slash = strchr(url, '/');
    char host[128];
    int port = 80;
    const char *path = slash ? slash : "/";
    int hlen = slash ? (int)(slash - url) : (int)strlen(url);
    if (hlen <= 0 || hlen >= (int)sizeof(host)) return -1;
    memcpy(host, url, hlen); host[hlen] = 0;
    char *colon = strrchr(host, ':');
    if (colon) { port = atoi(colon + 1); *colon = 0; }

    char payload[1024];
    int plen = snprintf(payload, sizeof(payload),
        "{\"event\":\"%s\",\"subject\":\"%s\",\"body\":\"%s\",\"camera\":\"BCR2-V10\","
        "\"uptime_s\":%.0f}",
        event, subject, body, uptime_s());

    int fd = tcp_connect_host(host, port);
    if (fd < 0) { fprintf(stderr, "alertd: webhook connect %s:%d failed\n", host, port); return -1; }
    char hdr[512];
    int h = snprintf(hdr, sizeof(hdr),
        "POST %s HTTP/1.1\r\nHost: %s:%d\r\nContent-Type: application/json\r\n"
        "Content-Length: %d\r\nConnection: close\r\n\r\n",
        path, host, port, plen);
    if (send_all(fd, hdr, h) != 0 || send_all(fd, payload, plen) != 0) {
        fprintf(stderr, "alertd: webhook send failed\n"); close(fd); return -1;
    }
    char resp[256];
    (void)recv_line(fd, resp, sizeof(resp));
    close(fd);
    fprintf(stderr, "alertd: webhook %s -> %s\n", event, resp);
    return 0;
}

/* ---------------- email (plain SMTP to a LAN relay) ---------------- */
static int smtp_cmd(int fd, const char *cmd, char *resp, int rmax)
{
    if (cmd && send_all(fd, cmd, (int)strlen(cmd)) != 0) return -1;
    /* read reply (handle multiline "250-..." continuations) */
    resp[0] = 0;
    for (int i = 0; i < 10; i++) {
        char line[512];
        if (recv_line(fd, line, sizeof(line)) < 0) return -1;
        strncat(resp, line, rmax - strlen(resp) - 1);
        if (strlen(line) < 4 || line[3] != '-') break;
    }
    return 0;
}

static int send_email(const char *subject, const char *body)
{
    char host[128];
    int port = 25;
    snprintf(host, sizeof(host), "%s", CFG_SMTP);
    char *colon = strrchr(host, ':');
    if (colon) { port = atoi(colon + 1); *colon = 0; }
    int fd = tcp_connect_host(host, port);
    if (fd < 0) { fprintf(stderr, "alertd: smtp connect %s:%d failed\n", host, port); return -1; }
    char resp[1024], cmd[512];
    if (smtp_cmd(fd, NULL, resp, sizeof(resp)) != 0) { close(fd); return -1; } /* greeting */
    snprintf(cmd, sizeof(cmd), "HELO camera.local\r\n");
    if (smtp_cmd(fd, cmd, resp, sizeof(resp)) != 0) { close(fd); return -1; }
    snprintf(cmd, sizeof(cmd), "MAIL FROM:<%s>\r\n", CFG_FROM);
    if (smtp_cmd(fd, cmd, resp, sizeof(resp)) != 0) { close(fd); return -1; }
    snprintf(cmd, sizeof(cmd), "RCPT TO:<%s>\r\n", CFG_EMAIL);
    if (smtp_cmd(fd, cmd, resp, sizeof(resp)) != 0) { close(fd); return -1; }
    if (smtp_cmd(fd, "DATA\r\n", resp, sizeof(resp)) != 0) { close(fd); return -1; }
    snprintf(cmd, sizeof(cmd), "From: %s\r\nTo: %s\r\nSubject: %s\r\n\r\n%s\r\n.\r\n",
             CFG_FROM, CFG_EMAIL, subject, body);
    if (smtp_cmd(fd, cmd, resp, sizeof(resp)) != 0) { close(fd); return -1; }
    smtp_cmd(fd, "QUIT\r\n", resp, sizeof(resp));
    close(fd);
    fprintf(stderr, "alertd: email sent to %s via %s:%d (%s)\n", CFG_EMAIL, host, port, resp);
    return 0;
}

/* ---------------- speaker tones via app_media AO IPC ---------------- */
static void ipc_put16(unsigned char *p, unsigned v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; }
static void ipc_put32(unsigned char *p, unsigned v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff; }
static unsigned ipc_seq = 1000;

static int ipc_send2(int type, int subtype, unsigned a0, unsigned a1,
                     const unsigned char *payload, int paylen)
{
    unsigned char msg[1024];
    int hdr = (type == 0x1001 && subtype == 0) ? 24 : 16;
    if (hdr + paylen > (int)sizeof(msg)) return -1;
    memset(msg, 0, sizeof(msg));
    ipc_put16(msg + 4, (unsigned)type);
    ipc_put16(msg + 6, (unsigned)subtype);
    ipc_put32(msg + 8, a0);
    ipc_put32(msg + 12, a1);
    if (paylen > 0) memcpy(msg + hdr, payload, paylen);
    int mlen = hdr + paylen;
    unsigned char pkt[16 + 1024];
    memset(pkt, 0, 16);
    ipc_put16(pkt, 0x6868);
    ipc_put32(pkt + 2, ipc_seq++);
    ipc_put32(pkt + 6, (unsigned)mlen);
    ipc_put16(pkt + 10, 1);
    ipc_put16(pkt + 12, 1);
    ipc_put16(pkt + 14, (unsigned)mlen);
    memcpy(pkt + 16, msg, mlen);
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(5002);
    sa.sin_addr.s_addr = htonl(0x7f000001);
    int r = (int)sendto(s, pkt, 16 + mlen, 0, (struct sockaddr *)&sa, sizeof(sa));
    close(s);
    return r < 0 ? -1 : 0;
}

/* one sine burst (PCM16 8kHz mono into app_media's AO pool).
 * WARNING: the AO_START (subtype 0x28) this sends writes the sensor ROI
 * sysfs (/sys/kernel/cv4003iot/roi_module/data) via FUN_00018ccc in
 * app_media; with the args we use (arg0=0, arg1=3) app_media's video
 * feed dies ~instantly and stays dead across app_media restarts until
 * reboot (verified 2026-12-14: feed dead ~17s after boot = alertd boot
 * tone; mortsp also gets no video; speak=0 boots are healthy). mortsp
 * presumably sends different AO_START args. Until those are found,
 * tones are disabled by default (speak=1 re-enables at your peril). */
static void speak_tone(int freq_hz, int dur_ms)
{
    if (!CFG_SPEAK) return;
    if (ipc_send2(0x1001, 1, (unsigned)CFG_VOL, (unsigned)CFG_VOL, NULL, 0) != 0) return;
    ipc_send2(0x1000, 0x28, 0, 3, NULL, 0); /* AO_START */
    usleep(200 * 1000);
    int frames = dur_ms / 20;
    unsigned char fr[320];
    for (int n = 0; n < frames; n++) {
        for (int i = 0; i < 160; i++) {
            double t = (n * 160 + i) / 8000.0;
            double env = 1.0 - (double)(n * 160 + i) / (frames * 160.0) * 0.6;
            int16_t v = (int16_t)(0.35 * 32767 * env * sin(2 * 3.14159265 * freq_hz * t));
            fr[i*2] = (unsigned char)(v & 0xff);
            fr[i*2+1] = (unsigned char)((v >> 8) & 0xff);
        }
        ipc_send2(0x1001, 0, 0, 0, fr, sizeof(fr));
        usleep(20 * 1000);
    }
    usleep(100 * 1000);
}

static void speak_pattern(const char *event)
{
    if (!CFG_SPEAK) return;
    if (strcmp(event, "person") == 0 && !CFG_SPK_PERSON) return;
    if (strcmp(event, "boot") == 0 && !CFG_SPK_BOOT) return;
    if ((strcmp(event, "battery_low") == 0 || strcmp(event, "battery_ok") == 0) && !CFG_SPK_BATT) return;
    if ((strcmp(event, "sd_low") == 0 || strcmp(event, "sd_absent") == 0) && !CFG_SPK_SD) return;
    if (strcmp(event, "battery_low") == 0) {
        for (int i = 0; i < 3; i++) { speak_tone(660, 180); usleep(120 * 1000); }
    } else if (strcmp(event, "person") == 0) {
        speak_tone(880, 220);
    } else if (strcmp(event, "sd_low") == 0 || strcmp(event, "sd_absent") == 0) {
        speak_tone(520, 200); usleep(120 * 1000); speak_tone(520, 200);
    } else if (strcmp(event, "boot") == 0) {
        speak_tone(990, 140);
    }
}

/* ---------------- dispatch ---------------- */
static void dispatch_alert(const char *event, const char *subject, const char *body)
{
    fprintf(stderr, "alertd: ALERT %s: %s (%s)\n", event, subject, body);
    if (CFG_WEBHOOK[0]) send_webhook(event, subject, body);
    if (CFG_EMAIL[0] && CFG_SMTP[0]) send_email(subject, body);
    speak_pattern(event);
}

/* SNTP sync: the SoC has no trusted RTC at boot (MCU EV23 reports its
 * own uptime until set). Query pool.ntp.org via the resolver in
 * /tmp/resolv.conf (written from MCU netinfo) and settimeofday. */
static int sntp_sync(void)
{
    struct hostent *he = gethostbyname("pool.ntp.org");
    if (!he) { fprintf(stderr, "alertd: sntp dns pool.ntp.org failed\n"); return 0; }
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;
    struct timeval tv = { 6, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(123);
    memcpy(&sa.sin_addr, he->h_addr_list[0], he->h_length);
    unsigned char req[48];
    memset(req, 0, sizeof(req));
    req[0] = 0x23; /* LI=0 VN=4 Mode=3 (client) */
    if (sendto(fd, req, sizeof(req), 0, (struct sockaddr *)&sa, sizeof(sa)) < 0) { close(fd); return 0; }
    unsigned char resp[48];
    int r = (int)recv(fd, resp, sizeof(resp), 0);
    close(fd);
    if (r < 40) { fprintf(stderr, "alertd: sntp no reply\n"); return 0; }
    unsigned long tx = ((unsigned long)resp[40] << 24) | ((unsigned long)resp[41] << 16) |
                       ((unsigned long)resp[42] << 8) | resp[43];
    if (tx < 2208988800UL) return 0;
    long epoch = (long)(tx - 2208988800UL);
    if (epoch < 1577836800L || epoch > 4102444799L) return 0;
    struct timeval now;
    gettimeofday(&now, NULL);
    long delta = epoch - (long)now.tv_sec;
    struct timeval setv = { epoch, 0 };
    if (settimeofday(&setv, NULL) == 0) {
        fprintf(stderr, "alertd: sntp synced epoch=%ld (delta %lds)\n", epoch, delta);
        return 1;
    }
    fprintf(stderr, "alertd: sntp settimeofday failed\n");
    return 0;
}

static int iot0_has_ip(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "iot0");
    int ok = ioctl(fd, SIOCGIFADDR, &ifr) == 0;
    close(fd);
    return ok;
}

static int read_bat(int *mv, int *raw_state)
{
    char v[64];
    *mv = 0; *raw_state = -1;
    if (kv_get("/tmp/bat.txt", "vbat_mv", v, sizeof(v)) == 0) *mv = atoi(v);
    if (kv_get("/tmp/bat.txt", "state", v, sizeof(v)) == 0) *raw_state = atoi(v);
    return *mv > 0 ? 0 : -1;
}

static int decode_state(int raw)
{
    /* same bitfield logic as stock app_boot FUN_00039d50 (as in webmon) */
    int b0 = raw & 1, b1 = (raw >> 1) & 1, b2 = (raw >> 2) & 1;
    if (b1 && b0 && !b2) return 1;
    if (!b1 && b0) return 2;
    if (b1 && !b0) return 3;
    return 1;
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    double last_batt = 0, last_sd = 0, last_person = 0, last_ping = 0;
    int batt_low_active = 0, sd_absent_done = 0, boot_done = 0;
    double last_sntp = 0;
    double last_ai_ts_seen = 0;
    int ai_was_fresh = 0;
    double cfg_at = -3600; /* load config on first iteration */

    fprintf(stderr, "alertd: starting\n");
    for (;;) {
        double now = mono_s();
        if (!CFG_LOADED || now - cfg_at > 60) { cfg_at = now; load_config(); }

        /* battery */
        int mv = 0, raw = -1;
        if (read_bat(&mv, &raw) == 0 && CFG_BATT) {
            int st = decode_state(raw);
            int pct = (mv - 2700) * 100 / 1500;
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
            if (st == 1 && mv <= 3050) { /* discharging + ~23% or less */
                if (!batt_low_active || now - last_batt > 6 * 3600) {
                    char body[128];
                    snprintf(body, sizeof(body), "Battery low: %d mV (~%d%%), discharging.", mv, pct);
                    dispatch_alert("battery_low", "Camera battery low", body);
                    last_batt = now;
                    batt_low_active = 1;
                }
            } else if (mv >= 3300 && batt_low_active) {
                char body[128];
                snprintf(body, sizeof(body), "Battery recovered: %d mV (~%d%%).", mv, pct);
                dispatch_alert("battery_ok", "Camera battery OK", body);
                batt_low_active = 0;
            }
        }

        /* SD card */
        if (CFG_SD) {
            struct statvfs sv;
            if (statvfs("/tmp/sdcard", &sv) == 0 && sv.f_blocks > 0) {
                sd_absent_done = 0;
                unsigned long long total = (unsigned long long)sv.f_blocks * sv.f_bsize;
                unsigned long long avail = (unsigned long long)sv.f_bavail * sv.f_bsize;
                if (avail * 20 < total && now - last_sd > 6 * 3600) { /* <5% free */
                    char body[128];
                    snprintf(body, sizeof(body), "SD card nearly full: %llu MB free of %llu MB.",
                             avail >> 20, total >> 20);
                    dispatch_alert("sd_low", "Camera SD card low", body);
                    last_sd = now;
                }
            } else if (!sd_absent_done && uptime_s() > 600) {
                dispatch_alert("sd_absent", "Camera SD card missing",
                               "No SD card mounted; recording/snapshots are not being saved.");
                sd_absent_done = 1;
                last_sd = now;
            }
        }

        /* AI person edge (freshness of /tmp/ai_last.txt) */
        if (CFG_PERSON) {
            char ai[512] = "";
            const char *p;
            double ts = 0;
            int cnt = 0;
            FILE *f = fopen("/tmp/ai_last.txt", "r");
            if (f) {
                if (fgets(ai, sizeof(ai), f)) {
                    if ((p = strstr(ai, "ts="))) ts = atof(p + 3);
                    if ((p = strstr(ai, "count="))) cnt = atoi(p + 6);
                }
                fclose(f);
            }
            int fresh = (ts > 0 && ts == last_ai_ts_seen && cnt > 0) ||
                        (ts > 0 && mono_s() - ts < 3 && cnt > 0);
            if (ts > last_ai_ts_seen) last_ai_ts_seen = ts;
            if (fresh && !ai_was_fresh && now - last_person > CFG_PERSON_CD) {
                dispatch_alert("person", "Person detected by camera",
                               "A person/object was detected in the camera's view.");
                last_person = now;
            }
            ai_was_fresh = fresh;
        }

        /* boot notification once network is up (and config loaded, so
         * webhook/email channels configured on SD are not missed) */
        if (!boot_done && iot0_has_ip() && (CFG_LOADED || uptime_s() > 120)) {
            char body[160];
            int mv2 = 0, raw2 = -1;
            read_bat(&mv2, &raw2);
            snprintf(body, sizeof(body), "Camera booted (uptime %.0fs, battery %d mV).", uptime_s(), mv2);
            dispatch_alert("boot", "Camera online", body);
            boot_done = 1;
        }

        /* clock sync (SNTP at start, then hourly) */
        if (last_sntp == 0 || now - last_sntp > 3600) { if (sntp_sync()) last_sntp = mono_s(); }

        /* heartbeat ping (dead-man's switch on the receiving side) */
        if (CFG_WEBHOOK[0] && CFG_PING > 0 && boot_done && now - last_ping >= CFG_PING) {
            send_webhook("heartbeat", "camera alive", "periodic heartbeat");
            last_ping = now;
        }

        sleep(5);
    }
    return 0;
}
