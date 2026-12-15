/*
 * webmon - tiny status web server for the modified BCR2 V10 firmware.
 *
 * Serves:
 *   /            dashboard (HTML+JS, polls /api/status)
 *   /api/status  JSON with camera/battery/network/SD/heartbeat information
 *   /init.mp4    fMP4 init segment (avc1, sub-stream H.264)
 *   /stream.mp4  live fMP4 fragments, each prefixed with a u32 length
 *
 * Video: the browser appends the init segment and each fragment to a
 * MediaSource SourceBuffer (Chrome/Firefox). We mux the camera's H.264
 * sub-stream (app_media chan 1) into fMP4 ourselves - no transcoding.
 *
 * Build: arm-linux-musleabihf-gcc -static -O2 -o webmon webmon.c -lpthread
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/utsname.h>
#include <dirent.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <net/if.h>

#define FEED_HOST "127.0.0.1"
#define FEED_PORT 5002


/* extracts from webmon.c: muxer + RTSP client */
static int send_all(int fd, const void *buf, int len);

/* ===================== fMP4 muxer (MSE live video) ===================== */
/* Video source: rtspd's /chn1 (the 640x360 H.264 sub-stream) over RTSP
 * interleaved TCP. We deliberately do NOT touch app_media's feed socket:
 * it only accepts a single client and rtspd already owns it. */

typedef struct { unsigned char *b; int n, cap; } Buf;

static void bgrow(Buf *B, int need)
{
    if (B->n + need <= B->cap) return;
    int cap = B->cap ? B->cap : 4096;
    while (cap < B->n + need) cap *= 2;
    B->b = realloc(B->b, cap);
    B->cap = cap;
}

static void b8(Buf *B, unsigned v)  { bgrow(B, 1); B->b[B->n++] = (unsigned char)v; }
static void b16(Buf *B, unsigned v) { b8(B, v >> 8); b8(B, v & 0xff); }
static void b32(Buf *B, unsigned v) { b16(B, v >> 16); b16(B, v & 0xffff); }
static void b64(Buf *B, unsigned long long v) { b32(B, (unsigned)(v >> 32)); b32(B, (unsigned)v); }
static void bmem(Buf *B, const void *p, int n) { bgrow(B, n); memcpy(B->b + B->n, p, n); B->n += n; }
static void bfourcc(Buf *B, const char *t) { bmem(B, t, 4); }

static int box_open(Buf *B, const char *type)
{
    int off = B->n;
    b32(B, 0);
    bfourcc(B, type);
    return off;
}

static void box_close(Buf *B, int off)
{
    unsigned sz = (unsigned)(B->n - off);
    B->b[off] = (unsigned char)(sz >> 24);
    B->b[off + 1] = (unsigned char)(sz >> 16);
    B->b[off + 2] = (unsigned char)(sz >> 8);
    B->b[off + 3] = (unsigned char)sz;
}

/* ---- minimal SPS parsing (width/height/profile) ---- */
typedef struct { const unsigned char *p; int bits; int max; } BR;

static unsigned br_u(BR *r, int n)
{
    unsigned v = 0;
    while (n-- > 0) {
        int byte = r->bits >> 3, bit = 7 - (r->bits & 7);
        unsigned b = (r->bits >> 3) < r->max ? (r->p[byte] >> bit) & 1 : 0;
        r->bits++;
        v = (v << 1) | b;
    }
    return v;
}

static unsigned br_ue(BR *r)
{
    int zeros = 0;
    while (r->bits < r->max * 8 && br_u(r, 1) == 0) zeros++;
    if (!zeros) return 0;
    return ((1u << zeros) - 1) + br_u(r, zeros);
}

static unsigned br_se(BR *r)
{
    unsigned v = br_ue(r);
    return (v & 1) ? (v + 1) / 2 : (unsigned)(-(int)(v / 2));
}

static void parse_sps(const unsigned char *sps, int len, int *w, int *h,
                      char *codec, int csz)
{
    BR r;
    unsigned profile, chroma = 1, frame_mbs_only = 1;
    if (len < 4) return;
    snprintf(codec, csz, "avc1.%02X%02X%02X", sps[1], sps[2], sps[3]);
    r.p = sps + 1; r.bits = 0; r.max = len - 1;
    profile = br_u(&r, 8);
    br_u(&r, 8);            /* constraint flags */
    br_u(&r, 8);            /* level */
    br_ue(&r);              /* seq_parameter_set_id */
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 ||
        profile == 44 || profile == 83 || profile == 86 || profile == 118 ||
        profile == 128 || profile == 138 || profile == 139 || profile == 134 ||
        profile == 135) {
        chroma = br_ue(&r);
        if (chroma == 3) br_u(&r, 1);
        br_ue(&r); br_ue(&r); br_u(&r, 1);
        if (br_u(&r, 1)) {   /* seq_scaling_matrix_present */
            int n = chroma != 3 ? 8 : 12;
            for (int i = 0; i < n; i++) {
                if (br_u(&r, 1)) {
                    int sz = i < 6 ? 16 : 64, last = 8, next = 8;
                    for (int j = 0; j < sz; j++) {
                        if (next) next = (int)((last + br_se(&r) + 256) % 256);
                        last = next ? next : last;
                    }
                }
            }
        }
    }
    br_ue(&r);              /* log2_max_frame_num_minus4 */
    {
        unsigned poct = br_ue(&r);
        if (poct == 0) br_ue(&r);
        else if (poct == 1) {
            br_u(&r, 1); br_se(&r); br_se(&r);
            unsigned n = br_ue(&r);
            for (unsigned i = 0; i < n; i++) br_se(&r);
        }
    }
    br_ue(&r);              /* max_num_ref_frames */
    br_u(&r, 1);            /* gaps_in_frame_num */
    {
        unsigned wmbs = br_ue(&r) + 1;
        unsigned hmap = br_ue(&r) + 1;
        frame_mbs_only = br_u(&r, 1);
        if (!frame_mbs_only) br_u(&r, 1);
        br_u(&r, 1);        /* direct_8x8_inference */
        *w = (int)wmbs * 16;
        *h = (int)hmap * 16 * (frame_mbs_only ? 1 : 2);
    }
}

/* ---- MP4 building ---- */
static void build_init(Buf *B, const unsigned char *sps, int sl,
                       const unsigned char *pps, int pl, int w, int h)
{
    int ftyp, moov, trak, mdia, minf, stbl, mvex, x;
    B->n = 0;
    ftyp = box_open(B, "ftyp");
    bfourcc(B, "isom"); b32(B, 512);
    bfourcc(B, "isom"); bfourcc(B, "iso2"); bfourcc(B, "avc1"); bfourcc(B, "mp41");
    box_close(B, ftyp);

    moov = box_open(B, "moov");
    x = box_open(B, "mvhd");
    b32(B, 0); b32(B, 0); b32(B, 0); b32(B, 1000); b32(B, 0);
    b32(B, 0x00010000); b16(B, 0x0100); b16(B, 0); b32(B, 0); b32(B, 0);
    for (int i = 0; i < 9; i++) b32(B, 0);
    for (int i = 0; i < 6; i++) b32(B, 0);
    b32(B, 2);
    box_close(B, x);

    trak = box_open(B, "trak");
    x = box_open(B, "tkhd");
    b32(B, 0x00000007); b32(B, 0); b32(B, 0); b32(B, 1); b32(B, 0); b32(B, 0);
    b32(B, 0); b32(B, 0); b16(B, 0); b16(B, 0); b16(B, 0); b16(B, 0);
    b32(B, 0x00010000); b32(B, 0); b32(B, 0);
    b32(B, 0); b32(B, 0x00010000); b32(B, 0);
    b32(B, 0); b32(B, 0); b32(B, 0x40000000);
    b32(B, (unsigned)w << 16); b32(B, (unsigned)h << 16);
    box_close(B, x);

    mdia = box_open(B, "mdia");
    x = box_open(B, "mdhd");
    b32(B, 0); b32(B, 0); b32(B, 0); b32(B, 90000); b32(B, 0); b16(B, 0x55c4); b16(B, 0);
    box_close(B, x);

    x = box_open(B, "hdlr");
    b32(B, 0); b32(B, 0); bfourcc(B, "vide"); b32(B, 0); b32(B, 0); b32(B, 0);
    bmem(B, "VideoHandler", 13); b8(B, 0);
    box_close(B, x);

    minf = box_open(B, "minf");
    x = box_open(B, "vmhd");
    b32(B, 0x00000001); b16(B, 0); b16(B, 0); b16(B, 0); b16(B, 0);
    box_close(B, x);

    x = box_open(B, "dinf");
    {   int r = box_open(B, "dref");
        b32(B, 0); b32(B, 1);
        int u = box_open(B, "url ");
        b32(B, 0x00000001);
        box_close(B, u);
        box_close(B, r);
    }
    box_close(B, x);

    stbl = box_open(B, "stbl");
    x = box_open(B, "stsd");
    b32(B, 0); b32(B, 1);
    {   int a2 = box_open(B, "avc1");
        b32(B, 0); b16(B, 0); b16(B, 1);   /* 6 reserved + data_ref_index */
        b16(B, 0); b16(B, 0);              /* pre_defined, reserved */
        b32(B, 0); b32(B, 0); b32(B, 0);   /* pre_defined[3] */
        b16(B, (unsigned)w); b16(B, (unsigned)h);
        b32(B, 0x00480000); b32(B, 0x00480000); b32(B, 0); b16(B, 1);
        for (int i = 0; i < 32; i++) b8(B, 0);
        b16(B, 0x0018); b16(B, 0xffff);
        {   int c = box_open(B, "avcC");
            b8(B, 1); b8(B, sps[1]); b8(B, sps[2]); b8(B, sps[3]);
            b8(B, 0xff); b8(B, 0xe1); b16(B, (unsigned)sl); bmem(B, sps, sl);
            b8(B, 1); b16(B, (unsigned)pl); bmem(B, pps, pl);
            box_close(B, c);
        }
        box_close(B, a2);
    }
    box_close(B, x);

    x = box_open(B, "stts"); b32(B, 0); b32(B, 0); box_close(B, x);
    x = box_open(B, "stsc"); b32(B, 0); b32(B, 0); box_close(B, x);
    x = box_open(B, "stsz");
    b32(B, 0);   /* version + flags */
    b32(B, 0);   /* sample_size (0 = per-sample table below) */
    b32(B, 0);   /* sample_count */
    box_close(B, x);
    x = box_open(B, "stco"); b32(B, 0); b32(B, 0); box_close(B, x);
    box_close(B, stbl);

    box_close(B, minf);
    box_close(B, mdia);
    box_close(B, trak);

    mvex = box_open(B, "mvex");
    x = box_open(B, "trex");
    b32(B, 0); b32(B, 1); b32(B, 1); b32(B, 0); b32(B, 0); b32(B, 0);
    box_close(B, x);
    box_close(B, mvex);

    box_close(B, moov);
}

static void build_fragment(Buf *B, const unsigned char *sample, int slen,
                           unsigned long long dur, unsigned long long dts,
                           int key, unsigned seq, unsigned *out_len)
{
    B->n = 0;
    int moof = box_open(B, "moof");
    {   int m = box_open(B, "mfhd");
        b32(B, 0); b32(B, seq & 0xffffff);
        box_close(B, m);
    }
    int traf = box_open(B, "traf");
    {   int t = box_open(B, "tfhd");
        b32(B, 0x020000);      /* default-base-is-moof */
        b32(B, 1);
        box_close(B, t);
    }
    {   int t = box_open(B, "tfdt");
        b32(B, 0x01000000);    /* version 1 */
        b64(B, dts);
        box_close(B, t);
    }
    {   int t = box_open(B, "trun");
        b32(B, 0x000701);      /* data-offset, duration, size, flags */
        b32(B, 1);             /* sample count */
        int off_pos = B->n;
        b32(B, 0);             /* data offset, patched below */
        b32(B, (unsigned)dur);
        b32(B, (unsigned)slen);
        b32(B, key ? 0 : 0x00010000);
        box_close(B, t);
        box_close(B, traf);
        box_close(B, moof);
        unsigned doff = (unsigned)B->n + 8;   /* moof size + mdat header */
        B->b[off_pos] = (unsigned char)(doff >> 24);
        B->b[off_pos + 1] = (unsigned char)(doff >> 16);
        B->b[off_pos + 2] = (unsigned char)(doff >> 8);
        B->b[off_pos + 3] = (unsigned char)doff;
    }
    {   int m = box_open(B, "mdat");
        bmem(B, sample, slen);
        box_close(B, m);
    }
    *out_len = (unsigned)B->n;
}


static int readn_fd(int fd, void *p, int n)
{
    int got = 0;
    while (got < n) {
        int r = read(fd, (char *)p + got, n - got);
        if (r <= 0) return got;
        got += r;
    }
    return got;
}

/* ---- tiny base64 decoder (for SDP sprop-parameter-sets) ---- */
static int b64val(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int b64_decode(const char *in, int inlen, unsigned char *out, int max)
{
    int n = 0, acc = 0, bits = 0;
    for (int i = 0; i < inlen && in[i] != '=' && in[i] != ';' && in[i] != ',' &&
                    in[i] != '\r' && in[i] != '\n' && in[i] != ' '; i++) {
        int v = b64val((unsigned char)in[i]);
        if (v < 0) break;
        acc = (acc << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n < max) out[n++] = (unsigned char)((acc >> bits) & 0xff);
        }
    }
    return n;
}

/* ---- RTSP client helpers ---- */
static int tcp_connect_port(int port)
{
    struct sockaddr_in sa;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    sa.sin_addr.s_addr = htonl(0x7f000001);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) { close(fd); return -1; }
    return fd;
}

/* read one RTSP response (headers + optional body) into buf */
static int rtsp_read_response(int fd, char *buf, int max)
{
    int n = 0;
    while (n < max - 1) {
        int r = read(fd, buf + n, max - 1 - n);
        if (r <= 0) return -1;
        n += r;
        buf[n] = 0;
        char *hdr_end = strstr(buf, "\r\n\r\n");
        if (!hdr_end) continue;
        int hlen = (int)(hdr_end - buf) + 4;
        int clen = 0;
        char *cl = strstr(buf, "Content-Length:");
        if (cl) clen = atoi(cl + 15);
        if (n >= hlen + clen) return n;
    }
    return n;
}

/* Extract SPS/PPS from the sub-stream SDP (sprop-parameter-sets=<sps>,<pps>). */
static int rtsp_get_params(unsigned char *sps, int *sps_len,
                           unsigned char *pps, int *pps_len)
{
    char req[256], resp[8192];
    int fd = tcp_connect_port(554);
    if (fd < 0) return -1;
    struct timeval tv = { 4, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    snprintf(req, sizeof(req),
             "DESCRIBE rtsp://127.0.0.1:554/chn1 RTSP/1.0\r\nCSeq: 1\r\n"
             "Accept: application/sdp\r\nUser-Agent: webmon\r\n\r\n");
    if (send_all(fd, req, (int)strlen(req)) != 0) { close(fd); return -1; }
    if (rtsp_read_response(fd, resp, sizeof(resp)) < 0) { close(fd); return -1; }
    close(fd);
    char *sp = strstr(resp, "sprop-parameter-sets=");
    if (!sp) return -1;
    sp += strlen("sprop-parameter-sets=");
    char *comma = strchr(sp, ',');
    if (!comma) return -1;
    *sps_len = b64_decode(sp, (int)(comma - sp), sps, 256);
    char *end = comma + 1;
    while (*end && *end != ';' && *end != '\r' && *end != '\n') end++;
    *pps_len = b64_decode(comma + 1, (int)(end - comma - 1), pps, 256);
    return (*sps_len > 0 && *pps_len > 0) ? 0 : -1;
}

/* Keep /tmp/mp4init.bin + /tmp/mp4codec.txt fresh (survives rtspd restarts). */

static int send_all(int fd, const void *buf, int len)
{
    const char *p = buf;
    while (len > 0) {
        int r = send(fd, p, len, MSG_NOSIGNAL);
        if (r <= 0) return -1;
        p += r;
        len -= r;
    }
    return 0;
}


/* ===================== recorder (rolling MP4 segments) ===================== */
static const char *REC_DIR = "/tmp/sdcard/rec";
static unsigned long SEG_MAXBYTES = 8UL * 1024 * 1024;
static unsigned long long SEG_MAXSECS = 60;
static FILE *segf = NULL;
static unsigned long long seg_bytes = 0, seg_start_ts = 0, seg_seq_cur = 0;
static int seg_open = 0;
static Buf g_init = { 0 };

static void scan_dir(unsigned long long *total, unsigned long long *maxseq,
                     unsigned long long *minseq)
{
    *total = 0; *maxseq = 0; *minseq = 0;
    DIR *d = opendir(REC_DIR);
    if (!d) return;
    struct dirent *e;
    int first = 1;
    while ((e = readdir(d)) != NULL) {
        unsigned long s;
        if (sscanf(e->d_name, "seg_%lu.mp4", &s) != 1) continue;
        char p[512];
        snprintf(p, sizeof(p), "%s/%s", REC_DIR, e->d_name);
        struct stat st;
        if (stat(p, &st) != 0) continue;
        *total += (unsigned long long)st.st_size;
        if (s > *maxseq) *maxseq = s;
        if (first || s < *minseq) *minseq = s;
        first = 0;
    }
    closedir(d);
}

static void prune_old(void)
{
    struct statvfs sv;
    if (statvfs(REC_DIR, &sv) != 0 || sv.f_blocks == 0) return;
    unsigned long long quota = (unsigned long long)sv.f_blocks *
                               (unsigned long long)sv.f_bsize * 70 / 100;
    for (;;) {
        unsigned long long total, maxseq, minseq;
        scan_dir(&total, &maxseq, &minseq);
        if (total <= quota || minseq == seg_seq_cur || minseq == 0) break;
        char p[512];
        snprintf(p, sizeof(p), "%s/seg_%06llu.mp4", REC_DIR, minseq);
        fprintf(stderr, "rec: prune %s (dir %llu > quota %llu)\n", p, total, quota);
        if (unlink(p) != 0) break;
    }
}

static int seg_begin(unsigned long long frag_ts)
{
    if (segf) { fclose(segf); segf = NULL; seg_open = 0; }
    unsigned long long total, maxseq, minseq;
    scan_dir(&total, &maxseq, &minseq);
    seg_seq_cur = maxseq + 1;
    /* Prune BEFORE opening: on a completely full card fopen may succeed
     * but the init write fails, and post-open pruning would never run. */
    prune_old();
    char p[512];
    snprintf(p, sizeof(p), "%s/seg_%06llu.mp4", REC_DIR, seg_seq_cur);
    segf = fopen(p, "wb");
    if (!segf) { fprintf(stderr, "rec: cannot open %s: %s\n", p, strerror(errno)); prune_old(); return -1; }
    if (g_init.n > 0 && fwrite(g_init.b, 1, g_init.n, segf) != (size_t)g_init.n) {
        fprintf(stderr, "rec: init write failed\n"); fclose(segf); segf = NULL;
        unlink(p); prune_old(); return -1;
    }
    seg_bytes = (unsigned long long)g_init.n;
    seg_start_ts = frag_ts;
    seg_open = 1;
    fprintf(stderr, "rec: segment %s open (init %dB)\n", p, g_init.n);
    return 0;
}

static int dir_ready(void)
{
    mkdir(REC_DIR, 0755); /* no-op if it exists / parent missing */
    struct statvfs sv;
    if (statvfs(REC_DIR, &sv) != 0) return 0;
    return access(REC_DIR, W_OK) == 0;
}

/* One RTSP recording session; returns when the stream drops. */
static void record_session(void)
{
    char req[384], resp[4096];
    unsigned char sps[256], pps[256];
    int sps_len = 0, pps_len = 0;
    unsigned char *au = malloc(512 << 10);
    int au_len = 0;
    unsigned long long au_ts = 0, prev_ts = 0, base_ts = 0;
    unsigned long long prev_frag_ts = 0, prev_frag_dur = 0;
    int have_prev_frag = 0;
    unsigned seq = 1;
    int key_pending = 0, session = 0;

    if (rtsp_get_params(sps, &sps_len, pps, &pps_len) != 0) {
        fprintf(stderr, "rec: no params from rtspd\n"); free(au); return;
    }
    int w = 640, h = 360;
    char codec[64] = "avc1.42E01E";
    parse_sps(sps, sps_len, &w, &h, codec, sizeof(codec));
    build_init(&g_init, sps, sps_len, pps, pps_len, w, h);

    int in = tcp_connect_port(554);
    if (in < 0) { fprintf(stderr, "rec: rtsp connect failed\n"); free(au); return; }
    struct timeval tv = { 10, 0 };
    setsockopt(in, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    snprintf(req, sizeof(req),
             "SETUP rtsp://127.0.0.1:554/chn1 RTSP/1.0\r\nCSeq: 2\r\n"
             "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
    if (send_all(in, req, (int)strlen(req)) != 0) { close(in); free(au); return; }
    if (rtsp_read_response(in, resp, sizeof(resp)) < 0) { close(in); free(au); return; }
    {
        char *sp = strstr(resp, "Session:");
        if (sp) session = atoi(sp + 8);
    }
    if (session == 0) { fprintf(stderr, "rec: no session\n"); close(in); free(au); return; }

    snprintf(req, sizeof(req),
             "PLAY rtsp://127.0.0.1:554/chn1 RTSP/1.0\r\nCSeq: 3\r\n"
             "Session: %d\r\nRange: npt=0.000-\r\n\r\n", session);
    if (send_all(in, req, (int)strlen(req)) != 0) { close(in); free(au); return; }
    if (rtsp_read_response(in, resp, sizeof(resp)) < 0) { close(in); free(au); return; }
    fprintf(stderr, "rec: session %d playing\n", session);

    Buf frag = { 0 };
    long au_n = 0;
    for (;;) {
        unsigned char h4[4];
        if (readn_fd(in, h4, 4) != 4) break;
        if (h4[0] != '$') { char line[256]; (void)readn_fd(in, line, 1); continue; }
        int ch = h4[1];
        int len = (h4[2] << 8) | h4[3];
        if (len <= 0 || len > 65535) break;
        unsigned char *pkt = malloc(len);
        if (readn_fd(in, pkt, len) != len) { free(pkt); break; }
        if (ch != 0) { free(pkt); continue; }
        {
            int hlen = 12 + 4 * (pkt[0] & 0x0f);
            if (pkt[0] & 0x10) hlen += 4 + 4 * ((pkt[hlen + 2] << 8) | pkt[hlen + 3]);
            int marker = pkt[1] & 0x80;
            unsigned long long ts = ((unsigned long long)pkt[4] << 24) | (pkt[5] << 16) |
                                    (pkt[6] << 8) | pkt[7];
            unsigned char *pl = pkt + hlen;
            int plen = len - hlen;
            if (plen > 0) {
                int nal = pl[0] & 0x1f;
                if (nal == 28 && plen > 2) {
                    int start = pl[1] & 0x80, end = pl[1] & 0x40;
                    int hdrbyte = (pl[0] & 0xe0) | (pl[1] & 0x1f);
                    int type = pl[1] & 0x1f;
                    if (start) {
                        au[4] = (unsigned char)hdrbyte;
                        au_len = 5;
                        au_ts = ts;
                        if (type == 5) key_pending = 1;
                    }
                    if (au_len > 0) {
                        int n = plen - 2;
                        if (au_len + n < (512 << 10)) { memcpy(au + au_len, pl + 2, n); au_len += n; }
                    }
                    if (end && au_len > 5) {
                        int nlen = au_len - 4;
                        au[0] = (unsigned char)(nlen >> 24); au[1] = (unsigned char)(nlen >> 16);
                        au[2] = (unsigned char)(nlen >> 8);  au[3] = (unsigned char)nlen;
                        goto done_au;
                    }
                } else if (nal == 24 && plen > 2) {
                    int off = 1;
                    au_len = 0;
                    while (off + 2 <= plen) {
                        int n = (pl[off] << 8) | pl[off + 1];
                        off += 2;
                        if (n <= 0 || off + n > plen) break;
                        if (au_len + n + 4 < (512 << 10)) {
                            au[au_len] = (unsigned char)(n >> 24);
                            au[au_len + 1] = (unsigned char)(n >> 16);
                            au[au_len + 2] = (unsigned char)(n >> 8);
                            au[au_len + 3] = (unsigned char)n;
                            memcpy(au + au_len + 4, pl + off, n);
                            au_len += n + 4;
                        }
                        off += n;
                    }
                    au_ts = ts;
                } else {
                    if (plen + 4 < (512 << 10)) {
                        au[0] = (unsigned char)(plen >> 24); au[1] = (unsigned char)(plen >> 16);
                        au[2] = (unsigned char)(plen >> 8);  au[3] = (unsigned char)plen;
                        memcpy(au + 4, pl, plen);
                        au_len = plen + 4;
                        au_ts = ts;
                        if (nal == 5) key_pending = 1;
                    }
                }
                if (marker) {
done_au:
                    if (au_len > 4) {
                        unsigned long long dur = (prev_ts && au_ts > prev_ts) ? au_ts - prev_ts : 6000;
                        if (dur > 90000) dur = 6000;
                        prev_ts = au_ts;
                        if (!base_ts) base_ts = au_ts;
                        unsigned long long frag_ts = au_ts >= base_ts
                            ? au_ts - base_ts
                            : au_ts + (1ULL << 32) - base_ts;
                        if (have_prev_frag) {
                            unsigned long long expect = prev_frag_ts + prev_frag_dur;
                            if (frag_ts > expect + 9000 || frag_ts < prev_frag_ts)
                                frag_ts = expect;
                        }
                        prev_frag_ts = frag_ts; prev_frag_dur = dur; have_prev_frag = 1;
                        {
                            unsigned olen = 0;
                            build_fragment(&frag, au, au_len, dur, frag_ts, key_pending, seq++, &olen);
                            if (!seg_open) {
                                if (seg_begin(frag_ts) != 0) { free(pkt); goto out; }
                            } else if (key_pending &&
                                       (frag_ts - seg_start_ts > SEG_MAXSECS * 90000ULL ||
                                        seg_bytes > SEG_MAXBYTES)) {
                                if (seg_begin(frag_ts) != 0) { free(pkt); goto out; }
                            }
                            if (fwrite(frag.b, 1, olen, segf) != olen) {
                                fprintf(stderr, "rec: write failed: %s\n", strerror(errno));
                                free(pkt); goto out;
                            }
                            fflush(segf);
                            seg_bytes += olen;
                            au_n++;
                        }
                    }
                    au_len = 0;
                    key_pending = 0;
                }
            }
        }
        free(pkt);
    }
out:
    fprintf(stderr, "rec: session ended, %ld fragments written\n", au_n);
    if (segf) { fclose(segf); segf = NULL; seg_open = 0; }
    close(in);
    free(au); free(frag.b);
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    if (argc > 1) REC_DIR = argv[1];
    if (argc > 2) SEG_MAXBYTES = strtoul(argv[2], NULL, 0);
    if (argc > 3) SEG_MAXSECS = strtoull(argv[3], NULL, 0);
    fprintf(stderr, "recorder: dir=%s seg_max=%luB/%llus\n", REC_DIR, SEG_MAXBYTES, SEG_MAXSECS);
    for (;;) {
        if (!dir_ready()) {
            fprintf(stderr, "rec: output dir not ready, retrying in 10s\n");
            sleep(10);
            continue;
        }
        record_session();
        sleep(2);
    }
    return 0;
}
