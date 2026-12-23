#include "net.h"

#ifdef ARM9

#include <nds.h>
#include <dswifi9.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <calico.h>

/* ------------------------------------------------------------------ */
/* WiFi                                                                */
/* ------------------------------------------------------------------ */

static bool s_netUp = false;
int Net_LastAssocStatus(void);
static int s_lastAssoc = -1;
int Net_LastAssocStatus(void) { return s_lastAssoc; }

bool Net_Init(void)
{
    if (s_netUp) return true;

    /* useFirmwareSettings=true: reads the WFC settings the user entered
     * in the DSi system settings (NAND), so nothing is configured here. */
    if (!Wifi_InitDefault(true)) return false;

    /* Some builds only read the WFC settings without starting the
     * association - kick it explicitly. */
    Wifi_AutoConnect();

    /* Wait for DHCP to finish. s_lastAssoc keeps the last status so the
     * UI can say *why* it failed (0 = never tried). */
    for (int i = 0; i < 300; i++) {          /* ~15 s */
        int st = Wifi_AssocStatus();
        s_lastAssoc = st;
        if (st == ASSOCSTATUS_ASSOCIATED) { s_netUp = true; return true; }
        if (st == ASSOCSTATUS_CANNOTCONNECT) break;
        swiWaitForVBlank();
        for (int j = 0; j < 2; j++) swiWaitForVBlank();
    }
    return false;
}

bool Net_IsUp(void) { return s_netUp; }

/* ------------------------------------------------------------------ */
/* Small socket helpers                                                */
/* ------------------------------------------------------------------ */

static int tcp_connect(const char *host, uint16_t port)
{
    struct hostent *he = gethostbyname(host);
    if (!he || he->h_addrtype != AF_INET || !he->h_addr_list[0]) return -1;

    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = htons(port);
    memcpy(&sa.sin_addr, he->h_addr_list[0], sizeof(sa.sin_addr));

    if (connect(s, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        closesocket(s);
        return -1;
    }
    return s;
}

/* Parses "http://host[:port]/path". Returns false for https (no TLS on
 * the DSi) and anything malformed. host/path are copied into caller
 * buffers. */
static bool parse_http_url(const char *url, char *host, size_t hostCap,
                           uint16_t *port, char *path, size_t pathCap)
{
    if (strncmp(url, "http://", 7) != 0) return false;
    const char *p = url + 7;
    const char *slash = strchr(p, '/');
    const char *colon = memchr(p, ':', slash ? (size_t)(slash - p) : strlen(p));

    size_t hlen = colon ? (size_t)(colon - p)
                        : (slash ? (size_t)(slash - p) : strlen(p));
    if (hlen == 0 || hlen >= hostCap) return false;
    memcpy(host, p, hlen);
    host[hlen] = '\0';

    *port = 80;
    if (colon) *port = (uint16_t)atoi(colon + 1);

    snprintf(path, pathCap, "%s", slash ? slash : "/");
    return true;
}

/* ------------------------------------------------------------------ */
/* One-shot HTTP GET                                                   */
/* ------------------------------------------------------------------ */

char *Net_HttpGet(const char *host, const char *path, size_t *outLen)
{
    if (!s_netUp && !Net_Init()) return NULL;

    int s = tcp_connect(host, 80);
    if (s < 0) return NULL;

    char req[1024];
    int rl = snprintf(req, sizeof(req),
                      "GET %s HTTP/1.0\r\n"
                      "Host: %s\r\n"
                      "User-Agent: DSXP/1.0 (Nintendo DSi homebrew)\r\n"
                      "Accept: */*\r\n"
                      "Connection: close\r\n"
                      "\r\n",
                      path, host);
    if (rl <= 0 || (size_t)rl >= sizeof(req)) { closesocket(s); return NULL; }
    if (send(s, req, (size_t)rl, 0) != rl) { closesocket(s); return NULL; }

    /* Read the whole response; split headers from body. The API answers
     * with Connection: close, so EOF marks the end. */
    size_t cap = 16384, len = 0;
    char *buf = malloc(cap);
    if (!buf) { closesocket(s); return NULL; }

    for (;;) {
        if (len + 4096 > cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) { free(buf); closesocket(s); return NULL; }
            buf = nb;
        }
        int n = recv(s, buf + len, cap - len - 1, 0);
        if (n <= 0) break;
        len += (size_t)n;
    }
    closesocket(s);
    buf[len] = '\0';

    /* Status line must be 2xx. */
    if (len < 12 || memcmp(buf, "HTTP/1.", 7) != 0) { free(buf); return NULL; }
    int code = atoi(buf + 9);
    if (code < 200 || code >= 300) { free(buf); return NULL; }

    /* Find end of headers. */
    char *body = strstr(buf, "\r\n\r\n");
    if (!body) { free(buf); return NULL; }
    body += 4;

    /* Chunked transfer encoding is not used by the radio-browser API, but
     * de-chunk defensively if present. */
    char *te = strstr(buf, "\r\nTransfer-Encoding: chunked");
    if (!te) te = strstr(buf, "\r\ntransfer-encoding: chunked");

    char *out = NULL;
    size_t outLenV = 0;
    if (te) {
        /* de-chunk */
        size_t wcap = len - (size_t)(body - buf) + 1;
        out = malloc(wcap);
        if (!out) { free(buf); return NULL; }
        char *r = body;
        char *w = out;
        for (;;) {
            long chunk = strtol(r, &r, 16);
            if (chunk <= 0) break;
            r += 2; /* CRLF */
            if ((size_t)(r - body + chunk) > len - (size_t)(body - buf)) break;
            memcpy(w, r, (size_t)chunk);
            w += chunk; r += chunk + 2;
        }
        outLenV = (size_t)(w - out);
    } else {
        outLenV = len - (size_t)(body - buf);
        out = malloc(outLenV + 1);
        if (!out) { free(buf); return NULL; }
        memcpy(out, body, outLenV);
    }
    out[outLenV] = '\0';
    free(buf);
    if (outLen) *outLen = outLenV;
    return out;
}

/* ------------------------------------------------------------------ */
/* Live stream ring buffer                                             */
/* ------------------------------------------------------------------ */

#define STREAM_RING (768 * 1024)     /* bytes; ~47s of 128kbps MP3 */
#define STREAM_POLL_US 5000

struct StreamBuf {
    uint8_t *ring;
    size_t   mask;            /* STREAM_RING - 1, power of two */
    long     base;            /* absolute position of ring[0] */
    long     len;             /* bytes buffered */
    bool     eof;
    bool     dead;            /* reader thread should exit */
    Thread   thread;
    bool     running;
    char     host[128];
    uint16_t port;
    char     path[512];
};

static int stream_reader(void *arg)
{
    StreamBuf *sb = (StreamBuf *)arg;
    for (;;) {
        if (sb->dead) break;
        int s = tcp_connect(sb->host, sb->port);
        if (s < 0) { sb->eof = true; break; }

        char req[640];
        int rl = snprintf(req, sizeof(req),
                          "GET %s HTTP/1.0\r\n"
                          "Host: %s\r\n"
                          "User-Agent: DSXP/1.0 (Nintendo DSi homebrew)\r\n"
                          "Icy-MetaData: 0\r\n"
                          "Accept: audio/*\r\n"
                          "Connection: close\r\n"
                          "\r\n",
                          sb->path, sb->host);
        if (rl <= 0 || (size_t)rl >= sizeof(req) ||
            send(s, req, (size_t)rl, 0) != rl) {
            closesocket(s);
            continue;   /* retry */
        }

        /* Skip response headers (ICY servers may answer "ICY 200 OK"). */
        size_t hdr = 0;
        bool hdrDone = false;
        while (!hdrDone && hdr < 8192) {
            char c;
            int n = recv(s, &c, 1, 0);
            if (n <= 0) { hdrDone = true; break; }
            hdr++;
            /* cheap CRLFCRLF detect */
            static thread_local char win[4];
            win[0] = win[1]; win[1] = win[2]; win[2] = win[3]; win[3] = c;
            if (hdr >= 4 && win[0] == '\r' && win[1] == '\n' &&
                win[2] == '\r' && win[3] == '\n') hdrDone = true;
        }

        /* Stream body into the ring. */
        for (;;) {
            if (sb->dead) break;
            size_t space = STREAM_RING - (size_t)sb->len;
            if (space == 0) { threadSleep(STREAM_POLL_US); continue; }
            size_t want = space > 4096 ? 4096 : space;
            size_t off = (size_t)((sb->base + sb->len) & sb->mask);
            int n = recv(s, sb->ring + off, want, 0);
            if (n <= 0) break;      /* server closed: treat as EOF */
            sb->len += n;
        }
        closesocket(s);
        sb->eof = true;   /* no auto-reconnect: a dead radio stream is dead */
        break;
    }
    sb->running = false;
    return 0;
}

static uint8_t s_streamRingMem[STREAM_RING] __attribute__((aligned(32)));
static uint8_t s_streamStack[32 * 1024] __attribute__((aligned(8)));
static Thread  s_streamThread;
static bool    s_streamThreadUsed = false;

StreamBuf *Stream_Open(const char *url)
{
    if (!s_netUp && !Net_Init()) return NULL;
    if (s_streamThreadUsed) return NULL;   /* one stream at a time */

    StreamBuf *sb = calloc(1, sizeof(StreamBuf));
    if (!sb) return NULL;
    sb->ring = s_streamRingMem;
    sb->mask = STREAM_RING - 1;

    if (!parse_http_url(url, sb->host, sizeof(sb->host), &sb->port, sb->path, sizeof(sb->path))) {
        free(sb);
        return NULL;
    }

    s_streamThreadUsed = true;
    sb->running = true;
    threadPrepare(&s_streamThread, stream_reader, sb,
                  s_streamStack + sizeof(s_streamStack), 0x30); /* low prio */
    threadStart(&s_streamThread);
    return sb;
}

void Stream_Close(StreamBuf *sb)
{
    if (!sb) return;
    sb->dead = true;
    /* give the reader a moment to notice, then free */
    for (int i = 0; i < 200 && sb->running; i++) threadSleep(1000);
    s_streamThreadUsed = false;
    free(sb);
}

size_t Stream_Read(StreamBuf *sb, uint8_t *dst, size_t n)
{
    size_t got = 0;
    while (got < n) {
        if (sb->len > 0) {
            size_t off = (size_t)(sb->base & sb->mask);
            size_t chunk = sb->len;
            if (chunk > n - got) chunk = n - got;
            /* ring may wrap */
            size_t first = STREAM_RING - off;
            if (first > chunk) first = chunk;
            memcpy(dst + got, sb->ring + off, first);
            if (chunk > first)
                memcpy(dst + got + first, sb->ring, chunk - first);
            sb->base += (long)chunk;
            sb->len  -= (long)chunk;
            got += chunk;
        } else if (sb->eof) {
            break;
        } else {
            threadSleep(STREAM_POLL_US);
        }
    }
    return got;
}

bool Stream_Seek(StreamBuf *sb, long pos, int whence)
{
    long target;
    switch (whence) {
        case SEEK_SET: target = pos; break;
        case SEEK_CUR: target = sb->base + pos; break;
        case SEEK_END: target = sb->base + sb->len + pos; break;
        default: return false;
    }
    /* only inside the buffered window [base, base+len] */
    if (target < sb->base || target > sb->base + sb->len) return false;
    sb->len  = sb->base + sb->len - target;   /* bytes left after the seek */
    sb->base = target;
    return true;
}

long Stream_Tell(StreamBuf *sb) { return sb->base; }
long Stream_Buffered(StreamBuf *sb) { return sb->len; }
bool Stream_Eof(StreamBuf *sb) { return sb->eof; }

#endif /* ARM9 */
