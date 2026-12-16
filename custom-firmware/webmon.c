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

/* ------------------------------------------------------------------ utils */

static int read_text(const char *path, char *buf, int max)
{
    int fd = open(path, O_RDONLY);
    int n = 0;
    if (fd < 0) return -1;
    n = (int)read(fd, buf, max - 1);
    close(fd);
    if (n < 0) n = 0;
    buf[n] = 0;
    return n;
}

/* first line of a file, trimmed */
static int read_line(const char *path, char *buf, int max)
{
    if (read_text(path, buf, max) <= 0) { buf[0] = 0; return -1; }
    for (int i = 0; buf[i]; i++)
        if (buf[i] == '\n' || buf[i] == '\r') { buf[i] = 0; break; }
    return 0;
}

static void jesc(char *dst, const char *src, int max)
{
    int n = 0;
    for (; *src && n < max - 8; src++) {
        unsigned char c = (unsigned char)*src;
        if (c == '"' || c == '\\') { dst[n++] = '\\'; dst[n++] = (char)c; }
        else if (c == '\n') { dst[n++] = '\\'; dst[n++] = 'n'; }
        else if (c == '\t') { dst[n++] = '\\'; dst[n++] = 't'; }
        else if (c < 0x20) { n += snprintf(dst + n, 7, "\\u%04x", c); }
        else dst[n++] = (char)c;
    }
    dst[n] = 0;
}

/* key="value" from a file of "key=value" lines; returns 0 on success */
static int kv_get(const char *path, const char *key, char *out, int max)
{
    char line[256];
    FILE *f = fopen(path, "r");
    size_t klen = strlen(key);
    if (!f) return -1;
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, key, klen) != 0) continue;
        p += klen;
        if (*p != '=') continue;
        p++;
        while (*p == ' ' || *p == '\t') p++;
        int n = 0;
        while (*p && *p != '\n' && *p != '\r' && n < max - 1) out[n++] = *p++;
        out[n] = 0;
        fclose(f);
        return 0;
    }
    fclose(f);
    return -1;
}

static double uptime_sec(void)
{
    char b[64];
    if (read_line("/proc/uptime", b, sizeof(b)) < 0) return 0;
    return atof(b);
}

static void fmt_uptime(double s, char *out, int max)
{
    int d = (int)(s / 86400), h = (int)((s / 3600) - d * 24);
    int m = (int)((s / 60) - d * 1440 - h * 60);
    int sec = (int)s % 60;
    if (d) snprintf(out, max, "%dd %02dh %02dm", d, h, m);
    else if (h) snprintf(out, max, "%dh %02dm %02ds", h, m, sec);
    else snprintf(out, max, "%dm %02ds", m, sec);
}

static long mem_kb(const char *key)
{
    char line[256];
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, strlen(key)) == 0) {
            long v = 0;
            if (sscanf(line + strlen(key), ": %ld", &v) == 1) { fclose(f); return v; }
        }
    }
    fclose(f);
    return 0;
}

static int if_ip(const char *name, char *ip, int max)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq ifr;
    struct sockaddr_in *sin;
    if (fd < 0) return -1;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, IFNAMSIZ, "%s", name);
    if (ioctl(fd, SIOCGIFADDR, &ifr) != 0) { close(fd); ip[0] = 0; return -1; }
    sin = (struct sockaddr_in *)&ifr.ifr_addr;
    snprintf(ip, max, "%s", inet_ntoa(sin->sin_addr));
    close(fd);
    return 0;
}

static int if_mask(const char *name, char *mask, int max)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq ifr;
    struct sockaddr_in *sin;
    if (fd < 0) return -1;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, IFNAMSIZ, "%s", name);
    if (ioctl(fd, SIOCGIFNETMASK, &ifr) != 0) { close(fd); mask[0] = 0; return -1; }
    sin = (struct sockaddr_in *)&ifr.ifr_netmask;
    snprintf(mask, max, "%s", inet_ntoa(sin->sin_addr));
    close(fd);
    return 0;
}

static void if_counters(const char *name, unsigned long long *rx, unsigned long long *tx)
{
    FILE *f = fopen("/proc/net/dev", "r");
    char line[512];
    *rx = *tx = 0;
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        char *p = strchr(line, ':');
        if (!p) continue;
        *p = 0;
        char *n = line;
        while (*n == ' ') n++;
        if (strcmp(n, name) != 0) continue;
        unsigned long long v[16];
        int c = 0;
        char *q = p + 1;
        while (c < 16) {
            while (*q == ' ' || *q == '\t') q++;
            if (!*q || *q == '\n') break;
            v[c++] = strtoull(q, &q, 10);
        }
        if (c >= 9) { *rx = v[0]; *tx = v[8]; }
        break;
    }
    fclose(f);
}

/* gateway from /proc/net/route (destination 00000000) */
static int default_gw(char *out, int max)
{
    FILE *f = fopen("/proc/net/route", "r");
    char line[256];
    out[0] = 0;
    if (!f) return -1;
    fgets(line, sizeof(line), f); /* header */
    while (fgets(line, sizeof(line), f)) {
        char iface[32];
        unsigned long dest, gw;
        if (sscanf(line, "%31s %lx %lx", iface, &dest, &gw) == 3 && dest == 0) {
            struct in_addr a;
            a.s_addr = gw;
            snprintf(out, max, "%s", inet_ntoa(a));
            fclose(f);
            return 0;
        }
    }
    fclose(f);
    return -1;
}

static int sd_usage(unsigned long long *total, unsigned long long *freeb, int *mounted)
{
    struct statvfs st;
    *mounted = 0;
    *total = *freeb = 0;
    if (statvfs("/tmp/sdcard", &st) != 0) return -1;
    if (st.f_blocks == 0) return -1;
    *mounted = 1;
    *total = (unsigned long long)st.f_blocks * st.f_frsize;
    *freeb = (unsigned long long)st.f_bavail * st.f_frsize;
    return 0;
}

static int count_procs(char *names, int max)
{
    /* BusyBox ps has no -o option, so tally /proc/[pid]/comm directly. */
    struct { char name[32]; int n; } tally[128];
    int nt = 0, n = 0;
    DIR *d;
    struct dirent *e;
    names[0] = 0;
    d = opendir("/proc");
    if (!d) return 0;
    while ((e = readdir(d)) != NULL) {
        char path[64], comm[32];
        int i;
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
        if (read_line(path, comm, sizeof(comm)) != 0 || !comm[0]) continue;
        for (i = 0; i < nt; i++) if (strcmp(tally[i].name, comm) == 0) break;
        if (i == nt) {
            if (nt >= 128) continue;
            snprintf(tally[nt].name, sizeof(tally[nt].name), "%s", comm);
            tally[nt].n = 1;
            nt++;
        } else {
            tally[i].n++;
        }
    }
    closedir(d);
    for (int i = 0; i < nt; i++) {
        int best = i;
        for (int j = i + 1; j < nt; j++) if (tally[j].n > tally[best].n) best = j;
        if (best != i) {
            char name[32]; int c = tally[i].n;
            snprintf(name, sizeof(name), "%s", tally[i].name);
            snprintf(tally[i].name, sizeof(tally[i].name), "%s", tally[best].name);
            tally[i].n = tally[best].n;
            snprintf(tally[best].name, sizeof(tally[best].name), "%s", name);
            tally[best].n = c;
        }
    }
    for (int i = 0; i < nt && n < max - 1; i++) {
        int r = snprintf(names + n, max - n, "%s x%d, ", tally[i].name, tally[i].n);
        if (r < 0) break;
        n += r < max - n ? r : max - n - 1;
    }
    while (n > 0 && (names[n - 1] == ' ' || names[n - 1] == ',')) names[--n] = 0;
    return n;
}

/* --------------------------------------------------------------- HTML ---- */

static const char *PAGE =
"<!doctype html><html><head><meta charset=utf-8>"
"<meta name=viewport content='width=device-width,initial-scale=1'>"
"<title>BCR2 camera</title><style>"
":root{color-scheme:dark}body{font:14px/1.45 system-ui,sans-serif;margin:0;background:#0d1117;color:#c9d1d9}"
"header{padding:14px 18px;background:#161b22;border-bottom:1px solid #30363d}"
"h1{margin:0;font-size:17px;font-weight:600}h1 span{color:#8b949e;font-weight:400;font-size:13px}"
".wrap{display:grid;grid-template-columns:repeat(auto-fit,minmax(280px,1fr));gap:14px;padding:16px;max-width:1400px;margin:0 auto}"
".card{background:#161b22;border:1px solid #30363d;border-radius:10px;padding:14px}"
".card h2{margin:0 0 10px;font-size:12px;letter-spacing:.09em;text-transform:uppercase;color:#8b949e}"
".row{display:flex;justify-content:space-between;gap:12px;padding:3px 0;border-bottom:1px dashed #21262d}"
".row:last-child{border:0}.k{color:#8b949e}.v{font-variant-numeric:tabular-nums;text-align:right;word-break:break-all}"
".big{font-size:26px;font-weight:600;color:#e6edf3}"
".bar{height:7px;background:#21262d;border-radius:4px;overflow:hidden;margin-top:8px}"
".bar>i{display:block;height:100%;background:linear-gradient(90deg,#2ea043,#3fb950)}"
".bar.warn>i{background:linear-gradient(90deg,#bb8009,#e3b341)}"
".bar.bad>i{background:linear-gradient(90deg,#da3633,#f85149)}"
"pre{margin:0;white-space:pre-wrap;font:12px/1.4 ui-monospace,monospace;color:#adbac7;max-height:180px;overflow:auto}"
"video{width:100%;border-radius:8px;background:#000;aspect-ratio:16/9}"
"a{color:#58a6ff;text-decoration:none}.pill{display:inline-block;padding:2px 8px;border-radius:999px;background:#1f6feb33;color:#58a6ff;font-size:12px}"
".ok{color:#3fb950}.err{color:#f85149}"
"</style></head><body>"
"<header><h1>BCR2 V10 camera <span id=up></span></h1></header>"
"<div class=wrap>"
"<div class=card style='grid-column:1/-1'><h2>Live video (sub-stream)</h2>"
"<video id=v muted autoplay playsinline controls></video>"
"<div class=row><span class=k>mode</span><span class=v id=vmode>starting…</span></div>"
"<div class=row><span class=k>camera</span><span class=v>"
"<button onclick=\"window.open('/snapshot.jpg')\">Snapshot</button> "
"<button onclick=\"fetch('/api/ir?mode=day')\">IR Day</button> "
"<button onclick=\"fetch('/api/ir?mode=night')\">IR Night</button> "
"<button onclick=\"fetch('/api/ir?mode=wl')\">IR White-Light</button></span></div>"
"</div>"
"<div class=card><h2>Battery</h2><div class=big id=batpct>–</div>"
"<div class=bar id=barbar><i id=barfill style='width:0'></i></div>"
"<div id=batrows></div></div>"
"<div class=card><h2>Network</h2><div id=netrows></div></div>"
"<div class=card><h2>System</h2><div id=sysrows></div></div>"
"<div class=card><h2>Storage</h2><div id=storows></div></div>"
"<div class=card><h2>Heartbeat / MCU</h2><div id=heartrows></div></div>"
"<div class=card><h2>Processes</h2><pre id=procs></pre></div>"
"</div>"
"<script>"
"const $=id=>document.getElementById(id);"
"function rows(el,obj){el.innerHTML=Object.entries(obj).map(([k,v])=>"
"`<div class=row><span class=k>${k}</span><span class='v ${v==='yes'?'ok':v==='no'?'err':''}'>${v}</span></div>`).join('')}"
"async function tick(){try{const r=await fetch('/api/status');const d=await r.json();if(d.video&&d.video.codec)window.__codec=d.video.codec;"
"$('up').textContent='up '+d.system.uptime_human;"
"const b=d.battery||{},p=(b.percent_est==null||b.percent_est<0)?null:b.percent_est;"
"$('batpct').textContent=(p==null?'–':p+'%')+'  '+(b.state_name||'');"
"$('barfill').style.width=(p==null?0:p)+'%';"
"$('barbar').className='bar '+((p!=null&&p<15)?'bad':(p!=null&&p<35)?'warn':'');"
"rows($('batrows'),{'voltage':b.voltage_mv? (b.voltage_mv/1000).toFixed(3)+' V':'–',"
"'current':b.current_ma!=null?b.current_ma+' mA':'–','state':b.state_name||'–',"
"'raw MCU field':(b.raw_field===null?'–':b.raw_field),'rssi':b.rssi!=null?b.rssi+' dBm':'–',"
"'boot reason':b.boot_reason||'–','PIR temp ADC':b.pir_temp_adc!=null?b.pir_temp_adc+' (raw; MCU sends 0)':'–'});"
"rows($('netrows'),d.network);rows($('sysrows'),d.system);"
"rows($('storows'),d.storage);"
"rows($('heartrows'),Object.assign({},d.heartbeat,d.ai?{'AI objects':d.ai.count>0&&d.ai.age_s>=0&&d.ai.age_s<15?d.ai.count+' (types '+d.ai.types+') · seen '+Math.round(d.ai.age_s)+'s ago':'none'+(d.ai.age_s>=15?' (last '+Math.round(d.ai.age_s)+'s ago)':'')}:{}));"
"$('procs').textContent=d.processes;"
"}catch(e){$('up').textContent='offline'}}"
"setInterval(tick,2000);tick();"
"/* MSE live video */"
"let sb,base=0;async function video(){try{"
"const mi=await fetch('/init.mp4').then(r=>r.arrayBuffer());"
"if(!window.MediaSource){$('vmode').textContent='browser lacks MediaSource';return}"
"const ms=new MediaSource();$('v').src=URL.createObjectURL(ms);"
"ms.addEventListener('sourceopen',async()=>{"
"let codec=window.__codec||'';if(!codec){try{const sd=await fetch('/api/status').then(r=>r.json());codec=(sd.video&&sd.video.codec)||'';}catch(e){}}"
"codec='video/mp4; codecs=\"'+(codec||'avc1.641028')+'\"';"
"if(!MediaSource.isTypeSupported(codec)){$('vmode').textContent='codec unsupported: '+codec;return}"
"sb=ms.addSourceBuffer(codec);"
"let lastTrim=0;setInterval(()=>{if(sb.updating)return;try{const v=$('v');if(v.seeking||!sb.buffered.length)return;"
"const end=sb.buffered.end(sb.buffered.length-1),lat=end-v.currentTime;"
"if(lat>3&&performance.now()-lastTrim>4000){lastTrim=performance.now();v.currentTime=Math.max(0,end-1.5);}"
"if(v.currentTime>45)sb.remove(0,v.currentTime-30);}catch(e){}},1000);"
"const app=async b=>{if(sb.updating)await new Promise(r=>sb.addEventListener('updateend',r,{once:true}));"
"try{sb.appendBuffer(b)}catch(e){$('vmode').textContent='append error: '+e.message;throw e}};"
"await app(mi);"
"const res=await fetch('/stream.mp4');const rd=res.body.getReader();"
"let buf=new Uint8Array(0);"
"for(;;){const {value,done}=await rd.read();if(done)break;"
"const nb=new Uint8Array(buf.length+value.length);nb.set(buf);nb.set(value,buf.length);buf=nb;"
"while(buf.length>=4){const len=((buf[0]<<24)|(buf[1]<<16)|(buf[2]<<8)|buf[3])>>>0;"
"if(buf.length<4+len)break;const frag=buf.slice(4,4+len);buf=buf.slice(4+len);"
"await app(frag);$('vmode').textContent='streaming';}"
"}});"
"}catch(e){$('vmode').textContent='video error: '+e.message}}"
"video();"
"</script></body></html>";

/* ------------------------------------------------------- status JSON ----- */

static int json_status(char *o, int max)
{
    char tmp[512], esc[600], esc2[600], escm[600];
    double up = uptime_sec();
    char uph[64];
    fmt_uptime(up, uph, sizeof(uph));
    int n = 0;
    n += snprintf(o + n, max - n, "{\"system\":{");
    {
        char load[64] = "0", kern[128] = "", model[128] = "";
        read_line("/proc/loadavg", load, sizeof(load));
        char v[128];
        if (read_line("/proc/version", v, sizeof(v)) == 0) {
            char *p = strstr(v, "Linux version ");
            snprintf(kern, sizeof(kern), "%s", p ? p + 14 : v);
            char *sp = strchr(kern, ' ');
            if (sp) *sp = 0;
        }
        if (read_text("/proc/device-tree/model", tmp, sizeof(tmp)) > 0) {
            for (int i = 0; tmp[i]; i++) if (tmp[i] == 0) { tmp[i] = 0; break; }
        } else tmp[0] = 0;
        snprintf(model, sizeof(model), "%s", tmp);
        jesc(esc, kern, sizeof(esc));
        if (!model[0]) snprintf(model, sizeof(model), "BCR2 V10 / RV1103B");
        jesc(escm, model, sizeof(escm));
        snprintf(o + n, max - n,
                 "\"uptime_human\":\"%s\",\"uptime_sec\":%.0f,\"load\":\"%s\","
                 "\"kernel\":\"%s\",\"model\":\"%s\",",
                 uph, up, load, esc, escm);
        n = (int)strlen(o);
        char cf[64] = "";
        if (read_line("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", cf, sizeof(cf)) == 0) {
            long khz = atol(cf);
            snprintf(o + n, max - n, "\"cpu_mhz\":%ld,", khz / 1000);
            n = (int)strlen(o);
        }
        char tz[64] = "";
        if (read_line("/sys/class/thermal/thermal_zone0/temp", tz, sizeof(tz)) == 0) {
            double t = atof(tz) / 1000.0;
            snprintf(o + n, max - n, "\"temp_c\":%.1f,", t);
            n = (int)strlen(o);
        }
        long mt = mem_kb("MemTotal"), ma = mem_kb("MemAvailable");
        snprintf(o + n, max - n,
                 "\"mem_total_mb\":%ld,\"mem_used_mb\":%ld,\"mem_avail_mb\":%ld,"
                 "\"heartbeat_proc\":\"%s\",",
                 mt / 1024, (mt - ma) / 1024, ma / 1024,
                 access("/tmp/heart.log", R_OK) == 0 ? "running" : "no log");
        n = (int)strlen(o);
        struct utsname un;
        if (uname(&un) == 0)
            snprintf(o + n, max - n, "\"hostname\":\"%s\"},", un.nodename);
        else snprintf(o + n, max - n, "\"hostname\":\"\"},");
        n = (int)strlen(o);
    }

    /* battery */
    {
        char st[32] = "", vb[32] = "", cu[32] = "", rs[32] = "", raw[32] = "";
        const char *sname = "unknown";
        int state = -1, vbat = 0, curr = 0, rssi = 0, rawi = 0, have = 0;
        if (kv_get("/tmp/bat.txt", "state", st, sizeof(st)) == 0) {
            /* /tmp/bat.txt holds the MCU's raw wifi_state bitfield. Stock
             * app_boot (FUN_00039d50) computes the displayed state from
             * bits 0..2: default 1=use; bit1=0,bit0=1 -> 2=charging;
             * bit1=1,bit0=0 -> 3=charged; bit1=1,bit0=1,bit2=0 -> 1=use. */
            int rawstate = atoi(st);
            int b0 = rawstate & 1, b1 = (rawstate >> 1) & 1, b2 = (rawstate >> 2) & 1;
            have = 1;
            state = 1;
            if (!b1 && b0) state = 2;
            else if (b1 && !b0) state = 3;
            else if (b1 && b0 && !b2) state = 1;
            sname = state == 1 ? "discharging" : state == 2 ? "charging" :
                    "charged / external power";
        }
        if (kv_get("/tmp/bat.txt", "vbat_mv", vb, sizeof(vb)) == 0) vbat = atoi(vb);
        if (kv_get("/tmp/bat.txt", "curr", cu, sizeof(cu)) == 0) curr = atoi(cu);
        if (kv_get("/tmp/bat.txt", "rssi", rs, sizeof(rs)) == 0) rssi = atoi(rs);
        if (kv_get("/tmp/bat.txt", "bat_raw", raw, sizeof(raw)) == 0) rawi = atoi(raw);
        int temp_adc = -9999, boot_code = -1;
        const char *boot_name = "?";
        {
            char tb[32] = "";
            if (kv_get("/tmp/bat.txt", "pir_temp_adc", tb, sizeof(tb)) == 0) temp_adc = atoi(tb);
            tb[0] = 0;
            if (kv_get("/tmp/bat.txt", "boot", tb, sizeof(tb)) == 0) {
                boot_code = atoi(tb);
                boot_name = boot_code == 0x00 ? "poweron" : boot_code == 0x01 ? "poweroff" : boot_code == 0x02 ? "poweron" :
                            boot_code == 0x06 ? "reset" : boot_code == 0x21 ? "wifi" :
                            boot_code == 0x81 ? "pir" : boot_code == 0x85 ? "ring" : "?";
            }
        }
        /* Voltage-as-percentage estimate: the MCU sends no %, so map the
         * normal 1S Li-ion range linearly: 2.70 V = 0%, 4.20 V = 100%. */
        int pct = -1;
        if (vbat > 0) {
            pct = (vbat - 2700) * 100 / 1500;
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
        }
        n += snprintf(o + n, max - n,
            "\"battery\":{\"have_data\":%s,\"percent_est\":%d,\"voltage_mv\":%d,"
            "\"current_ma\":%d,\"state\":%d,\"state_name\":\"%s\",\"rssi\":%d,"
            "\"raw_field\":%d,\"pir_temp_adc\":%d,\"boot_code\":%d,\"boot_reason\":\"%s\"},",
            have ? "true" : "false", pct, vbat, curr, state, sname, rssi, rawi,
            temp_adc, boot_code, boot_name);
        n = (int)strlen(o);
    }

    /* network */
    {
        char ip[64] = "", mask[64] = "", gw[64] = "", ssid[64] = "", dns[128] = "";
        unsigned long long rx = 0, tx = 0;
        if_ip("iot0", ip, sizeof(ip));
        if_mask("iot0", mask, sizeof(mask));
        default_gw(gw, sizeof(gw));
        if_counters("iot0", &rx, &tx);
        /* configured SSID lives at offset 1025 of the param partition */
        {
            int fd = open("/dev/mtd5", O_RDONLY);
            if (fd >= 0) {
                if (lseek(fd, 1025, SEEK_SET) == 1025) {
                    int r = (int)read(fd, ssid, sizeof(ssid) - 1);
                    if (r > 0) { ssid[r] = 0; for (int i = 0; i < r; i++) if (!ssid[i]) break; }
                    else ssid[0] = 0;
                }
                close(fd);
            }
        }
        read_line("/tmp/resolv.conf", dns, sizeof(dns));
        {
            char *p = strstr(dns, "nameserver ");
            if (p) { char *q = p + 11; int i = 0; while (*q && *q != ' ' && *q != '\n' && i < 63) dns[i++] = *q++; dns[i] = 0; }
            else dns[0] = 0;
        }
        jesc(esc, ssid, sizeof(esc));
        n += snprintf(o + n, max - n,
            "\"network\":{\"interface\":\"iot0\",\"ip\":\"%s\",\"mask\":\"%s\",\"gateway\":\"%s\","
            "\"dns\":\"%s\",\"ssid\":\"%s\",\"rx_bytes\":%llu,\"tx_bytes\":%llu},",
            ip, mask, gw, dns, esc, rx, tx);
        n = (int)strlen(o);
    }

    /* storage */
    {
        unsigned long long tot = 0, fre = 0;
        int mounted = 0;
        sd_usage(&tot, &fre, &mounted);
        unsigned long long used = tot > fre ? tot - fre : 0;
        n += snprintf(o + n, max - n,
            "\"storage\":{\"sd_mounted\":\"%s\",\"sd_total_mb\":%llu,\"sd_used_mb\":%llu,"
            "\"sd_free_mb\":%llu,\"sd_used_pct\":%d,",
            mounted ? "yes" : "no", tot >> 20, used >> 20, fre >> 20,
            tot ? (int)(used * 100 / tot) : 0);
        n = (int)strlen(o);
        /* roots: rootfs + userdata are read-only squashfs/erofs */
        struct statvfs st;
        if (statvfs("/", &st) == 0)
            n += snprintf(o + n, max - n, "\"root_total_mb\":%llu,\"root_free_mb\":%llu,",
                          ((unsigned long long)st.f_blocks * st.f_frsize) >> 20,
                          ((unsigned long long)st.f_bavail * st.f_frsize) >> 20);
        n = (int)strlen(o);
        char mtd[1024] = "";
        read_text("/proc/mtd", mtd, sizeof(mtd));
        int parts = 0;
        for (char *p = mtd; *p; p++) if (*p == ':') parts++;
        snprintf(o + n, max - n, "\"flash_partitions\":%d},", parts);
        n = (int)strlen(o);
    }

    /* heartbeat / mcu */
    {
        char tail[900], esc3[1100], src[64] = "unknown";
        int iter = -1, ev22 = -1;
        tail[0] = 0;
        {
            /* last ~40 lines of the heartbeat log */
            FILE *f = fopen("/tmp/heart.log", "r");
            if (f) {
                char line[256];
                char ring[40][256];
                int cnt = 0;
                while (fgets(line, sizeof(line), f)) {
                    snprintf(ring[cnt % 40], sizeof(ring[0]), "%s", line);
                    cnt++;
                    if (strstr(line, "src=sdcard")) snprintf(src, sizeof(src), "sdcard wifi.conf");
                    else if (strstr(line, "src=mtd5")) snprintf(src, sizeof(src), "param partition");
                    if (strstr(line, "iter ")) iter = atoi(strstr(line, "iter ") + 5);
                    if (strstr(line, "heart up:")) {
                        char *p = strstr(line, "ev22=");
                        if (p) ev22 = atoi(p + 5);
                    }
                }
                fclose(f);
                int start = cnt > 40 ? cnt - 40 : 0;
                int m = 0;
                for (int i = start; i < cnt && m < (int)sizeof(tail) - 200; i++)
                    m += snprintf(tail + m, sizeof(tail) - m, "%s", ring[i % 40]);
            }
        }
        jesc(esc3, tail, sizeof(esc3));
        jesc(esc2, src, sizeof(esc2));
        n += snprintf(o + n, max - n,
            "\"heartbeat\":{\"credential_source\":\"%s\",\"heartbeat_loops\":%d,"
            "\"mcu_status_events\":%d,\"log_tail\":\"%s\"},",
            esc2, iter, ev22, esc3);
        n = (int)strlen(o);
    }

    /* AI detection (written by rtspd from app_media's 182B msgs) */
    {
        char ai[512] = "";
        double ts = 0;
        int cnt = 0;
        char types[64] = "";
        if (read_text("/tmp/ai_last.txt", ai, sizeof(ai)) >= 0) {
            const char *p = strstr(ai, "ts=");
            if (p) ts = atof(p + 3);
            p = strstr(ai, "count=");
            if (p) cnt = atoi(p + 6);
            const char *r = ai;
            int tn = 0;
            while ((r = strstr(r, "rec=")) != NULL && tn < (int)sizeof(types) - 8) {
                int t = atoi(r + 4);
                tn += snprintf(types + tn, sizeof(types) - tn, "%s%d", tn ? "," : "", t);
                r += 4;
            }
        }
        double age = ts > 0 ? uptime_sec() - ts : -1;
        if (age < 0) age = -1;
        n += snprintf(o + n, max - n,
            "\"ai\":{\"count\":%d,\"age_s\":%.1f,\"types\":\"%s\"},", cnt, age, types);
        n = (int)strlen(o);
    }

    /* codec string for the MSE player */
    {
        char codec[64] = "avc1.42E01E";
        read_text("/tmp/mp4codec.txt", codec, sizeof(codec));
        jesc(esc, codec, sizeof(esc));
        n += snprintf(o + n, max - n, "\"video\":{\"codec\":\"%s\",\"container\":\"fmp4/mse\"},", esc);
        n = (int)strlen(o);
    }

    /* processes */
    {
        char procs[1200], esc4[1400];
        count_procs(procs, sizeof(procs));
        jesc(esc4, procs, sizeof(esc4));
        n += snprintf(o + n, max - n, "\"processes\":\"%s\"}", esc4);
        n = (int)strlen(o);
    }
    return n;
}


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
static void init_watchdog(void)
{
    unsigned char sps[256], pps[256];
    int sps_len = 0, pps_len = 0;
    for (;;) {
        if (rtsp_get_params(sps, &sps_len, pps, &pps_len) == 0) {
            int w = 640, h = 360;
            char codec[64] = "avc1.42E01E";
            parse_sps(sps, sps_len, &w, &h, codec, sizeof(codec));
            Buf init = { 0 };
            build_init(&init, sps, sps_len, pps, pps_len, w, h);
            int f = open("/tmp/mp4init.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (f >= 0) { int wr = (int)write(f, init.b, init.n); (void)wr; close(f); }
            f = open("/tmp/mp4codec.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (f >= 0) { int wr = (int)write(f, codec, strlen(codec)); (void)wr; close(f); }
            fprintf(stderr, "wdt: init %dx%d %s sps=%d pps=%d\n", w, h, codec, sps_len, pps_len);
            free(init.b);
        } else {
            fprintf(stderr, "wdt: describe failed\n");
        }
        sleep(20);
    }
}

/* One HTTP client: RTSP session to /chn1, RTP depacketize, mux to fMP4. */
static void serve_stream(int fd)
{
    static const char hdr[] =
        "HTTP/1.1 200 OK\r\nContent-Type: video/mp4\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
    char req[384], resp[4096];
    unsigned char sps[256], pps[256];
    int sps_len = 0, pps_len = 0;
    unsigned char *au = malloc(512 << 10);   /* this box has ~23MB RAM */
    int au_len = 0;
    unsigned long long au_ts = 0, prev_ts = 0, base_ts = 0;  /* rebase RTP ts to 0 for MSE */
    unsigned long long prev_frag_ts = 0, prev_frag_dur = 0;
    int have_prev_frag = 0;
    unsigned seq = 1;
    int key_pending = 0, session = 0, started = 0;
    Buf frag = { 0 };

    if (rtsp_get_params(sps, &sps_len, pps, &pps_len) != 0) {
        fprintf(stderr, "stream: no params from rtspd\n");
        send_all(fd, hdr, (int)sizeof(hdr) - 1);
        return;
    }

    int in = tcp_connect_port(554);
    if (in < 0) { fprintf(stderr, "stream: rtsp connect failed\n"); return; }
    struct timeval tv = { 10, 0 };
    setsockopt(in, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    /* SETUP (interleaved TCP) */
    snprintf(req, sizeof(req),
             "SETUP rtsp://127.0.0.1:554/chn1 RTSP/1.0\r\nCSeq: 2\r\n"
             "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
    if (send_all(in, req, (int)strlen(req)) != 0) { close(in); return; }
    if (rtsp_read_response(in, resp, sizeof(resp)) < 0) { close(in); return; }
    {
        char *sp = strstr(resp, "Session:");
        if (sp) session = atoi(sp + 8);
    }
    if (session == 0) { fprintf(stderr, "stream: no session\n"); close(in); return; }

    snprintf(req, sizeof(req),
             "PLAY rtsp://127.0.0.1:554/chn1 RTSP/1.0\r\nCSeq: 3\r\n"
             "Session: %d\r\nRange: npt=0.000-\r\n\r\n", session);
    if (send_all(in, req, (int)strlen(req)) != 0) { close(in); return; }
    if (rtsp_read_response(in, resp, sizeof(resp)) < 0) { close(in); return; }

    send_all(fd, hdr, (int)sizeof(hdr) - 1);
    fprintf(stderr, "stream: session %d playing\n", session);

    {
    long pkt_n = 0, au_n = 0, ch0 = 0, other = 0, marker_n = 0;
    for (;;) {
        unsigned char h[4];
        if (readn_fd(in, h, 4) != 4) break;
        pkt_n++;
        if (h[0] != '$') {
            /* interleaved text response (keepalive etc): skip a line */
            char line[256];
            int n = readn_fd(in, line, 1);
            (void)n;
            continue;
        }
        int ch = h[1];
        int len = (h[2] << 8) | h[3];
        if (len <= 0 || len > 65535) break;
        unsigned char *pkt = malloc(len);
        if (readn_fd(in, pkt, len) != len) { free(pkt); break; }
        if (ch != 0) { other++; free(pkt); continue; }   /* 0 = video RTP, 1 = RTCP */
        ch0++;

        {
            int hlen = 12 + 4 * (pkt[0] & 0x0f);
            if (pkt[0] & 0x10) hlen += 4 + 4 * ((pkt[hlen + 2] << 8) | pkt[hlen + 3]);
            int marker = pkt[1] & 0x80;
            if (marker) marker_n++;
            unsigned long long ts = ((unsigned long long)pkt[4] << 24) | (pkt[5] << 16) |
                                    (pkt[6] << 8) | pkt[7];
            unsigned char *pl = pkt + hlen;
            int plen = len - hlen;
            if (plen > 0) {
                int nal = pl[0] & 0x1f;
                if (nal == 28 && plen > 2) {          /* FU-A */
                    int start = pl[1] & 0x80, end = pl[1] & 0x40;
                    int hdrbyte = (pl[0] & 0xe0) | (pl[1] & 0x1f);
                    int type = pl[1] & 0x1f;
                    if (start) {
                        au_len = 0;
                        /* reserve 4-byte length then NAL header */
                        au[4] = (unsigned char)hdrbyte;
                        au_len = 5;
                        au_ts = ts;
                        if (type == 5) key_pending = 1;
                    }
                    if (au_len > 0) {
                        int n = plen - 2;
                        if (au_len + n < (512 << 10)) {
                            memcpy(au + au_len, pl + 2, n);
                            au_len += n;
                        }
                    }
                    if (end && au_len > 5) {
                        int nlen = au_len - 4;
                        au[0] = (unsigned char)(nlen >> 24); au[1] = (unsigned char)(nlen >> 16);
                        au[2] = (unsigned char)(nlen >> 8);  au[3] = (unsigned char)nlen;
                        goto done_au;
                    }
                } else if (nal == 24 && plen > 2) {    /* STAP-A */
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
                } else {                               /* single NAL */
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
                        /* RTP timestamps start far from zero (observed first
                         * tfdt=40929030 @90kHz = 454.8s). MSE then buffers at
                         * 454s while the player sits at 0 -> endless spinner.
                         * Rebase this session so the first frame is at 0. */
                        if (!base_ts) base_ts = au_ts;
                        unsigned long long frag_ts = au_ts >= base_ts
                            ? au_ts - base_ts
                            : au_ts + (1ULL << 32) - base_ts;  /* 32-bit RTP wrap */
                        /* Compress timeline discontinuities (sender jumps to
                         * a keyframe after lagging, RTP resets): in segment
                         * mode a tfdt gap permanently inflates MSE latency.
                         * Keep the timeline continuous instead. */
                        if (have_prev_frag) {
                            unsigned long long expect = prev_frag_ts + prev_frag_dur;
                            if (frag_ts > expect + 9000 || frag_ts < prev_frag_ts)
                                frag_ts = expect;
                        }
                        prev_frag_ts = frag_ts; prev_frag_dur = dur; have_prev_frag = 1;
                        {
                            unsigned olen = 0;
                            build_fragment(&frag, au, au_len, dur, frag_ts, key_pending, seq++, &olen);
                            unsigned char pre[4] = { (unsigned char)(olen >> 24), (unsigned char)(olen >> 16),
                                                     (unsigned char)(olen >> 8), (unsigned char)olen };
                            if (send_all(fd, pre, 4) != 0 || send_all(fd, frag.b, (int)olen) != 0) {
                                free(pkt); goto out;
                            }
                            au_n++;
                            if (!started) { started = 1; fprintf(stderr, "stream: first fragment\n"); }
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
    fprintf(stderr, "stream: stats pkts=%ld ch0=%ld other=%ld marker=%ld aus=%ld\n",
            pkt_n, ch0, other, marker_n, au_n);
    }
    close(in);
    free(au); free(frag.b);
}

/* ------------------------------------------------------------- HTTP ----- */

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

static void send_headers(int fd, const char *status, const char *ctype, int len)
{
    char h[512];
    int n = snprintf(h, sizeof(h),
        "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %d\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\nAccess-Control-Allow-Origin: *\r\n\r\n",
        status, ctype, len);
    send_all(fd, h, n);
}

static void serve_static(int fd, const char *body, const char *ctype, const char *status)
{
    int len = (int)strlen(body);
    send_headers(fd, status, ctype, len);
    send_all(fd, body, len);
}

/* ---- app_media IPC over UDP 5002 (0x6868 chunk framing) ----
 * Message: u32 zero, u16 type=0x1000, u16 subtype, u32 arg0, u32 arg1,
 * then optional string/data at +16. Subtypes used here:
 *   6   (0x06) JPEG snapshot: arg string = output path
 *  0x17 (23)  IR mode: arg0 0=day, 1=night, 2=white-light
 */
static void put16(unsigned char *p, unsigned v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; }
static void put32(unsigned char *p, unsigned v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff; }

static int ipc_send(int subtype, unsigned a0, unsigned a1, const char *str)
{
    unsigned char msg[512];
    int mlen = 16;
    memset(msg, 0, sizeof(msg));
    put16(msg + 4, 0x1000);
    put16(msg + 6, (unsigned)subtype);
    put32(msg + 8, a0);
    put32(msg + 12, a1);
    if (str) {
        int sl = (int)strlen(str) + 1;
        if (16 + sl > (int)sizeof(msg)) return -1;
        memcpy(msg + 16, str, sl);
        mlen = 16 + sl;
    }
    unsigned char pkt[16 + 512];
    memset(pkt, 0, 16);
    put16(pkt, 0x6868);
    put32(pkt + 2, 1);            /* seq */
    put32(pkt + 6, (unsigned)mlen); /* total len */
    put16(pkt + 10, 1);           /* idx */
    put16(pkt + 12, 1);           /* cnt */
    put16(pkt + 14, (unsigned)mlen); /* plen */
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

static void serve_snapshot(int fd)
{
    static int ctr;
    char path[64];
    snprintf(path, sizeof(path), "/tmp/snap_%d_%d.jpg", (int)getpid(), ctr++);
    unlink(path);
    if (ipc_send(6, 0, 0, path) != 0) {
        serve_static(fd, "snapshot request failed\n", "text/plain", "503 Service Unavailable");
        return;
    }
    struct stat st;
    int ok = 0;
    for (int i = 0; i < 60; i++) {
        if (stat(path, &st) == 0 && st.st_size > 1000) { ok = 1; break; }
        usleep(50000);
    }
    if (!ok) {
        serve_static(fd, "snapshot timeout\n", "text/plain", "503 Service Unavailable");
        return;
    }
    usleep(100000); /* let the writer finish/flush */
    if (stat(path, &st) != 0) {
        serve_static(fd, "snapshot vanished\n", "text/plain", "503 Service Unavailable");
        return;
    }
    int f = open(path, O_RDONLY);
    if (f < 0) {
        serve_static(fd, "snapshot unreadable\n", "text/plain", "503 Service Unavailable");
        return;
    }
    char *b = malloc(st.st_size);
    int len = 0;
    while (len < (int)st.st_size) {
        int r = (int)read(f, b + len, (int)st.st_size - len);
        if (r <= 0) break;
        len += r;
    }
    close(f);
    unlink(path);
    send_headers(fd, "200 OK", "image/jpeg", len);
    send_all(fd, b, len);
    free(b);
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    signal(SIGCHLD, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    int port = 8080;
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    struct sockaddr_in sa;
    if (ls < 0) { perror("socket"); return 1; }
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr.s_addr = INADDR_ANY;
    if (bind(ls, (struct sockaddr *)&sa, sizeof(sa)) != 0) { perror("bind"); return 1; }
    listen(ls, 16);
    fprintf(stderr, "webmon listening on :%d\n", port);
    if (fork() == 0) { init_watchdog(); _exit(0); }

    for (;;) {
        int fd = accept(ls, NULL, NULL);
        if (fd < 0) { usleep(10000); continue; }
        pid_t p = fork();
        if (p != 0) { close(fd); continue; }
        /* child: handle one request */
        close(ls);
        struct timeval tv = { 5, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        char req[2048];
        int n = (int)read(fd, req, sizeof(req) - 1);
        if (n <= 0) { _exit(0); }
        req[n] = 0;
        char path[256] = "/";
        sscanf(req, "%*s %255s", path);
        if (strncmp(path, "/api/status", 11) == 0) {
            static char *buf;
            buf = malloc(65536);
            int len = json_status(buf, 65536);
            send_headers(fd, "200 OK", "application/json", len);
            send_all(fd, buf, len);
        } else if (strcmp(path, "/") == 0 || strncmp(path, "/index", 6) == 0) {
            serve_static(fd, PAGE, "text/html; charset=utf-8", "200 OK");
        } else if (strcmp(path, "/init.mp4") == 0) {
            struct stat st;
            if (stat("/tmp/mp4init.bin", &st) != 0) {
                serve_static(fd, "init not ready\n", "text/plain", "503 Service Unavailable");
            } else {
                char *b = malloc(st.st_size + 1);
                int len = read_text("/tmp/mp4init.bin", b, (int)st.st_size + 1);
                send_headers(fd, "200 OK", "video/mp4", len);
                send_all(fd, b, len);
                free(b);
            }
        } else if (strcmp(path, "/stream.mp4") == 0) {
            serve_stream(fd);
        } else if (strncmp(path, "/snapshot.jpg", 13) == 0) {
            serve_snapshot(fd);
        } else if (strncmp(path, "/api/ir", 7) == 0) {
            const char *m = strstr(path, "mode=");
            int mode = -1;
            const char *name = "?";
            if (m) {
                if (strstr(m, "night")) { mode = 1; name = "night"; }
                else if (strstr(m, "wl")) { mode = 2; name = "wl"; }
                else if (strstr(m, "day")) { mode = 0; name = "day"; }
            }
            if (mode < 0 || ipc_send(0x17, (unsigned)mode, 0, NULL) != 0) {
                serve_static(fd, "{\"error\":\"bad mode\"}\n", "application/json", "400 Bad Request");
            } else {
                char b[64];
                snprintf(b, sizeof(b), "{\"ir\":\"%s\"}\n", name);
                serve_static(fd, b, "application/json", "200 OK");
            }
        } else if (strcmp(path, "/bat.txt") == 0) {
            char b[256];
            if (read_text("/tmp/bat.txt", b, sizeof(b)) < 0) b[0] = 0;
            serve_static(fd, b, "text/plain; charset=utf-8", "200 OK");
        } else {
            serve_static(fd, "not found\n", "text/plain", "404 Not Found");
        }
        close(fd);
        _exit(0);
    }
    return 0;
}
