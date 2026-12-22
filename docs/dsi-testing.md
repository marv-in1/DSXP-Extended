# DSXP-Extended auf echter DSi-Hardware testen

Diese Anleitung bezieht sich auf den DSi-only-Fork: Die ROM (`dsxp.nds`)
ist im Header als **DSi-exklusiv** markiert (unitcode 3) und bootet auf einem
normalen DS/DS Lite nicht — das ist beabsichtigt.

## Installation auf der DSi

1. `dsxp.nds` bauen (siehe README: `build_libmad.sh`, `build_tremor.sh`, `make`).
2. Die Datei auf die SD-Karte der DSi kopieren, z. B. nach
   `sd:/dsxp/dsxp.nds` (über TWiLightMenu++ erreichbar).
3. Musikdateien irgendwo auf die SD legen, z. B. `sd:/music/`.
4. Im TWiLightMenu++ die `dsxp.nds` starten. Wichtig: Sie muss **im DSi-Modus**
   laufen (TWiLightMenu++/nds-bootstrap mit DSi-Mode), damit SCFG entsperrt ist
   und die 134 MHz freigeschaltet werden. Der Test-Tab zeigt, ob das geklappt
   hat ("TWL speed").

Alternative: Flashcart im Slot-1 — nur wenn sie den DSi-Modus durchreicht;
sonst läuft die ROM dort nicht (DSi-exklusiv) bzw. ohne 134 MHz.

## Was getestet werden soll

### Formate & Basisfunktionen
- [ ] `.mp3` (CBR 128k und 320k, VBR mit Xing) abspielen — Referenzverhalten wie gehabt.
- [ ] `.flac` (44.1kHz Stereo, ~1000 kbps und niedriger) — Wiedergabe sauber, keine Aussetzer.
- [ ] `.flac` mit 48kHz und 24-bit — Resampling auf 32768 Hz prüfen.
- [ ] `.ogg` (Vorbis q3 und q6) — Wiedergabe sauber.
- [ ] `.opus` (Opus 64k/96k/160k Stereo, auch als `.ogg`) — Wiedergabe sauber, Last auf dem Test-Tab notieren (teuerste Format).
- [ ] Daueranzeige stimmt bei allen Formaten (exakt bei FLAC/Vorbis).
- [ ] Titel/Artist aus Tags werden angezeigt (ID3v2 bei MP3, Vorbis-Comments bei FLAC/Ogg).
- [ ] Datei ohne Tags zeigt Dateinamen.

### Seek & Transport
- [ ] L/R-Halten (Scrub) in MP3, FLAC und Ogg — Position springt, Wiedergabe setzt sauber wieder ein (keine Clicks).
- [ ] Track-Wechsel (X/Y) zwischen Formaten gemischt (MP3 → FLAC → Ogg) — kein Hängen, kein Absturz.
- [ ] Auto-Advance am Trackende bei allen drei Formaten.
- [ ] Pause/Play, Lautstärke, Sleep-Timer.

### Stabilität
- [ ] Test-Tab beobachten: "decoder load %" pro Format (FLAC niedrig, Vorbis mittel, MP3 320k hoch).
- [ ] "relief"/"catch-up"-Zähler sollten bei FLAC/Ogg leer bleiben; bei MP3 320k sind gelegentliche Boosts normal.
- [ ] underrun/dropped-Zähler dürfen nicht steigen.
- [ ] 10 Minuten gemischte Playlist laufen lassen — keine Abstürze, keine Artefakte.

### DSi-Spezifisch
- [ ] Bootet auf der DSi im DSi-Modus (134 MHz laut Test-Tab).
- [ ] Bootet **nicht** auf DS/DS Lite (erwartet: kein Start) — kurz gegenprüfen, falls vorhanden.

## Meldefeld

Wenn etwas hakt, bitte notieren: Format/Bitrate, was genau passiert (Aussetzer?
Falsche Dauer? Seek landet falsch?), und die Zählerstände vom Test-Tab
(load %, relief, underruns).

## melonDS (Emulator-Test, Stand jetzt)

- melonDS 1.1 läuft headless (Xvfb + `QT_QPA_PLATFORM=xcb`).
- **DSi-Modus in melonDS braucht BIOS/Firmware/NAND-Dateien von einer echten DSi** — die hat dieses Projekt nicht, daher dort nicht getestet.
- DS-Modus-Testbuild (`make DSXP_DSI_ONLY=0 DSXP_AUTOTEST=1`): bootet in melonDS (DS-Modus, HLE), stürzt aber im calico-crt0 ab (Data Abort) — calico ist DSi-only, das ist by design. Das Autotest-Hook (`-DDSXP_AUTOTEST`, loggt nach `/dsxp_autotest.log`) ist drin, kam aber nie zur Ausführung.
- Decoder-Logik ist dafür komplett hostseitig getestet: `./tools/run_tests.sh` (435 Checks, inkl. FLAC/Vorbis/Opus mit echten ffmpeg-Fixtures).

## Guru Meditation: Undefined Instruction ( behoben )

Ursache: Der Build nutzte `-march=armv6k`. TwilightMenu++/Flashcart starten
.nds-Dateien auf der DSi im DS-Modus (ARM946E = ARMv5TE) — ARMv6-Instructions
(`rev`, `usat`, ...) sind dort undefined. Fix: Code wird wieder mit
`-march=armv5te` gebaut (läuft in beiden Modi), der ROM-Header bleibt
Unitcode 0x03 (DSi-only gegen die DS/DS-Lite-Firmware). Verifiziert: 0
ARMv6-Instruktionen im dsxp.elf.
