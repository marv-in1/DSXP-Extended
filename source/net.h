#ifndef DSXP_NET_H
#define DSXP_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Network layer for internet radio.
 *
 * DSi-only: on the DSi the WiFi hardware is reachable from the ARM9 in DSi
 * mode, so libnds' libdswifi9 works without an ARM7 wifi core (which is why
 * modern devkitPro ships no libdswifi7.a). WiFi credentials come from the
 * DSi firmware settings (DSi System Settings -> Internet), so the user
 * never types anything into this app.
 *
 * Plain HTTP only - the DSi has no TLS stack in homebrew. The
 * radio-browser.info API answers plain HTTP on its mirrors, and many
 * stream URLs are http:// too. HTTPS-only streams are reported as
 * unsupported (see docs/internetradio.md for the optional local proxy).
 */

/* Brings WiFi up using the DSi firmware settings and waits (up to ~15s)
 * for association + DHCP. Returns false on failure. Safe to call again
 * after a failure. */
bool Net_Init(void);
bool Net_IsUp(void);
/* Last Wifi_AssocStatus seen during Net_Init (-1 = init never ran). For
 * the radio status line. */
int  Net_LastAssocStatus(void);

/* One-shot HTTP GET (http:// only). host may include no port; port 80 is
 * assumed. path is the request target, e.g. "/json/stations/topvote?...".
 * Returns a malloc'd, NUL-terminated body (caller frees) and stores its
 * length in *outLen if non-NULL. NULL on any error. Follows no redirects. */
char *Net_HttpGet(const char *host, const char *path, size_t *outLen);

/* A live stream (ICY/MP3 over HTTP) read through a ring buffer that a
 * background thread keeps filled. */
typedef struct StreamBuf StreamBuf;

/* Opens url (http://host[:port]/path) and starts the reader thread.
 * NULL on connect/DNS/https failure. */
StreamBuf *Stream_Open(const char *url);
void       Stream_Close(StreamBuf *sb);

/* Blocking read of exactly n bytes unless the stream ends first.
 * Returns the number of bytes actually read (0 on EOF/error). */
size_t Stream_Read(StreamBuf *sb, uint8_t *dst, size_t n);

/* Seeking is only possible inside the buffered window. For a live stream
 * that means "back to where the ring still holds data". whence is
 * SEEK_SET/SEEK_CUR/SEEK_END (END = newest buffered byte). Returns false
 * if the target is not buffered. */
bool   Stream_Seek(StreamBuf *sb, long pos, int whence);
long   Stream_Tell(StreamBuf *sb);
long   Stream_Buffered(StreamBuf *sb);   /* bytes currently in the ring */
bool   Stream_Eof(StreamBuf *sb);      /* reader hit EOF / fatal error */

#endif
