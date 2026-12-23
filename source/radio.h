#ifndef DSXP_RADIO_H
#define DSXP_RADIO_H

#include <stdbool.h>
#include <stddef.h>

#include "filebrowser.h"

/* Internet radio (radio-browser.info). Plain HTTP only - see net.h and
 * docs/internetradio.md. */

#define RADIO_MAX_STATIONS 64
#define RADIO_NAME_LEN    96
#define RADIO_URL_LEN     256

typedef struct {
    char name[RADIO_NAME_LEN];
    char country[48];
    char codec[16];
    int  bitrate;                 /* kbps, 0 if unknown */
    char url[RADIO_URL_LEN];      /* url_resolved, http only */
    char uuid[48];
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
