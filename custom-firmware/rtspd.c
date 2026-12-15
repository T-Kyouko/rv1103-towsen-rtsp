/*
 * rtspd - lightweight RTSP server replacing stock mortsp.
 *
 * Frame source: app_media feed on 127.0.0.1:5002/TCP (and 5001/UDP),
 * chunk-framed (16B header: magic 0x6868 | u32 seq | u32 frame_total |
 * u16 idx | u16 cnt | u16 plen | payload). Assembled frames carry a 25B
 * header (u16 type 0x1000=video/0x1001=audio, u16 chan 0=main/1=sub,
 * u32 seq, u32 ts_ms, u32 ts_us, u8 keyframe, u24 len) + Annex-B ES.
 *
 * Serves rtsp://<ip>:554/chn0 (main + audio) and /chn1 (sub + audio),
 * RTP/AVP UDP or interleaved TCP, H.264 (PT96, FU-A) + PCMA (PT8).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <pthread.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <ctype.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/statvfs.h>
#include <dirent.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define RTSP_PORT 554            /* standard RTSP port (camera runs as root) */
#define FEED_TCP_PORT 5002
#define FEED_UDP_PORT 5001
#ifndef RTP_MTU
#define RTP_MTU 1400
#endif
#define RING_MAX 180          /* frames kept per channel */
#define RING_HARD 400         /* drop/reanchor clients beyond this */
#define MAX_FRAME (1 << 21)   /* 2 MiB assembly cap */

#include <stdarg.h>
static void vlogf(const char *tag, const char *fmt, va_list ap)
{
    fprintf(stderr, "[%s] ", tag);
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    fflush(stderr);
}
static void logf_(const char *tag, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    vlogf(tag, fmt, ap);
    va_end(ap);
}
#define LOGF(tag, ...) logf_(tag, __VA_ARGS__)

/* ---------------- frame channels ---------------- */
typedef struct Frame {
    uint64_t idx;
    uint32_t ts_ms;
    int key;
    uint8_t *data;
    int len;
    int refcnt;
    int doomed;               /* removed from ring, free at refcnt 0 */
    struct Frame *next;
} Frame;

typedef struct {
    const char *name;
    pthread_mutex_t mu;
    pthread_cond_t cond;
    Frame *head, *tail;
    uint64_t next_idx;
    int codec;                /* 0=H264, 1=HEVC */
    uint8_t vps[256]; int vps_len;
    uint8_t sps[512]; int sps_len;
    uint8_t pps[256]; int pps_len;
    int width, height;
    unsigned long pushed;
} Channel;

static Channel chans[3];      /* 0=main video, 1=sub video, 2=audio */

static void channel_push(Channel *c, const uint8_t *data, int len,
                         uint32_t ts_ms, int key)
{
    Frame *f = (Frame *)calloc(1, sizeof(Frame));
    if (!f) return;
    f->data = (uint8_t *)malloc(len > 0 ? len : 1);
    if (!f->data) { free(f); return; }
    memcpy(f->data, data, len);
    f->len = len; f->ts_ms = ts_ms; f->key = key;
    pthread_mutex_lock(&c->mu);
    f->idx = c->next_idx++;
    f->refcnt = 0; f->doomed = 0; f->next = NULL;
    if (c->tail) c->tail->next = f; else c->head = f;
    c->tail = f;
    c->pushed++;
    /* trim ring front while over limit and unreferenced */
    while (c->head && c->head != c->tail) {
        int cnt = 0; Frame *t;
        for (t = c->head; t; t = t->next) cnt++;
        if (cnt <= RING_MAX) break;
        if (c->head->refcnt > 0) break;
        Frame *old = c->head;
        if (old == c->tail) break;
        c->head = old->next;
        free(old->data); free(old);
    }
    pthread_cond_broadcast(&c->cond);
    pthread_mutex_unlock(&c->mu);
}

/* find frame by idx; caller must frame_unref. returns NULL if gone. */
static Frame *channel_get(Channel *c, uint64_t idx)
{
    Frame *f;
    pthread_mutex_lock(&c->mu);
    for (f = c->head; f; f = f->next) {
        if (f->idx == idx) { f->refcnt++; break; }
        if (f->idx > idx) break;
    }
    pthread_mutex_unlock(&c->mu);
    return f;
}
static void frame_unref(Channel *c, Frame *f)
{
    pthread_mutex_lock(&c->mu);
    f->refcnt--;
    int freeit = (f->doomed && f->refcnt == 0);
    pthread_mutex_unlock(&c->mu);
    if (freeit) { free(f->data); free(f); }
}
static uint64_t channel_next_idx(Channel *c)
{
    pthread_mutex_lock(&c->mu);
    uint64_t v = c->next_idx;
    pthread_mutex_unlock(&c->mu);
    return v;
}

/* ---------------- Annex-B helpers ---------------- */
typedef struct { const uint8_t *p; int len; int type; } NalRef;

/* iterate NALs; cb returns nonzero to stop */
static void nal_scan(const uint8_t *buf, int len,
                     int (*cb)(void *, const uint8_t *, int, int), void *arg)
{
    int i = 0, start = -1, sc_len = 0;
    while (i + 3 <= len) {
        int is3 = (buf[i] == 0 && buf[i+1] == 0 && buf[i+2] == 1);
        int is4 = (i + 4 <= len && buf[i] == 0 && buf[i+1] == 0 &&
                   buf[i+2] == 0 && buf[i+3] == 1);
        if (is3 || is4) {
            int hdr = i + (is4 ? 4 : 3);
            if (start >= 0) {
                int nlen = i - start;
                while (nlen > 0 && buf[start + nlen - 1] == 0) nlen--;
                if (nlen > 0 && cb(arg, buf + start, nlen, buf[start] & 31)) return;
            }
            start = hdr; sc_len = is4 ? 4 : 3; (void)sc_len;
            i = hdr;
        } else i++;
    }
    if (start >= 0 && start < len) {
        int nlen = len - start;
        while (nlen > 0 && buf[start + nlen - 1] == 0) nlen--;
        if (nlen > 0) cb(arg, buf + start, nlen, buf[start] & 31);
    }
}

struct SpsCtx { Channel *c; int got_sps, got_pps; };
/* nal_scan passes type=(byte&31); for HEVC we re-derive from byte0 here */
static int sps_cb(void *arg, const uint8_t *nal, int len, int type)
{
    struct SpsCtx *x = (struct SpsCtx *)arg;
    (void)type;
    uint8_t b0 = nal[0];
    int ht = (b0 >> 1) & 0x3f;              /* HEVC nal type */
    if (len > 2 && ht >= 32 && ht <= 34) {  /* HEVC VPS/SPS/PPS */
        pthread_mutex_lock(&x->c->mu);
        x->c->codec = 1;
        if (ht == 32 && len <= (int)sizeof(x->c->vps)) {
            memcpy(x->c->vps, nal, len); x->c->vps_len = len;
        } else if (ht == 33 && len <= (int)sizeof(x->c->sps)) {
            memcpy(x->c->sps, nal, len); x->c->sps_len = len; x->got_sps = 1;
        } else if (ht == 34 && len <= (int)sizeof(x->c->pps)) {
            memcpy(x->c->pps, nal, len); x->c->pps_len = len; x->got_pps = 1;
        }
        pthread_mutex_unlock(&x->c->mu);
        return 0;
    }
    type = b0 & 31;                        /* H.264 */
    if (type == 7 && len > 1) {
        pthread_mutex_lock(&x->c->mu);
        x->c->codec = 0;
        if (len <= (int)sizeof(x->c->sps)) {
            memcpy(x->c->sps, nal, len);
            x->c->sps_len = len;
        }
        pthread_mutex_unlock(&x->c->mu);
        x->got_sps = 1;
    } else if (type == 8 && len > 1) {
        pthread_mutex_lock(&x->c->mu);
        if (len <= (int)sizeof(x->c->pps)) {
            memcpy(x->c->pps, nal, len);
            x->c->pps_len = len;
        }
        pthread_mutex_unlock(&x->c->mu);
        x->got_pps = 1;
    }
    return 0;
}

/* minimal SPS dimension parser */
typedef struct { const uint8_t *p; int len; int bit; } BR;
static uint32_t br_bits(BR *b, int n)
{
    uint32_t v = 0;
    while (n-- > 0) {
        int byte = b->bit >> 3, off = 7 - (b->bit & 7);
        if (byte >= b->len) return v;
        v = (v << 1) | ((b->p[byte] >> off) & 1);
        b->bit++;
    }
    return v;
}
static uint32_t br_ue(BR *b)
{
    int z = 0;
    while (z < 32 && br_bits(b, 1) == 0) z++;
    return (z < 32) ? ((1u << z) - 1 + br_bits(b, z)) : 0;
}
static void sps_parse_dims(Channel *c, const uint8_t *sps, int len)
{
    /* strip emulation prevention */
    uint8_t rbsp[512]; int rl = 0;
    for (int i = 1; i < len && rl < (int)sizeof(rbsp); i++) {
        if (i + 2 < len && sps[i] == 0 && sps[i+1] == 0 && sps[i+2] == 3) {
            rbsp[rl++] = 0; rbsp[rl++] = 0; i += 2;
        } else rbsp[rl++] = sps[i];
    }
    BR b; b.p = rbsp; b.len = rl; b.bit = 0;
    br_bits(&b, 8); br_bits(&b, 8); br_bits(&b, 8);      /* profile, constraint, level */
    br_ue(&b);                                          /* sps_id */
    uint32_t chroma = br_ue(&b);
    if (chroma == 3) br_bits(&b, 1);
    br_ue(&b); br_ue(&b);                               /* bit depths */
    br_bits(&b, 1);                                     /* qpprime */
    if (br_bits(&b, 1)) return;                         /* scaling matrices: bail */
    br_ue(&b);                                          /* log2_max_frame_num */
    uint32_t poc = br_ue(&b);
    if (poc == 0) br_ue(&b);
    else if (poc == 1) { br_bits(&b, 1); br_bits(&b, 1); br_bits(&b, 1);
                         uint32_t n = br_ue(&b);
                         for (uint32_t i = 0; i < n && i < 256; i++) {
                             /* se(v) */
                             uint32_t code = br_ue(&b); (void)code; br_ue(&b);
                         } }
    br_ue(&b);                                          /* max_num_ref_frames */
    br_bits(&b, 1);                                     /* gaps */
    uint32_t w_mbs = br_ue(&b);
    uint32_t h_map = br_ue(&b);
    uint32_t frame_mbs_only = br_bits(&b, 1);
    if (!frame_mbs_only) br_bits(&b, 1);                /* mb_adaptive */
    br_bits(&b, 1);                                     /* direct_8x8 */
    int crop_l = 0, crop_r = 0, crop_t = 0, crop_b = 0;
    if (br_bits(&b, 1)) {
        crop_l = (int)br_ue(&b); crop_r = (int)br_ue(&b);
        crop_t = (int)br_ue(&b); crop_b = (int)br_ue(&b);
    }
    int sub_w = (chroma == 1 || chroma == 2) ? 2 : 1;
    int sub_h = (chroma == 1) ? 2 : (chroma == 2 ? 1 : (frame_mbs_only ? 2 : 1));
    if (chroma == 0) { sub_w = 1; sub_h = 2 - (int)frame_mbs_only; }
    int w = (int)(w_mbs + 1) * 16 - (crop_l + crop_r) * sub_w;
    int h = (int)(2 - frame_mbs_only) * (int)(h_map + 1) * 16 -
            (crop_t + crop_b) * sub_h * (int)(2 - frame_mbs_only);
    if (w > 0 && h > 0) {
        pthread_mutex_lock(&c->mu);
        int changed = (c->width != w || c->height != h);
        c->width = w; c->height = h;
        pthread_mutex_unlock(&c->mu);
        if (changed) LOGF(c->name, "SPS dims %dx%d chroma=%u", w, h, chroma);
    }
}

/* ---------------- app_media feed ---------------- */
/* ---- app_media IPC send (UDP 5002) + AI detection capture ----
 * While the AI flag is on, app_media sends a 182-byte message per
 * detection frame on this feed: word0=0, type=0x1000/sub22, count@+8,
 * then <=10 records x 17B at +12 (type u8, x1,y1,x2,y2 u32 in 640x360).
 * Type 0 = person (observed). Edge 0->>0 triggers a JPEG snapshot. */
static void ipc_put16(unsigned char *p, unsigned v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; }
static void ipc_put32(unsigned char *p, unsigned v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff; }
static int ipc_send(int subtype, unsigned a0, unsigned a1, const char *str)
{
    unsigned char msg[512];
    int mlen = 16;
    memset(msg, 0, sizeof(msg));
    ipc_put16(msg + 4, 0x1000);
    ipc_put16(msg + 6, (unsigned)subtype);
    ipc_put32(msg + 8, a0);
    ipc_put32(msg + 12, a1);
    if (str) {
        int sl = (int)strlen(str) + 1;
        if (16 + sl > (int)sizeof(msg)) return -1;
        memcpy(msg + 16, str, sl);
        mlen = 16 + sl;
    }
    unsigned char pkt[16 + 512];
    memset(pkt, 0, 16);
    ipc_put16(pkt, 0x6868);
    ipc_put32(pkt + 2, 1);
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
static double ai_mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}
static void prune_ai_snaps(void)
{
    /* Lifecycle: cap retained AI snapshots on SD at 200 files. */
    for (;;) {
        DIR *d = opendir("/tmp/sdcard");
        if (!d) break;
        int cnt = 0;
        unsigned long long oldest = 0;
        char oldest_name[64] = "";
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            unsigned long long ts;
            if (sscanf(e->d_name, "ai_%llu.jpg", &ts) == 1) {
                cnt++;
                if (!oldest || ts < oldest) { oldest = ts; snprintf(oldest_name, sizeof(oldest_name), "%s", e->d_name); }
            }
        }
        closedir(d);
        if (cnt <= 200 || !oldest_name[0]) break;
        char op[128];
        snprintf(op, sizeof(op), "/tmp/sdcard/%s", oldest_name);
        LOGF("ai", "prune snapshot %s (%d files)", op, cnt);
        if (unlink(op) != 0) break;
    }
}

static void handle_ai(const uint8_t *f)
{
    int count = f[8];
    if (count > 10) count = 10;
    static int prev_count = 0;
    static double last_snap = 0, last_ai = 0, last_prune = 0;
    double now = ai_mono_s();
    /* app_media sends nothing when the scene empties: >3s of silence
     * means occupied->empty, which re-arms the snapshot edge. */
    if (last_ai && now - last_ai > 3) prev_count = 0;
    last_ai = now;
    if (now - last_prune > 60) { last_prune = now; prune_ai_snaps(); }
    FILE *fp = fopen("/tmp/ai_last.txt", "w");
    if (fp) {
        fprintf(fp, "ts=%.3f count=%d", now, count);
        for (int i = 0; i < count; i++) {
            const uint8_t *r = f + 12 + i * 17;
            uint32_t x1, y1, x2, y2;
            memcpy(&x1, r + 1, 4); memcpy(&y1, r + 5, 4);
            memcpy(&x2, r + 9, 4); memcpy(&y2, r + 13, 4);
            fprintf(fp, " rec=%d,%u,%u,%u,%u", r[0], x1, y1, x2, y2);
        }
        fclose(fp);
    }
    if (count != prev_count) LOGF("ai", "objects count=%d", count);
    if (count > 0 && prev_count == 0 && now - last_snap > 30) {
        last_snap = now;
        char path[96];
        struct statvfs sv;
        if (statvfs("/tmp/sdcard", &sv) == 0)
            snprintf(path, sizeof(path), "/tmp/sdcard/ai_%llu.jpg", (unsigned long long)now);
        else
            snprintf(path, sizeof(path), "/tmp/ai_snap.jpg");
        if (ipc_send(6, 0, 0, path) == 0) {
            LOGF("ai", "snapshot -> %s", path);
            if (strncmp(path, "/tmp/sdcard/", 12) == 0) prune_ai_snaps();
        }
    }
    prev_count = count;
}

static void dispatch_frame(const uint8_t *f, int len)
{
    if (len == 182 && (f[4] | (f[5] << 8)) == 0x1000 && (f[6] | (f[7] << 8)) == 22 &&
        f[0] == 0 && f[1] == 0 && f[2] == 0 && f[3] == 0) {
        handle_ai(f);
        return;
    }
    if (len == 222 && (f[6] | (f[7] << 8)) == 46) return; /* AI_START flush, unused */
    if (len < 25) return;
    uint16_t type = f[4] | (f[5] << 8);
    uint16_t chan = f[6] | (f[7] << 8);
    uint32_t ts_ms = (uint32_t)f[12] | ((uint32_t)f[13] << 8) |
                     ((uint32_t)f[14] << 16) | ((uint32_t)f[15] << 24);
    int key = f[20] != 0;
    const uint8_t *pay = f + 25;
    int paylen = len - 25;
    if (type == 0x1000 && chan == 0) {
        if (key) LOGF("main", "keyframe ts=%u len=%d", ts_ms, paylen);
        struct SpsCtx x = { &chans[0], 0, 0 };
        if (key) nal_scan(pay, paylen, sps_cb, &x);
        if (x.got_sps) {
            pthread_mutex_lock(&chans[0].mu);
            int sl = chans[0].sps_len; int codec = chans[0].codec;
            uint8_t tmp[512];
            memcpy(tmp, chans[0].sps, sl < 512 ? sl : 512);
            pthread_mutex_unlock(&chans[0].mu);
            if (codec == 0) sps_parse_dims(&chans[0], tmp, sl);
        }
        channel_push(&chans[0], pay, paylen, ts_ms, key);
    } else if (type == 0x1000 && chan == 1) {
        if (key) LOGF("sub", "keyframe ts=%u len=%d", ts_ms, paylen);
        struct SpsCtx x = { &chans[1], 0, 0 };
        if (key) nal_scan(pay, paylen, sps_cb, &x);
        if (x.got_sps) {
            pthread_mutex_lock(&chans[1].mu);
            int sl = chans[1].sps_len; int codec = chans[1].codec;
            uint8_t tmp[512];
            memcpy(tmp, chans[1].sps, sl < 512 ? sl : 512);
            pthread_mutex_unlock(&chans[1].mu);
            if (codec == 0) sps_parse_dims(&chans[1], tmp, sl);
        }
        channel_push(&chans[1], pay, paylen, ts_ms, key);
    } else if (type == 0x1001 && chan == 0) {
        channel_push(&chans[2], pay, paylen, ts_ms, 0);
    } else if (type == 0x1000 && chan == 2) {
        /* snapshot/jpeg - ignore */
    } else {
        LOGF("feed", "unknown frame type=%04x chan=%d len=%d", type, chan, len);
    }
}

/* chunk assembler shared by TCP stream and UDP datagrams */
typedef struct {
    uint8_t *frame;
    int have;
    uint32_t total;
} Assembler;

static void asm_chunk(Assembler *a, const uint8_t *chunk_hdr_pay, int plen,
                      uint32_t total, uint16_t idx, uint16_t cnt)
{
    (void)cnt;
    if (idx == 1) a->have = 0;
    if (!a->frame) a->frame = (uint8_t *)malloc(MAX_FRAME);
    if (!a->frame) return;
    if (a->have + plen > MAX_FRAME) { a->have = 0; return; }
    memcpy(a->frame + a->have, chunk_hdr_pay, plen);
    a->have += plen;
    a->total = total;
    if ((uint32_t)a->have >= a->total && a->total > 0) {
        dispatch_frame(a->frame, a->total);
        a->have = 0;
    }
}

static void *feed_tcp(void *arg)
{
    (void)arg;
    Assembler a; memset(&a, 0, sizeof(a));
    a.frame = (uint8_t *)malloc(MAX_FRAME);
    uint8_t *stream = (uint8_t *)malloc(1 << 19);
    int slen = 0;
    for (;;) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { sleep(1); continue; }
        struct sockaddr_in sin; memset(&sin, 0, sizeof(sin));
        sin.sin_family = AF_INET;
        sin.sin_port = htons(FEED_TCP_PORT);
        inet_pton(AF_INET, "127.0.0.1", &sin.sin_addr);
        if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
            LOGF("feed", "connect 5002 failed: %s", strerror(errno));
            close(fd); sleep(1); continue;
        }
        LOGF("feed", "connected app_media tcp:5002");
        ipc_send(0x14, 0, 0, NULL); /* AI_START: enable per-frame detection msgs */
        LOGF("feed", "AI_START sent");
        int rcvbuf = 1 << 18;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
        slen = 0; a.have = 0;
        for (;;) {
            int r = recv(fd, stream + slen, (1 << 19) - slen, 0);
            if (r <= 0) break;
            slen += r;
            int off = 0;
            while (slen - off >= 16) {
                uint8_t *h = stream + off;
                uint16_t magic = h[0] | (h[1] << 8);
                if (magic != 0x6868) { off++; continue; }   /* resync */
                uint32_t total = (uint32_t)h[6] | ((uint32_t)h[7] << 8) |
                                 ((uint32_t)h[8] << 16) | ((uint32_t)h[9] << 24);
                uint16_t idx = h[10] | (h[11] << 8);
                uint16_t cnt = h[12] | (h[13] << 8);
                uint16_t plen = h[14] | (h[15] << 8);
                if (slen - off < 16 + (int)plen) break;
                asm_chunk(&a, h + 16, plen, total, idx, cnt);
                off += 16 + plen;
            }
            if (off > 0) {
                memmove(stream, stream + off, slen - off);
                slen -= off;
            }
            if (slen > (1 << 19) - 65536) slen = 0;         /* overflow resync */
        }
        LOGF("feed", "tcp 5002 closed, reconnecting");
        close(fd);
        sleep(1);
    }
    return NULL;
}

static void *feed_udp(void *arg)
{
    (void)arg;
    Assembler a; memset(&a, 0, sizeof(a));
    a.frame = (uint8_t *)malloc(MAX_FRAME);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { LOGF("feed", "udp socket failed"); return NULL; }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    int rcvbuf = 1 << 20;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    struct sockaddr_in sin; memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_ANY);
    sin.sin_port = htons(FEED_UDP_PORT);
    if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
        LOGF("feed", "bind udp 5001 failed: %s", strerror(errno));
        return NULL;
    }
    LOGF("feed", "listening udp:5001");
    uint8_t *buf = (uint8_t *)malloc(1 << 17);
    for (;;) {
        ssize_t r = recvfrom(fd, buf, 1 << 17, 0, NULL, NULL);
        if (r < 16) continue;
        uint16_t magic = buf[0] | (buf[1] << 8);
        if (magic != 0x6868) continue;
        uint32_t total = (uint32_t)buf[6] | ((uint32_t)buf[7] << 8) |
                         ((uint32_t)buf[8] << 16) | ((uint32_t)buf[9] << 24);
        uint16_t idx = buf[10] | (buf[11] << 8);
        uint16_t cnt = buf[12] | (buf[13] << 8);
        uint16_t plen = buf[14] | (buf[15] << 8);
        if ((int)r < 16 + (int)plen) continue;
        asm_chunk(&a, buf + 16, plen, total, idx, cnt);
    }
    return NULL;
}

/* ---------------- base64 ---------------- */
static const char b64tab[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static void b64_encode(char *out, const uint8_t *in, int len)
{
    int i, o = 0;
    for (i = 0; i + 3 <= len; i += 3) {
        uint32_t v = (in[i] << 16) | (in[i+1] << 8) | in[i+2];
        out[o++] = b64tab[(v >> 18) & 63];
        out[o++] = b64tab[(v >> 12) & 63];
        out[o++] = b64tab[(v >> 6) & 63];
        out[o++] = b64tab[v & 63];
    }
    if (len - i == 1) {
        uint32_t v = in[i] << 16;
        out[o++] = b64tab[(v >> 18) & 63];
        out[o++] = b64tab[(v >> 12) & 63];
        out[o++] = '=';
        out[o++] = '=';
    } else if (len - i == 2) {
        uint32_t v = (in[i] << 16) | (in[i+1] << 8);
        out[o++] = b64tab[(v >> 18) & 63];
        out[o++] = b64tab[(v >> 12) & 63];
        out[o++] = b64tab[(v >> 6) & 63];
        out[o++] = '=';
    }
    out[o] = 0;
}

/* ---------------- RTP senders ---------------- */
typedef struct Session Session;
struct Session {
    int id;
    int conn_fd;
    pthread_mutex_t wmu;      /* interleaved writes */
    int chan;                 /* 0 main, 1 sub */
    /* video transport */
    int v_use_tcp;            /* interleaved */
    int v_udp_fd;             /* -1 if tcp */
    struct sockaddr_in v_cli; /* client rtp addr */
    uint16_t v_rtp_cli_port;
    uint32_t v_ssrc, v_seq;
    int v_setup;
    /* audio transport */
    int a_use_tcp;
    int a_udp_fd;
    struct sockaddr_in a_cli;
    uint16_t a_rtp_cli_port;
    uint32_t a_ssrc, a_seq;
    int a_setup;
    volatile int stop;
    unsigned long send_ok, send_err;
    int send_last_err;
    pthread_t vth, ath;
    int vth_started, ath_started;
};

static int      g_sess_id = 1000;
static uint16_t g_udp_pool = 20000;
static pthread_mutex_t g_pool_mu = PTHREAD_MUTEX_INITIALIZER;

static uint16_t alloc_udp_pair(void)
{
    pthread_mutex_lock(&g_pool_mu);
    uint16_t base = g_udp_pool;
    g_udp_pool += 2;
    if (g_udp_pool > 30000) g_udp_pool = 20000;
    pthread_mutex_unlock(&g_pool_mu);
    return base;
}

static void send_checked(Session *s, int fd, const uint8_t *pkt, int len,
                         const struct sockaddr_in *dst)
{
    ssize_t r = sendto(fd, pkt, len, 0, (const struct sockaddr *)dst, sizeof(*dst));
    if (r < 0) {
        s->send_err++;
        s->send_last_err = errno;
        if (s->send_err <= 3)
            LOGF("rtsp", "s%d sendto err %s", s->id, strerror(errno));
    } else s->send_ok++;
}

static void send_rtp(Session *s, int is_audio, const uint8_t *pkt, int len)
{
    if (!is_audio) {
        if (s->v_use_tcp) {
            uint8_t hdr[4] = { '$', 0, (uint8_t)(len >> 8), (uint8_t)len };
            pthread_mutex_lock(&s->wmu);
            if (send(s->conn_fd, hdr, 4, 0) == 4)
                send(s->conn_fd, pkt, len, 0);
            pthread_mutex_unlock(&s->wmu);
        } else if (s->v_udp_fd >= 0) {
            send_checked(s, s->v_udp_fd, pkt, len, &s->v_cli);
        }
    } else {
        if (s->a_use_tcp) {
            uint8_t hdr[4] = { '$', 2, (uint8_t)(len >> 8), (uint8_t)len };
            pthread_mutex_lock(&s->wmu);
            if (send(s->conn_fd, hdr, 4, 0) == 4)
                send(s->conn_fd, pkt, len, 0);
            pthread_mutex_unlock(&s->wmu);
        } else if (s->a_udp_fd >= 0) {
            send_checked(s, s->a_udp_fd, pkt, len, &s->a_cli);
        }
    }
}

static void rtp_send_nal(Session *s, const uint8_t *nal, int len,
                         uint32_t ts, int marker, int codec)
{
    uint8_t pkt[RTP_MTU + 12];
    if (len <= RTP_MTU - 12) {
        pkt[0] = 0x80;
        pkt[1] = (uint8_t)((marker ? 0x80 : 0) | 96);
        pkt[2] = (uint8_t)(s->v_seq >> 8); pkt[3] = (uint8_t)s->v_seq;
        pkt[4] = (uint8_t)(ts >> 24); pkt[5] = (uint8_t)(ts >> 16);
        pkt[6] = (uint8_t)(ts >> 8);  pkt[7] = (uint8_t)ts;
        pkt[8] = (uint8_t)(s->v_ssrc >> 24); pkt[9] = (uint8_t)(s->v_ssrc >> 16);
        pkt[10] = (uint8_t)(s->v_ssrc >> 8); pkt[11] = (uint8_t)s->v_ssrc;
        memcpy(pkt + 12, nal, len);
        s->v_seq++;
        send_rtp(s, 0, pkt, 12 + len);
    } else if (codec == 1) {
        /* HEVC FU (RFC7798): indicator type=49 (2B), FU header (1B) */
        int orig_type = (nal[0] >> 1) & 0x3f;
        int layer_id = ((nal[0] & 0x01) << 5) | ((nal[1] >> 3) & 0x1f);
        int tid = nal[1] & 0x07;
        int off = 2, first = 1, remaining = len - 2;
        while (remaining > 0) {
            int chunk = remaining > (RTP_MTU - 15) ? (RTP_MTU - 15) : remaining;
            int last = (off + chunk >= len);
            pkt[0] = 0x80;
            pkt[1] = (uint8_t)(((marker && last) ? 0x80 : 0) | 96);
            pkt[2] = (uint8_t)(s->v_seq >> 8); pkt[3] = (uint8_t)s->v_seq;
            pkt[4] = (uint8_t)(ts >> 24); pkt[5] = (uint8_t)(ts >> 16);
            pkt[6] = (uint8_t)(ts >> 8);  pkt[7] = (uint8_t)ts;
            pkt[8] = (uint8_t)(s->v_ssrc >> 24); pkt[9] = (uint8_t)(s->v_ssrc >> 16);
            pkt[10] = (uint8_t)(s->v_ssrc >> 8); pkt[11] = (uint8_t)s->v_ssrc;
            pkt[12] = (uint8_t)((49 << 1) | ((layer_id >> 5) & 1));
            pkt[13] = (uint8_t)(((layer_id & 31) << 3) | tid);
            pkt[14] = (uint8_t)((first ? 0x80 : 0) | (last ? 0x40 : 0) | orig_type);
            memcpy(pkt + 15, nal + off, chunk);
            s->v_seq++;
            send_rtp(s, 0, pkt, 15 + chunk);
            if (!first) usleep(3000);  /* spread FU bursts over WiFi */
            first = 0;
            off += chunk;
            remaining -= chunk;
        }
    } else {
        /* H.264 FU-A */
        int off = 1;
        int first = 1;
        int remaining = len - 1;
        int nal_type = nal[0] & 31;
        int nal_ref = nal[0] & 0x60;
        while (remaining > 0) {
            int chunk = remaining > (RTP_MTU - 14) ? (RTP_MTU - 14) : remaining;
            int last = (off + chunk >= len);
            pkt[0] = 0x80;
            pkt[1] = (uint8_t)(((marker && last) ? 0x80 : 0) | 96);
            pkt[2] = (uint8_t)(s->v_seq >> 8); pkt[3] = (uint8_t)s->v_seq;
            pkt[4] = (uint8_t)(ts >> 24); pkt[5] = (uint8_t)(ts >> 16);
            pkt[6] = (uint8_t)(ts >> 8);  pkt[7] = (uint8_t)ts;
            pkt[8] = (uint8_t)(s->v_ssrc >> 24); pkt[9] = (uint8_t)(s->v_ssrc >> 16);
            pkt[10] = (uint8_t)(s->v_ssrc >> 8); pkt[11] = (uint8_t)s->v_ssrc;
            pkt[12] = (uint8_t)(nal_ref | 28);
            pkt[13] = (uint8_t)((first ? 0x80 : 0) | (last ? 0x40 : 0) | nal_type);
            memcpy(pkt + 14, nal + off, chunk);
            s->v_seq++;
            send_rtp(s, 0, pkt, 14 + chunk);
            if (!first) usleep(3000);  /* spread FU bursts over WiFi */
            first = 0;
            off += chunk;
            remaining -= chunk;
        }
    }
}

struct NalCtx { Session *s; uint32_t ts; int *count; int total_nals; int sent; int codec; };
static int frame_nal_cb(void *arg, const uint8_t *nal, int len, int type)
{
    (void)type;
    struct NalCtx *x = (struct NalCtx *)arg;
    x->sent++;
    int marker = (x->sent == x->total_nals) ? 1 : 0;
    rtp_send_nal(x->s, nal, len, x->ts, marker, x->codec);
    return 0;
}
static int count_nal_cb(void *arg, const uint8_t *nal, int len, int type)
{
    int *c = (int *)arg; (void)nal; (void)len; (void)type;
    (*c)++;
    return 0;
}

static void *video_sender(void *arg)
{
    Session *s = (Session *)arg;
    Channel *c = &chans[s->chan];
    uint64_t want = channel_next_idx(c);
    int started = 0;
    unsigned long sent_frames = 0;
    /* start at latest keyframe already in ring (GOP may be long) */
    pthread_mutex_lock(&c->mu);
    {
        Frame *t, *best = NULL;
        for (t = c->head; t; t = t->next) if (t->key) best = t;
        if (best) want = best->idx;
    }
    pthread_mutex_unlock(&c->mu);
    LOGF("rtsp", "session %d video sender start chan=%d at idx=%llu",
         s->id, s->chan, (unsigned long long)want);
    int pace_init = 0;
    int64_t pace_ms = 0;
    uint32_t prev_ts = 0;
    while (!s->stop) {
        Frame *f = channel_get(c, want);
        if (!f) {
            /* not arrived yet, or gone (lagging): jump to next keyframe */
            pthread_mutex_lock(&c->mu);
            Frame *t;
            int found = 0;
            for (t = c->head; t; t = t->next) {
                if (t->idx >= want && t->key) {
                    want = t->idx; found = 1; break;
                }
            }
            if (!found && c->tail && c->next_idx > want && c->head &&
                c->head->idx > want) {
                /* we lagged past ring; wait for next keyframe */
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_nsec += 50000000;
                if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
                pthread_cond_timedwait(&c->cond, &c->mu, &ts);
            }
            pthread_mutex_unlock(&c->mu);
            if (found) continue;
            /* also handle: frame exists but is before want? loop */
            struct timespec ts2;
            clock_gettime(CLOCK_REALTIME, &ts2);
            ts2.tv_nsec += 50000000;
            if (ts2.tv_nsec >= 1000000000L) { ts2.tv_sec++; ts2.tv_nsec -= 1000000000L; }
            pthread_mutex_lock(&c->mu);
            pthread_cond_timedwait(&c->cond, &c->mu, &ts2);
            pthread_mutex_unlock(&c->mu);
            continue;
        }
        if (!started && !f->key) {
            frame_unref(c, f);
            want++;
            continue;
        }
        started = 1;
        /* pace by RTP timestamps: schedule send at start + (ts - first_ts),
           allowing up to 1s of burst debt so joins catch up quickly */
        {
            /* pace_init/pace_ms/prev_ts are per-sender locals (declared
               before the loop) */
            struct timespec now_ts;
            clock_gettime(CLOCK_MONOTONIC, &now_ts);
            int64_t now_ms = (int64_t)now_ts.tv_sec * 1000 + now_ts.tv_nsec / 1000000;
            if (!pace_init) {
                pace_ms = now_ms; prev_ts = f->ts_ms; pace_init = 1;
            } else {
                int64_t interval = (int64_t)(f->ts_ms - prev_ts);
                prev_ts = f->ts_ms;
                if (interval < 0) interval = 0;
                if (interval > 500) interval = 500;
                pace_ms += interval;
                if (pace_ms < now_ms - 1000) pace_ms = now_ms - 1000;
                int64_t diff = pace_ms - now_ms;
                if (diff > 0) {
                    if (diff > 250) { pace_ms = now_ms; diff = 0; }
                    else {
                        struct timespec slp;
                        slp.tv_sec = diff / 1000; slp.tv_nsec = (diff % 1000) * 1000000L;
                        nanosleep(&slp, NULL);
                    }
                }
            }
            if (s->stop) { frame_unref(c, f); want++; continue; }
        }
        uint32_t rts = (uint32_t)((uint64_t)f->ts_ms * 90u);
        /* count NALs first for marker placement */
        int total = 0;
        nal_scan(f->data, f->len, count_nal_cb, &total);
        /* if keyframe but payload lacks SPS first, prepend cached SPS/PPS */
        int first_type = -1;
        {
            int i = 0, len = f->len;
            const uint8_t *buf = f->data;
            while (i + 4 <= len) {
                if (buf[i] == 0 && buf[i+1] == 0 && buf[i+2] == 0 && buf[i+3] == 1) { first_type = buf[i+4] & 31; break; }
                if (buf[i] == 0 && buf[i+1] == 0 && buf[i+2] == 1) { first_type = buf[i+3] & 31; break; }
                i++;
            }
        }
        pthread_mutex_lock(&c->mu);
        int codec = c->codec;
        if (f->key && first_type == 5) {
            if (c->sps_len > 0) rtp_send_nal(s, c->sps, c->sps_len, rts, 0, codec);
            if (c->pps_len > 0) rtp_send_nal(s, c->pps, c->pps_len, rts, 0, codec);
        }
        pthread_mutex_unlock(&c->mu);
        struct NalCtx x; x.s = s; x.ts = rts; x.count = &total; x.total_nals = total; x.sent = 0; x.codec = codec;
        nal_scan(f->data, f->len, frame_nal_cb, &x);
        sent_frames++;
        if (sent_frames == 1 || sent_frames % 60 == 0)
            LOGF("rtsp", "s%d sent %lu frames (last len=%d)", s->id, sent_frames, f->len);
        frame_unref(c, f);
        want++;
    }
    LOGF("rtsp", "session %d video sender stop after %lu frames (send ok=%lu err=%lu last=%d)",
         s->id, sent_frames, s->send_ok, s->send_err, s->send_last_err);
    return NULL;
}

static void *audio_sender(void *arg)
{
    Session *s = (Session *)arg;
    Channel *c = &chans[2];
    uint64_t want = channel_next_idx(c);
    uint8_t pkt[RTP_MTU + 12];
    LOGF("rtsp", "session %d audio sender start", s->id);
    while (!s->stop) {
        Frame *f = channel_get(c, want);
        if (!f) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 50000000;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_mutex_lock(&c->mu);
            if (c->head && c->head->idx > want) want = c->head->idx;
            pthread_cond_timedwait(&c->cond, &c->mu, &ts);
            pthread_mutex_unlock(&c->mu);
            continue;
        }
        uint32_t rts = (uint32_t)((uint64_t)f->ts_ms * 8u);
        int len = f->len;
        if (len > RTP_MTU - 12) len = RTP_MTU - 12;
        pkt[0] = 0x80; pkt[1] = 8;
        pkt[2] = (uint8_t)(s->a_seq >> 8); pkt[3] = (uint8_t)s->a_seq;
        pkt[4] = (uint8_t)(rts >> 24); pkt[5] = (uint8_t)(rts >> 16);
        pkt[6] = (uint8_t)(rts >> 8);  pkt[7] = (uint8_t)rts;
        pkt[8] = (uint8_t)(s->a_ssrc >> 24); pkt[9] = (uint8_t)(s->a_ssrc >> 16);
        pkt[10] = (uint8_t)(s->a_ssrc >> 8); pkt[11] = (uint8_t)s->a_ssrc;
        memcpy(pkt + 12, f->data, len);
        s->a_seq++;
        send_rtp(s, 1, pkt, 12 + len);
        frame_unref(c, f);
        want++;
    }
    LOGF("rtsp", "session %d audio sender stop", s->id);
    return NULL;
}

/* ---------------- RTSP handling ---------------- */
static int read_request(int fd, char *buf, int size)
{
    int len = 0;
    while (len < size - 1) {
        int r = recv(fd, buf + len, 1, 0);
        if (r <= 0) return -1;
        len += r;
        buf[len] = 0;
        if (len >= 4 && strcmp(buf + len - 4, "\r\n\r\n") == 0) break;
        if (len >= 2 && strcmp(buf + len - 2, "\n\n") == 0) break;
    }
    return len;
}

static const char *hdr_val(const char *req, const char *name, char *out, int outsz)
{
    const char *p = req;
    int nlen = strlen(name);
    while ((p = strcasestr(p, name)) != NULL) {
        const char *v = p + nlen;
        while (*v == ' ' || *v == ':') v++;
        int i = 0;
        while (v[i] && v[i] != '\r' && v[i] != '\n' && i < outsz - 1) {
            out[i] = v[i]; i++;
        }
        out[i] = 0;
        return out;
    }
    return NULL;
}

static void rtsp_send(int fd, const char *resp)
{
    send(fd, resp, strlen(resp), 0);
}

static int uri_chan(const char *uri)
{
    /* Explicit main-stream markers win. */
    if (strstr(uri, "chn0") || strstr(uri, "/stream0") ||
        strstr(uri, "subtype=0") || strstr(uri, "main"))
        return 0;
    /* Sub-stream aliases used by common camera apps / NVR conventions. */
    if (strstr(uri, "chn1") || strstr(uri, "stream1") ||
        strstr(uri, "subtype=1") || strstr(uri, "live1") ||
        strstr(uri, "/sub"))
        return 1;
    /* Bare "/1" style paths (path portion after host:port). */
    const char *scheme = strstr(uri, "://");
    const char *path = scheme ? strchr(scheme + 3, '/') : strchr(uri, '/');
    if (path && (strcmp(path, "/1") == 0 || strncmp(path, "/1/", 3) == 0))
        return 1;
    /* Default (root or unknown path): serve the H.264 sub-stream. Many
     * IP+port-only apps cannot specify a path and cannot decode the
     * HEVC main stream; /chn0 remains available explicitly. */
    return 1;
}

static void build_sdp(Session *s, char *out, int outsz)
{
    Channel *c = &chans[s->chan];
    char spsb[1024], ppsb[512], vpsb[512];
    pthread_mutex_lock(&c->mu);
    int sl = c->sps_len, pl = c->pps_len, vl = c->vps_len;
    int codec = c->codec;
    uint8_t spscopy[512], ppscopy[256], vpscopy[256];
    memcpy(spscopy, c->sps, sl); memcpy(ppscopy, c->pps, pl);
    memcpy(vpscopy, c->vps, vl);
    int w = c->width, h = c->height;
    pthread_mutex_unlock(&c->mu);
    b64_encode(spsb, spscopy, sl);
    b64_encode(ppsb, ppscopy, pl);
    b64_encode(vpsb, vpscopy, vl);
    if (codec == 1) {
        snprintf(out, outsz,
            "v=0\r\n"
            "o=- 0 0 IN IP4 0.0.0.0\r\n"
            "s=rtspd\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "t=0 0\r\n"
            "a=control:*\r\n"
            "a=type:broadcast\r\n"
            "m=video 0 RTP/AVP 96\r\n"
            "a=rtpmap:96 H265/90000\r\n"
            "a=fmtp:96 sprop-vps=%s;sprop-sps=%s;sprop-pps=%s\r\n"
            "a=control:trackID=0\r\n"
            "m=audio 0 RTP/AVP 8\r\n"
            "a=rtpmap:8 PCMA/8000\r\n"
            "a=control:trackID=1\r\n",
            vpsb, spsb, ppsb);
        return;
    }
    char prof[7] = "640028";
    if (sl >= 4) {
        static const char hex[] = "0123456789abcdef";
        prof[0] = hex[(spscopy[1] >> 4) & 15]; prof[1] = hex[spscopy[1] & 15];
        prof[2] = hex[(spscopy[2] >> 4) & 15]; prof[3] = hex[spscopy[2] & 15];
        prof[4] = hex[(spscopy[3] >> 4) & 15]; prof[5] = hex[spscopy[3] & 15];
        prof[6] = 0;
    }
    snprintf(out, outsz,
        "v=0\r\n"
        "o=- 0 0 IN IP4 0.0.0.0\r\n"
        "s=rtspd\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "t=0 0\r\n"
        "a=control:*\r\n"
        "a=type:broadcast\r\n"
        "m=video 0 RTP/AVP 96\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "a=fmtp:96 packetization-mode=1;sprop-parameter-sets=%s,%s;profile-level-id=%s\r\n"
        "a=control:trackID=0\r\n"
        "%s"
        "m=audio 0 RTP/AVP 8\r\n"
        "a=rtpmap:8 PCMA/8000\r\n"
        "a=control:trackID=1\r\n",
        spsb, ppsb, prof,
        (w > 0 && h > 0) ? ({ static char fsb[64]; snprintf(fsb, sizeof(fsb), "a=framesize:96 %d-%d\r\n", w, h); fsb; }) : "");
}

static void *client_thread(void *arg)
{
    int fd = (int)(long)arg;
    Session *s = (Session *)calloc(1, sizeof(Session));
    s->conn_fd = fd;
    s->id = __sync_fetch_and_add(&g_sess_id, 1);
    s->v_udp_fd = -1; s->a_udp_fd = -1;
    pthread_mutex_init(&s->wmu, NULL);
    s->v_ssrc = (uint32_t)rand() * 2654435761u + s->id;
    s->a_ssrc = (uint32_t)rand() * 40503u + s->id + 77;
    struct sockaddr_in peer; socklen_t plen = sizeof(peer);
    getpeername(fd, (struct sockaddr *)&peer, &plen);
    char ip[64]; inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
    LOGF("rtsp", "session %d connect from %s", s->id, ip);
    int sess_chan_set = 0;
    char req[8192];
    char resp[8192];
    for (;;) {
        int n = read_request(fd, req, sizeof(req));
        if (n <= 0) break;
        char method[32], uri[1024], ver[32];
        method[0] = uri[0] = ver[0] = 0;
        sscanf(req, "%31s %1023s %31s", method, uri, ver);
        char cseq[64] = "0";
        hdr_val(req, "CSeq:", cseq, sizeof(cseq));
        char *eol = strchr(cseq, '\r'); if (eol) *eol = 0;
        eol = strchr(cseq, '\n'); if (eol) *eol = 0;
        LOGF("rtsp", "s%d %s %s", s->id, method, uri);
        if (strcmp(method, "OPTIONS") == 0) {
            snprintf(resp, sizeof(resp),
                "RTSP/1.0 200 OK\r\nCSeq: %s\r\nPublic: OPTIONS, DESCRIBE, SETUP, PLAY, PAUSE, TEARDOWN, GET_PARAMETER\r\n\r\n", cseq);
            rtsp_send(fd, resp);
        } else if (strcmp(method, "DESCRIBE") == 0) {
            s->chan = uri_chan(uri); sess_chan_set = 1;
            /* wait briefly for SPS */
            for (int i = 0; i < 40; i++) {
                pthread_mutex_lock(&chans[s->chan].mu);
                int have = chans[s->chan].sps_len > 0;
                pthread_mutex_unlock(&chans[s->chan].mu);
                if (have) break;
                usleep(50000);
            }
            char sdp[4096];
            build_sdp(s, sdp, sizeof(sdp));
            snprintf(resp, sizeof(resp),
                "RTSP/1.0 200 OK\r\nCSeq: %s\r\nContent-Type: application/sdp\r\nContent-Length: %zu\r\n\r\n%s",
                cseq, strlen(sdp), sdp);
            rtsp_send(fd, resp);
        } else if (strcmp(method, "SETUP") == 0) {
            if (!sess_chan_set) { s->chan = uri_chan(uri); sess_chan_set = 1; }
            int is_audio = (strstr(uri, "trackID=1") != NULL);
            char trans[512] = "";
            hdr_val(req, "Transport:", trans, sizeof(trans));
            int use_tcp = (strstr(trans, "TCP") != NULL) ||
                          (strstr(trans, "interleaved") != NULL);
            uint16_t srv_base = alloc_udp_pair();
            if (is_audio) {
                s->a_setup = 1;
                if (use_tcp) {
                    s->a_use_tcp = 1;
                    snprintf(resp, sizeof(resp),
                        "RTSP/1.0 200 OK\r\nCSeq: %s\r\nTransport: RTP/AVP/TCP;unicast;interleaved=2-3\r\nSession: %d;timeout=60\r\n\r\n",
                        cseq, s->id);
                } else {
                    int a = 0, b = 0;
                    const char *cp = strstr(trans, "client_port=");
                    if (cp) sscanf(cp + 12, "%d-%d", &a, &b);
                    s->a_rtp_cli_port = (uint16_t)a;
                    s->a_cli = peer; s->a_cli.sin_port = htons((uint16_t)a);
                    s->a_udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
                    { int sndbuf = 1 << 20; setsockopt(s->a_udp_fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)); }
                    struct sockaddr_in baddr; memset(&baddr, 0, sizeof(baddr));
                    baddr.sin_family = AF_INET; baddr.sin_addr.s_addr = htonl(INADDR_ANY);
                    baddr.sin_port = htons(srv_base);
                    bind(s->a_udp_fd, (struct sockaddr *)&baddr, sizeof(baddr));
                    snprintf(resp, sizeof(resp),
                        "RTSP/1.0 200 OK\r\nCSeq: %s\r\nTransport: RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d\r\nSession: %d;timeout=60\r\n\r\n",
                        cseq, a, b, srv_base, srv_base + 1, s->id);
                }
            } else {
                s->v_setup = 1;
                if (use_tcp) {
                    /* interleaved channel from header if present */
                    int ch = 0;
                    const char *ip2 = strstr(trans, "interleaved=");
                    if (ip2) sscanf(ip2 + 12, "%d-", &ch);
                    s->v_use_tcp = 1;
                    snprintf(resp, sizeof(resp),
                        "RTSP/1.0 200 OK\r\nCSeq: %s\r\nTransport: RTP/AVP/TCP;unicast;interleaved=%d-%d\r\nSession: %d;timeout=60\r\n\r\n",
                        cseq, ch, ch + 1, s->id);
                } else {
                    int a = 0, b = 0;
                    const char *cp = strstr(trans, "client_port=");
                    if (cp) sscanf(cp + 12, "%d-%d", &a, &b);
                    s->v_rtp_cli_port = (uint16_t)a;
                    s->v_cli = peer; s->v_cli.sin_port = htons((uint16_t)a);
                    s->v_udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
                    { int sndbuf = 4 << 20; setsockopt(s->v_udp_fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)); }
                    struct sockaddr_in baddr; memset(&baddr, 0, sizeof(baddr));
                    baddr.sin_family = AF_INET; baddr.sin_addr.s_addr = htonl(INADDR_ANY);
                    baddr.sin_port = htons(srv_base);
                    bind(s->v_udp_fd, (struct sockaddr *)&baddr, sizeof(baddr));
                    snprintf(resp, sizeof(resp),
                        "RTSP/1.0 200 OK\r\nCSeq: %s\r\nTransport: RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d\r\nSession: %d;timeout=60\r\n\r\n",
                        cseq, a, b, srv_base, srv_base + 1, s->id);
                }
            }
            rtsp_send(fd, resp);
        } else if (strcmp(method, "PLAY") == 0) {
            snprintf(resp, sizeof(resp),
                "RTSP/1.0 200 OK\r\nCSeq: %s\r\nSession: %d;timeout=60\r\nRange: npt=0.000-\r\n\r\n",
                cseq, s->id);
            rtsp_send(fd, resp);
            s->stop = 0;
            if (s->v_setup && !s->vth_started) {
                pthread_create(&s->vth, NULL, video_sender, s);
                s->vth_started = 1;
            }
            if (s->a_setup && !s->ath_started) {
                pthread_create(&s->ath, NULL, audio_sender, s);
                s->ath_started = 1;
            }
        } else if (strcmp(method, "PAUSE") == 0) {
            s->stop = 1;
            if (s->vth_started) { pthread_join(s->vth, NULL); s->vth_started = 0; }
            if (s->ath_started) { pthread_join(s->ath, NULL); s->ath_started = 0; }
            snprintf(resp, sizeof(resp),
                "RTSP/1.0 200 OK\r\nCSeq: %s\r\nSession: %d\r\n\r\n", cseq, s->id);
            rtsp_send(fd, resp);
        } else if (strcmp(method, "TEARDOWN") == 0) {
            snprintf(resp, sizeof(resp),
                "RTSP/1.0 200 OK\r\nCSeq: %s\r\nSession: %d\r\n\r\n", cseq, s->id);
            rtsp_send(fd, resp);
            break;
        } else if (strcmp(method, "GET_PARAMETER") == 0) {
            snprintf(resp, sizeof(resp),
                "RTSP/1.0 200 OK\r\nCSeq: %s\r\nContent-Length: 0\r\n\r\n", cseq);
            rtsp_send(fd, resp);
        } else {
            snprintf(resp, sizeof(resp),
                "RTSP/1.0 501 Not Implemented\r\nCSeq: %s\r\n\r\n", cseq);
            rtsp_send(fd, resp);
        }
    }
    s->stop = 1;
    if (s->vth_started) pthread_join(s->vth, NULL);
    if (s->ath_started) pthread_join(s->ath, NULL);
    if (s->v_udp_fd >= 0) close(s->v_udp_fd);
    if (s->a_udp_fd >= 0) close(s->a_udp_fd);
    close(fd);
    LOGF("rtsp", "session %d closed", s->id);
    free(s);
    return NULL;
}

static void *listener(void *arg)
{
    (void)arg;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sin; memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_ANY);
    sin.sin_port = htons(RTSP_PORT);
    if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
        LOGF("rtsp", "bind %d failed: %s", RTSP_PORT, strerror(errno));
        return NULL;
    }
    listen(fd, 8);
    LOGF("rtsp", "listening on :%d", RTSP_PORT);
    for (;;) {
        int c = accept(fd, NULL, NULL);
        if (c < 0) continue;
        pthread_t th;
        if (pthread_create(&th, NULL, client_thread, (void *)(long)c) == 0)
            pthread_detach(th);
        else
            close(c);
    }
    return NULL;
}

static void on_signal(int sig) { (void)sig; _exit(0); }

int main(void)
{
    setvbuf(stderr, NULL, _IOLBF, 0);
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    srand(12345 + (unsigned)time(NULL));

    chans[0].name = "main";
    chans[1].name = "sub";
    chans[2].name = "audio";
    for (int i = 0; i < 3; i++) {
        pthread_mutex_init(&chans[i].mu, NULL);
        pthread_cond_init(&chans[i].cond, NULL);
    }

    pthread_t th;
    pthread_create(&th, NULL, feed_tcp, NULL); pthread_detach(th);
    pthread_create(&th, NULL, feed_udp, NULL); pthread_detach(th);

    LOGF("rtspd", "starting (rtsp :%d)", RTSP_PORT);
    listener(NULL);
    return 0;
}
