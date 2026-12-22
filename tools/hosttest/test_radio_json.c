/* Host test for the radio-browser.info JSON parser (radio.c). Uses a real
 * API response saved as a fixture. Run via tools/run_tests.sh. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../source/radio.h"

static int failures = 0;
#define CHECK(cond) do { \
    if (!(cond)) { printf("  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } \
    else printf("  [PASS] %s\n", #cond); \
} while (0)

int main(int argc, char **argv)
{
    const char *path = (argc > 1) ? argv[1]
        : "tools/hosttest/build/radio_sample.json";
    FILE *f = fopen(path, "rb");
    if (!f) { printf("  [FAIL] cannot open %s\n", path); return 1; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *json = malloc((size_t)n + 1);
    if (fread(json, 1, (size_t)n, f) != (size_t)n) { printf("  [FAIL] read\n"); return 1; }
    json[n] = '\0';
    fclose(f);

    int count = Radio_ParseJson(json);
    printf("parsed %d stations\n", count);
    CHECK(count == 5);

    CHECK(strcmp(g_radioStations[0].name, "Anon.FM") == 0);
    CHECK(strcmp(g_radioStations[0].codec, "MP3") == 0);
    CHECK(strncmp(g_radioStations[0].url, "https://", 8) == 0);
    CHECK(g_radioStations[0].bitrate > 0);
    /* https -> not playable without proxy */
    CHECK(g_radioStations[0].playable == false);

    /* find an http+MP3 station if the sample has one, else craft one */
    int httpMp3 = -1;
    for (int i = 0; i < count; i++)
        if (g_radioStations[i].playable) { httpMp3 = i; break; }

    const char *crafted =
        "[{\"name\":\"Test FM\",\"country\":\"Germany\",\"codec\":\"MP3\","
        "\"bitrate\":128,\"url_resolved\":\"http://stream.example.com:8000/radio.mp3\","
        "\"stationuuid\":\"abc-123\"}]";
    int c2 = Radio_ParseJson(crafted);
    CHECK(c2 == 1);
    CHECK(strcmp(g_radioStations[0].name, "Test FM") == 0);
    CHECK(strcmp(g_radioStations[0].country, "Germany") == 0);
    CHECK(g_radioStations[0].bitrate == 128);
    CHECK(strcmp(g_radioStations[0].url, "http://stream.example.com:8000/radio.mp3") == 0);
    CHECK(g_radioStations[0].playable == true);
    (void)httpMp3;

    /* escapes */
    const char *esc = "[{\"name\":\"A \\\"B\\\" C\\n\",\"codec\":\"MP3\","
                      "\"url_resolved\":\"http://x/\",\"bitrate\":64}]";
    int c3 = Radio_ParseJson(esc);
    CHECK(c3 == 1);
    CHECK(strcmp(g_radioStations[0].name, "A \"B\" C\n") == 0);

    /* empty / garbage */
    CHECK(Radio_ParseJson("[]") == 0);
    CHECK(Radio_ParseJson("not json") == 0);

    printf(failures ? "RADIO JSON: FAILURES=%d\n" : "RADIO JSON: ALL PASSED\n", failures);
    return failures ? 1 : 0;
}
