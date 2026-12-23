#ifndef DSXP_RADIO_H
#define DSXP_RADIO_H

#include <stdbool.h>
#include <stddef.h>

#include "filebrowser.h"

/* Internet radio (radio-browser.info). Plain HTTP only - see net.h and
 * docs/internetradio.md. */

#define RADIO_MAX_STATIONS 128
#define RADIO_MAX_CUSTOM   16
#define RADIO_NAME_LEN    80
#define RADIO_URL_LEN     200

typedef struct {
    char name[RADIO_NAME_LEN];
    char country[32];
    char codec[16];
    int  bitrate;                 /* kbps, 0 if unknown */
    char url[RADIO_URL_LEN];      /* url_resolved, http only */
    char uuid[40];
    bool playable;                /* http stream URL - https needs the proxy */
} RadioStation;

typedef enum {
    RADIO_IDLE = 0,
    RADIO_LOADING,
    RADIO_READY,
    RADIO_ERROR,
    RADIO_PLAYING,
} RadioState;

extern RadioStation g_radioStations[RADIO_MAX_STATIONS];
extern int  g_radioCount;
extern int  g_radioFocus;
extern int  g_radioScroll;
extern RadioState g_radioState;
extern char g_radioStatus[128];      /* shown on the bottom screen */
extern char g_radioSearch[64];

/* Pure JSON parse of a radio-browser.info station array; returns the
 * number of stations stored. Host-testable. */
int Radio_ParseJson(const char *json);

/* User-added stations (own name + URL), persisted in /dsxp_radio_custom.txt
 * on the SD. Loaded by Radio_Load, listed above the API stations. */
int  Radio_CustomCount(void);
const RadioStation *Radio_CustomAt(int i);
bool Radio_AddCustom(const char *name, const char *url);   /* persists */

/* List rows: row 0 = search, row 1 = add custom, then customs, then API
 * stations. Maps a list row to an API station index, or -1/-2/-3 for the
 * three special rows. */
int  Radio_RowToStation(int row);   /* -1 search, -2 add, -3 custom, >=0 api idx */

/* Plays a station by pointer (API or custom). */
bool Radio_PlayStation(const RadioStation *st);

void Radio_FillBrowser(FileBrowser *fb);

/* Loads the top-voted stations (or a search result when g_radioSearch is
 * non-empty). Blocking; call from the UI thread with a LOADING status set. */
void Radio_Load(void);

/* Starts streaming station idx. Stops any current stream first. */
bool Radio_Play(int idx);
void Radio_Stop(void);

/* The station currently streaming, for the top screen. NULL if none. */
const char *Radio_CurrentName(void);

#endif
