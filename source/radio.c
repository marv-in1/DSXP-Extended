#include "radio.h"

#include <stdio.h>
#include "filebrowser.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>

RadioStation g_radioStations[RADIO_MAX_STATIONS];
int  g_radioCount   = 0;
int  g_radioFocus   = 0;
int  g_radioScroll  = 0;
RadioState g_radioState = RADIO_IDLE;
char g_radioStatus[128] = "";
char g_radioSearch[64]  = "";

static struct StreamBuf *s_stream = NULL;
static int s_playingIdx = -1;
static char s_playingName[RADIO_NAME_LEN] = "";

/* ------------------------------------------------------------------ */
/* Minimal JSON extraction: the API returns an array of flat objects.   */
/* We only need a handful of string/number fields, so a full parser is  */
/* overkill - but the strings must be unescaped properly.             */
/* ------------------------------------------------------------------ */

static const char *json_find_key(const char *obj, const char *key)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(obj, pat);
    if (!p) return NULL;
    p += strlen(pat);
    while (*p == ' ' || *p == ':') p++;
    return p;
}

static bool json_get_string(const char *obj, const char *key,
                            char *out, size_t cap)
{
    const char *p = json_find_key(obj, key);
    if (!p || *p != '"') return false;
    p++;
    size_t n = 0;
    while (*p && *p != '"') {
        char c = *p;
        if (c == '\\' && p[1]) {
            p++;
            switch (*p) {
                case 'n': c = '\n'; break;
                case 't': c = '\t'; break;
                case 'r': c = '\r'; break;
                case 'u': {           /* \uXXXX - keep BMP as UTF-8, crude */
                    unsigned v = 0;
                    for (int i = 0; i < 4 && p[1]; i++) {
                        p++;
                        char h = *p;
                        v <<= 4;
                        if (h >= '0' && h <= '9') v |= (unsigned)(h - '0');
                        else if (h >= 'a' && h <= 'f') v |= (unsigned)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') v |= (unsigned)(h - 'A' + 10);
                    }
                    if (v < 0x80) c = (char)v;
                    else if (v < 0x800 && n + 1 < cap) {
                        out[n++] = (char)(0xC0 | (v >> 6));
                        c = (char)(0x80 | (v & 0x3F));
                    } else if (n + 2 < cap) {
                        out[n++] = (char)(0xE0 | (v >> 12));
                        out[n++] = (char)(0x80 | ((v >> 6) & 0x3F));
                        c = (char)(0x80 | (v & 0x3F));
                    } else c = '?';
                    p++;
                    continue;
                }
                default: c = *p; break;
            }
        }
        if (n + 1 < cap) out[n++] = c;
        p++;
    }
    out[n] = '\0';
    return true;
}

static int json_get_int(const char *obj, const char *key)
{
    const char *p = json_find_key(obj, key);
    if (!p) return 0;
    return atoi(p);
}

/* ------------------------------------------------------------------ */

static void url_encode(const char *in, char *out, size_t cap)
{
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && n + 3 < cap; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
            (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.')
            out[n++] = (char)*p;
        else
            n += (size_t)snprintf(out + n, cap - n, "%%%02X", *p);
    }
    out[n] = '\0';
}

/* Parses the API's JSON array of station objects into g_radioStations.
 * Pure string work - host-tested (tools/hosttest/test_radio_json.c). */
int Radio_ParseJson(const char *json)
{
    int count = 0;
    const char *p = json;
    while (*p && count < RADIO_MAX_STATIONS) {
        const char *ob = strchr(p, '{');
        if (!ob) break;
        const char *cb = strchr(ob, '}');
        if (!cb) break;

        RadioStation *st = &g_radioStations[count];
        memset(st, 0, sizeof(*st));
        json_get_string(ob, "name",        st->name,    sizeof(st->name));
        json_get_string(ob, "country",     st->country, sizeof(st->country));
        json_get_string(ob, "codec",       st->codec,   sizeof(st->codec));
        json_get_string(ob, "url_resolved", st->url,    sizeof(st->url));
        json_get_string(ob, "stationuuid", st->uuid,    sizeof(st->uuid));
        st->bitrate = json_get_int(ob, "bitrate");

        /* Only plain-HTTP MP3 streams can play (no TLS on the DSi, and
         * only the MP3 decoder exists here). Mark the rest unplayable. */
        bool http = strncmp(st->url, "http://", 7) == 0;
        bool mp3  = strcasecmp(st->codec, "MP3") == 0;
        st->playable = http && mp3;

        if (st->name[0]) count++;
        p = cb + 1;
    }
    return count;
}

/* ---- user-added custom stations ---------------------------------- */

#define RADIO_CUSTOM_FILE "/dsxp_radio_custom.txt"

static RadioStation s_custom[RADIO_MAX_CUSTOM];
static int s_customCount = 0;

int Radio_CustomCount(void) { return s_customCount; }
const RadioStation *Radio_CustomAt(int i)
{
    return (i >= 0 && i < s_customCount) ? &s_custom[i] : NULL;
}

int Radio_RowToStation(int row)
{
    if (row <= 0) return -1;                       /* search */
    if (row == 1) return -2;                       /* add custom */
    int r = row - 2;
    if (r < s_customCount) return -3;              /* custom station */
    return r - s_customCount;                       /* API station */
}

#ifdef ARM9
static void Radio_LoadCustom(void)
{
    s_customCount = 0;
    FILE *f = fopen(RADIO_CUSTOM_FILE, "r");
    if (!f) return;
    char line[512];
    while (s_customCount < RADIO_MAX_CUSTOM && fgets(line, sizeof(line), f)) {
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = '\0';
        char *url = tab + 1;
        url[strcspn(url, "\r\n")] = '\0';
        char *name = line;
        if (!name[0] || strncmp(url, "http://", 7) != 0) continue;
        RadioStation *st = &s_custom[s_customCount++];
        memset(st, 0, sizeof(*st));
        snprintf(st->name, sizeof(st->name), "%s", name);
        snprintf(st->url, sizeof(st->url), "%s", url);
        snprintf(st->codec, sizeof(st->codec), "MP3");
        st->playable = true;   /* http; MP3 assumed - the decoder will tell */
    }
    fclose(f);
}

bool Radio_AddCustom(const char *name, const char *url)
{
    if (!name[0] || strncmp(url, "http://", 7) != 0) return false;
    if (s_customCount >= RADIO_MAX_CUSTOM) return false;
    RadioStation *st = &s_custom[s_customCount++];
    memset(st, 0, sizeof(*st));
    snprintf(st->name, sizeof(st->name), "%s", name);
    snprintf(st->url, sizeof(st->url), "%s", url);
    snprintf(st->codec, sizeof(st->codec), "MP3");
    st->playable = true;

    FILE *f = fopen(RADIO_CUSTOM_FILE, "a");
    if (f) {
        fprintf(f, "%s\t%s\n", name, url);
        fclose(f);
    }
    return true;
}
#endif /* ARM9 */

/* Fills a FileBrowser with the station list, so the radio view is drawn
 * and driven by the exact same list widget as the file manager. */
void Radio_FillBrowser(FileBrowser *fb)
{
    memset(fb, 0, sizeof(*fb));
    snprintf(fb->cwd, sizeof(fb->cwd), "radio:");
    fb->locked = true;      /* no "..", no climbing out */
    int n = 0;
    snprintf(fb->entries[n].name, sizeof(fb->entries[n].name), "Search stations...");
    fb->entries[n++].isDir = false;
    snprintf(fb->entries[n].name, sizeof(fb->entries[n].name), "Add custom station...");
    fb->entries[n++].isDir = false;
    for (int i = 0; i < s_customCount && n < FB_MAX_ENTRIES; i++) {
        snprintf(fb->entries[n].name, sizeof(fb->entries[n].name),
                 "%s  (custom)", s_custom[i].name);
        fb->entries[n++].isDir = false;
    }
    for (int i = 0; i < g_radioCount && n < FB_MAX_ENTRIES; i++) {
        const RadioStation *st = &g_radioStations[i];
        char tag[64];
        if (!st->playable && strncmp(st->url, "https", 5) == 0)
            snprintf(tag, sizeof(tag), "[https]");
        else if (!st->playable)
            snprintf(tag, sizeof(tag), "[%s]", st->codec[0] ? st->codec : "?");
        else
            snprintf(tag, sizeof(tag), "%s %d", st->codec, st->bitrate);
        snprintf(fb->entries[n].name, sizeof(fb->entries[n].name),
                 "%s  (%s%s)", st->name,
                 st->country[0] ? st->country : "?", tag);
        fb->entries[n++].isDir = false;
    }
    fb->count = n;
    if (fb->count == 0) {
        /* Nothing loaded (WiFi/API failure): show the status as the only
         * row, so the failure is visible in the list itself. */
        snprintf(fb->entries[0].name, sizeof(fb->entries[0].name), "%s",
                 g_radioStatus[0] ? g_radioStatus : "No stations - press Y to retry");
        fb->count = 1;
    }
    fb->selected = 0;
    fb->scrollTop = 0;
}

#ifdef ARM9
#include "net.h"
#include "decoder.h"
#include "player.h"

void Radio_Load(void)
{
#ifdef ARM9
    Radio_LoadCustom();
#endif
    g_radioState = RADIO_LOADING;
    snprintf(g_radioStatus, sizeof(g_radioStatus), "Contacting radio-browser.info...");

    if (!Net_IsUp() && !Net_Init()) {
        g_radioState = RADIO_ERROR;
        snprintf(g_radioStatus, sizeof(g_radioStatus),
                 "WiFi failed (assoc=%d) - DSi mode + internet settings?",
                 Net_LastAssocStatus());
        return;
    }

    char path[512];
    if (g_radioSearch[0]) {
        char q[128];
        url_encode(g_radioSearch, q, sizeof(q));
        snprintf(path, sizeof(path),
                 "/json/stations/search?name=%s&limit=%d&order=votes&reverse=true&hidebroken=true",
                 q, RADIO_MAX_STATIONS);
    } else {
        snprintf(path, sizeof(path),
                 "/json/stations/topvote?limit=%d&hidebroken=true", RADIO_MAX_STATIONS);
    }

    size_t len = 0;
    char *json = Net_HttpGet("de1.api.radio-browser.info", path, &len);
    if (!json) {
        /* try one mirror before giving up */
        json = Net_HttpGet("nl1.api.radio-browser.info", path, &len);
    }
    if (!json) {
        g_radioState = RADIO_ERROR;
        snprintf(g_radioStatus, sizeof(g_radioStatus), "API request failed.");
        return;
    }

    g_radioCount = Radio_ParseJson(json);
    free(json);

    /* Most top-voted stations are https-only these days, which this app
     * cannot open (no TLS on the DSi). Sort playable (http+MP3) stations to
     * the top so the first rows are actually usable; stable, so the vote
     * order survives within each group. */
    for (int i = 1; i < g_radioCount; i++) {
        RadioStation key = g_radioStations[i];
        int j = i - 1;
        while (j >= 0 && g_radioStations[j].playable < key.playable) {
            g_radioStations[j + 1] = g_radioStations[j];
            j--;
        }
        g_radioStations[j + 1] = key;
    }

    g_radioFocus = 0;
    g_radioScroll = 0;
    g_radioState = RADIO_READY;
    snprintf(g_radioStatus, sizeof(g_radioStatus), "%d stations", g_radioCount);
}

/* Click counter, so the API's vote statistics count this play. Fire and
 * forget - a failed click must never interrupt playback. */
static void radio_click(const char *uuid)
{
    if (!uuid[0]) return;
    char path[128];
    snprintf(path, sizeof(path), "/json/click/%s", uuid);
    char *r = Net_HttpGet("de1.api.radio-browser.info", path, NULL);
    if (r) free(r);
}

bool Radio_Play(int idx)
{
    if (idx < 0 || idx >= g_radioCount) return false;
    return Radio_PlayStation(&g_radioStations[idx]);
}

bool Radio_PlayStation(const RadioStation *st)
{
    if (!st) return false;
    if (!st->playable) {
        snprintf(g_radioStatus, sizeof(g_radioStatus),
                 "Unsupported stream (%s, %s) - needs http + MP3.",
                 st->codec[0] ? st->codec : "?",
                 strncmp(st->url, "https", 5) == 0 ? "https" : "url");
        return false;
    }

    Radio_Stop();

    g_radioState = RADIO_LOADING;
    snprintf(g_radioStatus, sizeof(g_radioStatus), "Connecting: %s", st->name);

    s_stream = Stream_Open(st->url);
    if (!s_stream) {
        g_radioState = RADIO_ERROR;
        snprintf(g_radioStatus, sizeof(g_radioStatus), "Could not open stream URL.");
        return false;
    }

    if (!Decoder_OpenStream(s_stream)) {
        Stream_Close(s_stream);
        s_stream = NULL;
        g_radioState = RADIO_ERROR;
        snprintf(g_radioStatus, sizeof(g_radioStatus), "Decoder rejected the stream.");
        return false;
    }

    s_playingIdx = -1;   /* custom or API, not tracked by index here */
    snprintf(s_playingName, sizeof(s_playingName), "%s", st->name);
    g_radioState = RADIO_PLAYING;
    snprintf(g_radioStatus, sizeof(g_radioStatus), "Playing: %s", st->name);

    radio_click(st->uuid);
    return true;
}

void Radio_Stop(void)
{
    if (s_stream) {
        Decoder_Close();
        Stream_Close(s_stream);
        s_stream = NULL;
    }
    s_playingIdx = -1;
    if (g_radioState == RADIO_PLAYING) g_radioState = RADIO_READY;
}

const char *Radio_CurrentName(void)
{
    return (g_radioState == RADIO_PLAYING && s_playingName[0]) ? s_playingName : NULL;
}
#endif /* ARM9 */
