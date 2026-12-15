/*
 * onvifd - minimal ONVIF (Profile S/T-ish) responder for the BCR2 V10.
 *
 * Purpose: let ONVIF camera apps (tinyCam, IP Cam Viewer, VLC/NVRs)
 * discover the camera and fetch stream URIs, instead of typing RTSP URLs.
 *
 *   UDP 239.255.255.250:3702  WS-Discovery Probe -> ProbeMatches (unicast)
 *   TCP :80                   SOAP device/media/imaging/events services
 *
 * Streams handed out by GetStreamUri:
 *   profile_sub  -> rtsp://<ip>:554/chn1   (H.264 640x360, listed FIRST)
 *   profile_main -> rtsp://<ip>:554/chn0   (H.265 2560x1440)
 *
 * No authentication is enforced (the RTSP server has none either);
 * UsernameToken headers in requests are accepted and ignored.
 *
 * Build: arm-linux-musleabihf-gcc -static -O2 -Wall -o onvifd onvifd.c
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <net/if.h>

#define ONVIF_HTTP_PORT 80
#define DISCOVERY_PORT  3702
#define DISCOVERY_GROUP "239.255.255.250"

/* ------------------------------------------------------------- utils ---- */

static int send_all(int fd, const void *buf, int len)
{
    const char *p = (const char *)buf;
    while (len > 0) {
        int n = (int)send(fd, p, len, 0);
        if (n <= 0) return -1;
        p += n; len -= n;
    }
    return 0;
}

typedef struct { char *b; int n, cap; } Buf;

static void bput(Buf *B, const char *s)
{
    int len = (int)strlen(s);
    if (B->n + len + 1 > B->cap) {
        int cap = B->cap ? B->cap : 4096;
        while (B->n + len + 1 > cap) cap *= 2;
        B->b = realloc(B->b, cap);
        if (!B->b) return;
        B->cap = cap;
    }
    memcpy(B->b + B->n, s, len + 1);
    B->n += len;
}

static void bprintf(Buf *B, const char *fmt, ...)
{
    char tmp[8192];   /* profile template exceeds 1K; truncation corrupts XML */
    va_list ap; va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    bput(B, tmp);
}

static int iface_ip(const char *name, char *out, int max)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq ifr;
    if (fd < 0) return -1;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", name);
    if (ioctl(fd, SIOCGIFADDR, &ifr) < 0) { close(fd); return -1; }
    close(fd);
    snprintf(out, max, "%s", inet_ntoa(((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr));
    return 0;
}

static void camera_ip(char *out, int max)
{
    /* iot0 may not have its DHCP address yet at boot (WiFi via MCU takes
     * ~10-30s); retry instead of caching an empty/wrong address. No
     * hardcoded LAN address (scrubbed). */
    for (int i = 0; i < 60; i++) {
        if (iface_ip("iot0", out, max) == 0) return;
        sleep(1);
    }
    snprintf(out, max, "");
}

static void camera_mac(char *out, int max)   /* "04:7e:..." or "" */
{
    int fd = open("/sys/class/net/iot0/address", O_RDONLY);
    out[0] = 0;
    if (fd < 0) return;
    int n = (int)read(fd, out, max - 1);
    close(fd);
    if (n < 0) n = 0;
    out[n] = 0;
    while (n > 0 && (out[n-1] == '\n' || out[n-1] == '\r')) out[--n] = 0;
}

static void make_uuid(char *out, int max)    /* urn:uuid:xxxxxxxx-... from MAC */
{
    char mac[32];
    unsigned char m[6] = {0,0,0,0,0,0};
    camera_mac(mac, sizeof(mac));
    if (mac[0]) {
        unsigned int v[6] = {0,0,0,0,0,0};
        if (sscanf(mac, "%02x:%02x:%02x:%02x:%02x:%02x",
                   &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6)
            for (int i = 0; i < 6; i++) m[i] = (unsigned char)v[i];
    } else {
        unsigned int t = (unsigned int)time(NULL) ^ (unsigned int)getpid();
        for (int i = 0; i < 6; i++) { m[i] = (unsigned char)(t & 0xff); t >>= 8; }
    }
    snprintf(out, max, "urn:uuid:%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x",
             m[0], m[1], m[2], m[3], m[4], m[5], 0x40, m[0], 0x80, m[1], m[2], m[3], m[4], m[5]);
}

static void now_iso(char *out, int max)      /* e.g. 2026-12-14T19:00:00Z */
{
    time_t t = time(NULL);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    strftime(out, max, "%Y-%m-%dT%H:%M:%SZ", &tmv);
}

/* extract element text after a local name: <x:Foo>text</x:Foo> -> text */
static int xml_text(const char *req, const char *local, char *out, int max)
{
    const char *p = strstr(req, local);
    if (!p) return -1;
    p = strchr(p, '>');
    if (!p) return -1;
    p++;
    const char *e = strchr(p, '<');
    if (!e) return -1;
    int n = (int)(e - p);
    if (n >= max) n = max - 1;
    memcpy(out, p, n);
    out[n] = 0;
    return 0;
}

/* -------------------------------------------------------- SOAP bodies --- */

static void envelope_open(Buf *B)
{
    bput(B, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<SOAP-ENV:Envelope xmlns:SOAP-ENV=\"http://www.w3.org/2003/05/soap-envelope\" "
        "xmlns:SOAP-ENC=\"http://www.w3.org/2003/05/soap-encoding\" "
        "xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\" "
        "xmlns:xsd=\"http://www.w3.org/2001/XMLSchema\" "
        "xmlns:wsa5=\"http://www.w3.org/2005/08/addressing\" "
        "xmlns:wsnt=\"http://docs.oasis-open.org/wsn/b-2\" "
        "xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\" "
        "xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\" "
        "xmlns:tev=\"http://www.onvif.org/ver10/events/wsdl\" "
        "xmlns:timg=\"http://www.onvif.org/ver20/imaging/wsdl\" "
        "xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
        "<SOAP-ENV:Header/><SOAP-ENV:Body>");
}

static void envelope_close(Buf *B)
{
    bput(B, "</SOAP-ENV:Body></SOAP-ENV:Envelope>");
}

static void xaddr(Buf *B, const char *ip, const char *path)
{
    bprintf(B, "http://%s:%d%s", ip, ONVIF_HTTP_PORT, path);
}

static void add_profile(Buf *B, const char *token, const char *name,
                        const char *enc, int w, int h, int fps, int kbps,
                        const char *codec_cfg)
{
    bprintf(B,
        "<trt:Profiles _token=\"%s\" fixed=\"true\">"
        "<tt:Name>%s</tt:Name>"
        "<tt:VideoSourceConfiguration token=\"videosource0\">"
        "<tt:Name>VideoSource</tt:Name><tt:UseCount>0</tt:UseCount>"
        "<tt:SourceToken>videosource0</tt:SourceToken>"
        "<tt:Bounds x=\"0\" y=\"0\" width=\"%d\" height=\"%d\"/>"
        "</tt:VideoSourceConfiguration>"
        "<tt:AudioSourceConfiguration token=\"audiosource0\">"
        "<tt:Name>AudioSource</tt:Name><tt:UseCount>0</tt:UseCount>"
        "<tt:SourceToken>audiosource0</tt:SourceToken>"
        "</tt:AudioSourceConfiguration>"
        "<tt:VideoEncoderConfiguration token=\"%s_enc\">"
        "<tt:Name>VideoEncoder</tt:Name><tt:UseCount>0</tt:UseCount>"
        "<tt:Encoding>%s</tt:Encoding>"
        "<tt:Resolution><tt:Width>%d</tt:Width><tt:Height>%d</tt:Height></tt:Resolution>"
        "<tt:Quality>5</tt:Quality>"
        "<tt:RateControl><tt:FrameRateLimit>%d</tt:FrameRateLimit>"
        "<tt:BitrateLimit>%d</tt:BitrateLimit></tt:RateControl>"
        "%s"
        "</tt:VideoEncoderConfiguration>"
        "<tt:AudioEncoderConfiguration token=\"audioencoder0\">"
        "<tt:Name>AudioEncoder</tt:Name><tt:UseCount>0</tt:UseCount>"
        "<tt:Encoding>G711</tt:Encoding><tt:Bitrate>64</tt:Bitrate>"
        "<tt:SampleRate>8000</tt:SampleRate>"
        "</tt:AudioEncoderConfiguration>"
        "</trt:Profiles>",
        token, name, w, h, token, enc, w, h, fps, kbps, codec_cfg);
}

static void build_profiles(Buf *B, const char *only_token)
{
    /* sub-stream first: many apps default to Profiles[0] */
    if (!only_token || strcmp(only_token, "profile_sub") == 0)
        add_profile(B, "profile_sub", "SubStream", "H264", 640, 360, 15, 1024,
            "<tt:H264Config><tt:GOVLength>30</tt:GOVLength>"
            "<tt:H264Profile>High</tt:H264Profile></tt:H264Config>");
    if (!only_token || strcmp(only_token, "profile_main") == 0)
        /* H.265 belongs to ONVIF Profile T; omit codec config (ver10 schema
         * has no H265Config element and strict parsers may reject it). */
        add_profile(B, "profile_main", "MainStream", "H265", 2560, 1440, 15, 4096, "");
}

static const char *action_of(const char *body)
{
    static const char *acts[] = {
        "GetStreamUri", "GetProfiles", "GetProfile", "GetVideoSources",
        "GetDeviceInformation", "GetCapabilities", "GetServices",
        "GetHostname", "GetImagingSettings", "GetOptions", "GetVideoSourceConfiguration",
        "GetAudioSourceConfigurations", "GetVideoEncoderConfigurations",
        "CreatePullPointSubscription", "PullMessages", "Renew", "Unsubscribe",
        "GetEventProperties", NULL
    };
    for (int i = 0; acts[i]; i++)
        if (strstr(body, acts[i])) return acts[i];
    return NULL;
}

static int handle_soap(const char *body, Buf *out)
{
    char ip[64];
    camera_ip(ip, sizeof(ip));
    const char *act = action_of(body);
    envelope_open(out);

    if (act && strcmp(act, "GetDeviceInformation") == 0) {
        char mac[32]; camera_mac(mac, sizeof(mac));
        char serial[48];
        if (mac[0]) {
            /* serial = MAC without colons, upper case kept simple */
            int j = 0;
            for (int i = 0; mac[i] && j < (int)sizeof(serial) - 1; i++)
                if (mac[i] != ':') serial[j++] = mac[i];
            serial[j] = 0;
        } else snprintf(serial, sizeof(serial), "BCR2V10");
        bprintf(out,
            "<tds:GetDeviceInformationResponse>"
            "<tds:Manufacturer>Towsen</tds:Manufacturer>"
            "<tds:Model>BCR2 V10</tds:Model>"
            "<tds:FirmwareVersion>custom-2026.12</tds:FirmwareVersion>"
            "<tds:SerialNumber>%s</tds:SerialNumber>"
            "<tds:HardwareId>RV1103B</tds:HardwareId>"
            "</tds:GetDeviceInformationResponse>", serial);
    }
    else if (act && strcmp(act, "GetCapabilities") == 0) {
        bput(out, "<tds:GetCapabilitiesResponse><tds:Capabilities>");
        bprintf(out, "<tt:Analytics><tt:XAddr>http://%s:%d/onvif/analytics</tt:XAddr>"
                     "<tt:UnnamedRuleSupport>true</tt:UnnamedRuleSupport>"
                     "<tt:RuleSupport/></tt:Analytics>", ip, ONVIF_HTTP_PORT);
        bprintf(out, "<tt:Device><tt:XAddr>http://%s:%d/onvif/device_service</tt:XAddr></tt:Device>",
                ip, ONVIF_HTTP_PORT);
        bprintf(out, "<tt:Events><tt:XAddr>http://%s:%d/onvif/events</tt:XAddr>"
                     "<tt:WSSubscriptionPolicySupport>true</tt:WSSubscriptionPolicySupport>"
                     "<tt:WSPullPointSupport>true</tt:WSPullPointSupport></tt:Events>", ip, ONVIF_HTTP_PORT);
        bprintf(out, "<tt:Imaging><tt:XAddr>http://%s:%d/onvif/imaging</tt:XAddr></tt:Imaging>",
                ip, ONVIF_HTTP_PORT);
        bprintf(out, "<tt:Media><tt:XAddr>http://%s:%d/onvif/media</tt:XAddr>"
                     "<tt:StreamingCapabilities>"
                     "<tt:RTP_RTSP_TCP>true</tt:RTP_RTSP_TCP>"
                     "<tt:RTPMulticast>false</tt:RTPMulticast>"
                     "</tt:StreamingCapabilities></tt:Media>", ip, ONVIF_HTTP_PORT);
        bput(out, "</tds:Capabilities></tds:GetCapabilitiesResponse>");
    }
    else if (act && strcmp(act, "GetServices") == 0) {
        bput(out, "<tds:GetServicesResponse>");
        bprintf(out, "<tds:Service><tds:Namespace>http://www.onvif.org/ver10/device/wsdl</tds:Namespace>"
                "<tds:XAddr>http://%s:%d/onvif/device_service</tds:XAddr><tds:Version>"
                "<tt:Major>2</tt:Major><tt:Minor>6</tt:Minor></tds:Version></tds:Service>",
                ip, ONVIF_HTTP_PORT);
        bprintf(out, "<tds:Service><tds:Namespace>http://www.onvif.org/ver10/media/wsdl</tds:Namespace>"
                "<tds:XAddr>http://%s:%d/onvif/media</tds:XAddr><tds:Version>"
                "<tt:Major>2</tt:Major><tt:Minor>6</tt:Minor></tds:Version></tds:Service>",
                ip, ONVIF_HTTP_PORT);
        bprintf(out, "<tds:Service><tds:Namespace>http://www.onvif.org/ver10/events/wsdl</tds:Namespace>"
                "<tds:XAddr>http://%s:%d/onvif/events</tds:XAddr><tds:Version>"
                "<tt:Major>2</tt:Major><tt:Minor>6</tt:Minor></tds:Version></tds:Service>",
                ip, ONVIF_HTTP_PORT);
        bprintf(out, "<tds:Service><tds:Namespace>http://www.onvif.org/ver20/imaging/wsdl</tds:Namespace>"
                "<tds:XAddr>http://%s:%d/onvif/imaging</tds:XAddr><tds:Version>"
                "<tt:Major>2</tt:Major><tt:Minor>0</tt:Minor></tds:Version></tds:Service>",
                ip, ONVIF_HTTP_PORT);
        bput(out, "</tds:GetServicesResponse>");
    }
    else if (act && (strcmp(act, "GetProfiles") == 0)) {
        bput(out, "<trt:GetProfilesResponse>");
        build_profiles(out, NULL);
        bput(out, "</trt:GetProfilesResponse>");
    }
    else if (act && strcmp(act, "GetProfile") == 0) {
        char tok[128] = "";
        xml_text(body, "ProfileToken", tok, sizeof(tok));
        bput(out, "<trt:GetProfileResponse>");
        build_profiles(out, tok[0] ? tok : NULL);
        bput(out, "</trt:GetProfileResponse>");
    }
    else if (act && strcmp(act, "GetStreamUri") == 0) {
        char tok[128] = "";
        xml_text(body, "ProfileToken", tok, sizeof(tok));
        const char *path = (tok[0] && strstr(tok, "main")) ? "chn0" : "chn1";
        /* fall back to substring search if token element used a prefix */
        if (!tok[0] && strstr(body, "main")) path = "chn0";
        bprintf(out,
            "<trt:GetStreamUriResponse><trt:MediaUri>"
            "<tt:Uri>rtsp://%s:554/%s</tt:Uri>"
            "<tt:InvalidAfterConnect>false</tt:InvalidAfterConnect>"
            "<tt:InvalidAfterReboot>false</tt:InvalidAfterReboot>"
            "<tt:Timeout>PT60S</tt:Timeout>"
            "</trt:MediaUri></trt:GetStreamUriResponse>", ip, path);
    }
    else if (act && strcmp(act, "GetVideoSources") == 0) {
        bput(out,
            "<trt:GetVideoSourcesResponse>"
            "<trt:VideoSources token=\"videosource0\">"
            "<tt:Framerate>15</tt:Framerate>"
            "<tt:Resolution><tt:Width>2560</tt:Width><tt:Height>1440</tt:Height></tt:Resolution>"
            "</trt:VideoSources></trt:GetVideoSourcesResponse>");
    }
    else if (act && strcmp(act, "GetHostname") == 0) {
        bput(out, "<tds:GetHostnameResponse><tds:HostnameInformation>"
                  "<tt:FromDHCP>true</tt:FromDHCP><tt:Name>BCR2V10</tt:Name>"
                  "</tds:HostnameInformation></tds:GetHostnameResponse>");
    }
    else if (act && strcmp(act, "GetImagingSettings") == 0) {
        bput(out,
            "<timg:GetImagingSettingsResponse><timg:ImagingSettings>"
            "<timg:Brightness>50</timg:Brightness>"
            "<timg:ColorSaturation>50</timg:ColorSaturation>"
            "<timg:Contrast>50</timg:Contrast>"
            "<timg:Sharpness>50</timg:Sharpness>"
            "</timg:ImagingSettings></timg:GetImagingSettingsResponse>");
    }
    else if (act && strcmp(act, "GetOptions") == 0) {
        bput(out,
            "<timg:GetOptionsResponse><timg:Options>"
            "<timg:Brightness><tt:Min>0</tt:Min><tt:Max>100</tt:Max></timg:Brightness>"
            "<timg:ColorSaturation><tt:Min>0</tt:Min><tt:Max>100</tt:Max></timg:ColorSaturation>"
            "<timg:Contrast><tt:Min>0</tt:Min><tt:Max>100</tt:Max></timg:Contrast>"
            "<timg:Sharpness><tt:Min>0</tt:Min><tt:Max>100</tt:Max></timg:Sharpness>"
            "</timg:Options></timg:GetOptionsResponse>");
    }
    else if (act && strcmp(act, "CreatePullPointSubscription") == 0) {
        char now[32]; now_iso(now, sizeof(now));
        bprintf(out,
            "<tev:CreatePullPointSubscriptionResponse>"
            "<tev:SubscriptionReference><wsa5:Address>http://%s:%d/onvif/events/subscription</wsa5:Address></tev:SubscriptionReference>"
            "<tev:CurrentTime>%s</tev:CurrentTime>"
            "<tev:TerminationTime>%s</tev:TerminationTime>"
            "</tev:CreatePullPointSubscriptionResponse>",
            ip, ONVIF_HTTP_PORT, now, now);
    }
    else if (act && (strcmp(act, "PullMessages") == 0 || strcmp(act, "Renew") == 0 ||
                     strcmp(act, "Unsubscribe") == 0 || strcmp(act, "GetEventProperties") == 0)) {
        char now[32]; now_iso(now, sizeof(now));
        if (strcmp(act, "PullMessages") == 0)
            bprintf(out, "<tev:PullMessagesResponse><tev:CurrentTime>%s</tev:CurrentTime>"
                         "<tev:TerminationTime>%s</tev:TerminationTime></tev:PullMessagesResponse>",
                    now, now);
        else if (strcmp(act, "Renew") == 0)
            bprintf(out, "<tev:RenewResponse><tev:TerminationTime>%s</tev:TerminationTime></tev:RenewResponse>", now);
        else if (strcmp(act, "GetEventProperties") == 0)
            bput(out, "<tev:GetEventPropertiesResponse><tev:TopicSet/></tev:GetEventPropertiesResponse>");
        else
            bput(out, "<tev:UnsubscribeResponse/>");
    }
    else {
        /* Valid empty response for configuration getters we do not model. */
        bput(out, "<tds:GetResponse/>");
    }
    envelope_close(out);
    return 0;
}

/* --------------------------------------------------------- HTTP layer --- */

/* read one HTTP request; returns body offset/length via pointers */
static int read_request(int fd, char *buf, int max, int *body_off)
{
    int n = 0, clen = -1;
    struct timeval tv = { 10, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    while (n < max - 1) {
        int r = (int)recv(fd, buf + n, max - 1 - n, 0);
        if (r <= 0) break;
        n += r;
        buf[n] = 0;
        char *cl = strcasestr(buf, "Content-Length:");
        if (cl) clen = atoi(cl + 15);
        char *he = strstr(buf, "\r\n\r\n");
        if (he) {
            int blen = n - (int)(he + 4 - buf);
            if (clen < 0) { *body_off = (int)(he + 4 - buf); return n; }
            if (blen >= clen) { *body_off = (int)(he + 4 - buf); return n; }
        }
    }
    buf[n] = 0;
    char *he = strstr(buf, "\r\n\r\n");
    *body_off = he ? (int)(he + 4 - buf) : n;
    return n;
}

static void handle_http(int fd)
{
    char *req = malloc(32768);
    if (!req) return;
    int body_off = 0;
    int n = read_request(fd, req, 32768 - 1, &body_off);
    if (n <= 0) { free(req); return; }
    char method[16] = "", path[512] = "/";
    sscanf(req, "%15s %511s", method, path);
    const char *body = req + body_off;

    if (strcasecmp(method, "POST") == 0 && body[0]) {
        Buf out = {0};
        handle_soap(body, &out);
        char hdr[512];
        int hl = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\nContent-Type: application/soap+xml; charset=utf-8\r\n"
            "Content-Length: %d\r\nConnection: close\r\n\r\n", out.n);
        send_all(fd, hdr, hl);
        if (out.b) send_all(fd, out.b, out.n);
        free(out.b);
        fprintf(stderr, "http %s %s -> soap %d bytes\n", method, path, out.n);
    } else {
        const char *txt = "onvifd: minimal ONVIF responder (device/media/imaging/events)\n";
        char hdr[256];
        int hl = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %d\r\nConnection: close\r\n\r\n",
            (int)strlen(txt));
        send_all(fd, hdr, hl);
        send_all(fd, txt, (int)strlen(txt));
    }
    free(req);
}

/* ------------------------------------------------------- WS-Discovery --- */

static void discovery_loop(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { perror("disc socket"); _exit(1); }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(DISCOVERY_PORT);
    sa.sin_addr.s_addr = INADDR_ANY;
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) { perror("disc bind"); _exit(1); }

    char ip[64];
    camera_ip(ip, sizeof(ip));
    struct in_addr ia;
    inet_aton(DISCOVERY_GROUP, &ia);
    /* At boot iot0 may have no address yet and the join fails (ENODEV).
     * Retry by interface index until the group membership sticks, so
     * multicast Probes are received after a reboot. */
    int joined = 0;
    for (int attempt = 0; attempt < 30 && !joined; attempt++) {
        struct ip_mreqn mreq;
        struct ifreq ifr;
        memset(&mreq, 0, sizeof(mreq));
        mreq.imr_multiaddr = ia;
        memset(&ifr, 0, sizeof(ifr));
        snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "iot0");
        if (ioctl(fd, SIOCGIFINDEX, &ifr) == 0)
            mreq.imr_ifindex = ifr.ifr_ifindex;
        memset(&ifr, 0, sizeof(ifr));
        snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "iot0");
        if (ioctl(fd, SIOCGIFADDR, &ifr) == 0)
            mreq.imr_address = ((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr;
        if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) == 0)
            joined = 1;
        else if (attempt == 0)
            fprintf(stderr, "disc join retrying: %s\n", strerror(errno));
        else
            sleep(2);
    }
    if (!joined) fprintf(stderr, "disc join failed: %s\n", strerror(errno));
    camera_ip(ip, sizeof(ip));
    fprintf(stderr, "onvifd discovery listening on %s:%d ip=%s joined=%d\n",
            DISCOVERY_GROUP, DISCOVERY_PORT, ip, joined);

    static char rbuf[8192];
    for (;;) {
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        int n = (int)recvfrom(fd, rbuf, sizeof(rbuf) - 1, 0,
                              (struct sockaddr *)&from, &flen);
        if (n <= 0) continue;
        rbuf[n] = 0;
        int is_probe = strstr(rbuf, "Probe") != NULL;
        int is_resolve = strstr(rbuf, "Resolve") != NULL;
        if (!is_probe && !is_resolve) continue;

        char msgid[128] = "";
        xml_text(rbuf, "MessageID", msgid, sizeof(msgid));
        char ip2[64]; camera_ip(ip2, sizeof(ip2));
        char uuid[128]; make_uuid(uuid, sizeof(uuid));
        char myid[64];
        snprintf(myid, sizeof(myid), "urn:uuid:%08x%04x",
                 (unsigned)time(NULL) ^ (unsigned)getpid(), (unsigned)getpid());

        Buf out = {0};
        bput(&out,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<SOAP-ENV:Envelope xmlns:SOAP-ENV=\"http://www.w3.org/2003/05/soap-envelope\" "
            "xmlns:wsa5=\"http://www.w3.org/2005/08/addressing\" "
            "xmlns:tds=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\" "
            "xmlns:dn=\"http://www.onvif.org/ver10/network/wsdl\">"
            "<SOAP-ENV:Header>");
        bprintf(&out, "<wsa5:Action>http://schemas.xmlsoap.org/ws/2005/04/discovery/%s</wsa5:Action>",
                is_probe ? "ProbeMatches" : "ResolveMatches");
        bprintf(&out, "<wsa5:MessageID>%s</wsa5:MessageID>", myid);
        if (msgid[0]) bprintf(&out, "<wsa5:RelatesTo>%s</wsa5:RelatesTo>", msgid);
        bput(&out, "</SOAP-ENV:Header><SOAP-ENV:Body>");
        bprintf(&out, "<tds:%s><tds:%sMatch>",
                is_probe ? "ProbeMatches" : "ResolveMatches",
                is_probe ? "Probe" : "Resolve");
        bprintf(&out, "<wsa5:EndpointReference><wsa5:Address>%s</wsa5:Address></wsa5:EndpointReference>", uuid);
        bput(&out, "<tds:Types><dn:NetworkVideoTransmitter/></tds:Types>");
        bput(&out, "<tds:Scopes>onvif://www.onvif.org/type/video_encoder "
                   "onvif://www.onvif.org/type/NetworkVideoTransmitter "
                   "onvif://www.onvif.org/name/BCR2V10 "
                   "onvif://www.onvif.org/hardware/RV1103B "
                   "onvif://www.onvif.org/location/unknown</tds:Scopes>");
        bprintf(&out, "<tds:XAddrs>http://%s:%d/onvif/device_service</tds:XAddrs>",
                ip2, ONVIF_HTTP_PORT);
        bput(&out, "<tds:MetadataVersion>1</tds:MetadataVersion>");
        bprintf(&out, "</tds:%sMatch></tds:%s></SOAP-ENV:Body></SOAP-ENV:Envelope>",
                is_probe ? "Probe" : "Resolve",
                is_probe ? "ProbeMatches" : "ResolveMatches");
        sendto(fd, out.b, out.n, 0, (struct sockaddr *)&from, flen);
        fprintf(stderr, "discovery %s from %s -> %d bytes\n",
                is_probe ? "Probe" : "Resolve", inet_ntoa(from.sin_addr), out.n);
        free(out.b);
    }
}

/* ----------------------------------------------------------------- main - */

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(ONVIF_HTTP_PORT);
    sa.sin_addr.s_addr = INADDR_ANY;
    if (bind(ls, (struct sockaddr *)&sa, sizeof(sa)) < 0) { perror("bind :80"); return 1; }
    listen(ls, 16);
    fprintf(stderr, "onvifd listening http :%d\n", ONVIF_HTTP_PORT);

    if (fork() == 0) { discovery_loop(); _exit(0); }

    for (;;) {
        int fd = accept(ls, NULL, NULL);
        if (fd < 0) { usleep(10000); continue; }
        if (fork() == 0) {
            close(ls);
            handle_http(fd);
            close(fd);
            _exit(0);
        }
        close(fd);
    }
    return 0;
}
