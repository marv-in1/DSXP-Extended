# Internetradio in DSXP-Extended

## Was geht

- Senderliste von **radio-browser.info** (Top-Vote bzw. Suche per X-Taste).
- Abspielen von **MP3-Streams über plain HTTP** (libmad, gleicher Decoder
  wie bei Dateien, über einen 768-KB-Ringpuffer mit eigenem Reader-Thread).
- Click-Counter der API wird nach jedem Start aufgerufen (`/json/click/<uuid>`).
- WLAN-Zugangsdaten kommen aus den **DSi-Systemeinstellungen** (WFC), es
  wird nichts in der App eingegeben.

## Was NICHT geht (ehrlich)

- **HTTPS/TLS**: Der DSi hat in Homebrew keinen TLS-Stack. Die API-Mirror
  (`de1.api.radio-browser.info`, `nl1.api.radio-browser.info`, ...) antwortet
  aber auch auf **plain HTTP** (getestet, 200 OK) — die Senderliste
  funktioniert also direkt. Streams mit `https://`-URL werden in der Liste
  als „https - needs proxy" markiert. Wer einzelne HTTPS-Streams will, kann
  den Proxy `tools/radio_proxy.py` auf einem PC im selben Netz laufen lassen
  (siehe unten).
- **AAC/HE-AAC-Streams**: kein Decoder in diesem Fork — als „no decoder"
  markiert. **Opus-Streams**: prinzipiell decodierbar, aber opusfile braucht
  eine seekable Quelle — Live-Streams werden daher nicht angeboten.
- **Sender-Logos (favicon)** werden nicht geladen/angezeigt; auf dem
  oberen Screen steht der Sendername (im Now-Playing-Screen).
- **melonDS-Test**: melonDS emuliert kein WLAN — im Emulator nicht testbar.

## WICHTIG: App muss im DSi-Modus laufen!

Das WiFi der DSi ist **nur im DSi-Modus** ansprechbar. Startet die App im
DS-Modus (z. B. TWiLightMenu++-Default), blinkt die WLAN-LED nie und es gibt
keinen Empfang. In TWiLightMenu++ pro Spiel einstellen: dsxp.nds →
Einstellungen → „Run in: DSi mode" (bzw. über HiyaCFW von der SD starten).

## DSi-WLAN einrichten (einmalig)

1. DSi-Systemeinstellungen → Internet → Nintendo Wi-Fi Connection Setup.
2. Eine Verbindung mit deinem WLAN anlegen (WPA2-PSK funktioniert mit der
   DSi-Firmware; WPA3 wird nicht unterstützt).
3. Verbindung testen. DSXP nutzt genau diese Einstellung
   (`Wifi_InitDefault(true)` liest die Firmware-Einstellungen aus dem NAND).

## Testanleitung Hardware

1. `dsxp.nds` auf die SD-Karte, über TWiLightMenu++ starten.
2. Setup → **Internetradio** — Liste lädt (Statuszeile oben: „N stations").
3. Mit Steuerkreuz Sender wählen, **A** = abspielen → wechselt in den
   Now-Playing-Screen, Sendername oben, Ton nach kurzem Puffer
   (~1–2 s, je nach Stream).
4. **X** = Suche nach Sendernamen; **Y** = Top-Liste neu laden; **B** = zurück.
5. Zu testen: verschiedene Sender (128 kbps MP3), Senderwechsel
   (B zurück, anderer Sender), Pause/Play, Lautstärke, Stream bricht ab
   (WLAN aus/an) — der Puffer sollte kurze Hänger überbrücken.

## Proxy für HTTPS-only-Streams (optional)

    python3 tools/radio_proxy.py --port 8000

Stream-URL für die DSi: `http://<PC-IP>:8000/https://<original-stream-url>`
(DSi-DNS/Gateway temporär auf den PC zeigen, oder URL umschreiben).

## Technische Notizen

- Netzwerk: `source/net.c` — dswifi9 (auf der DSi läuft WiFi direkt an der
  ARM9, daher reicht libdswifi9 ohne ARM7-WiFi-Core), DNS + HTTP/1.0 GET,
  Stream-Ringpuffer (768 KB ≈ 47 s bei 128 kbit/s) mit Reader-Thread.
- Decoder: `Mp3Decoder_OpenStream()` — Datei-IO in decoder_mp3.c wurde auf
  eine io_read/io_seek/io_tell-Abstraktion umgestellt; im Stream-Modus ist
  Seeken auf das gepufferte Fenster beschränkt (reicht für libmad-Refill).
- Bitrate: DSi-WLAN (max. ~2 Mbit/s netto deutlich darunter) ist für
  128–192 kbit/s MP3 locker ausreichend; 320 kbit/s kann knapp werden.

## Sortierung

Die Top-Vote-Liste ist inzwischen überwiegend https-only. DSXP lädt daher
limit=128 und sortiert **spielbare (http+MP3) Sender stabil nach oben** —
die ersten Zeilen sind also tatsächlich abspielbar. JSON-Parser gegen
echte API-Antwort host-getestet (tools/hosttest/test_radio_json.c).

## TLS?

Prinzipiell ja, praktisch nein: devkitPro bringt mbedTLS nur für 3DS mit,
für NDS/DSi müsste man einen TLS-Stack (mbedTLS/wolfSSL) selbst auf ARM9
portieren inkl. Zertifikats-Store (~50-100 KB RAM, spürbar CPU-Last auf
67/134 MHz). In diesem Projekt nicht realistisch — der Proxy
(tools/radio_proxy.py) ist der gangbare Weg für https-only-Streams.

## Opus-Puffer

Opus ist das einzige Format, dessen Dekodierung auf der DSi kurzzeitig
langsamer als Echtzeit sein kann. Deshalb bekommt **nur Opus** zur Laufzeit
einen 8-Sekunden-Audio-Ring (262144 Frames = 1 MB statt 1 s; `Audio_SetRingFrames`;
16 s wären wegen des 3,5-MB-DS-Mode-Speicherlimits nicht linkbar,`
gesetzt beim Decoder-Open nach `Audio_Reset`). Alle anderen Formate bleiben
bei 32768 Frames (1 s). Beim Start einer Opus-Datei wird zusätzlich ~3 s
gepuffert (98304 Frames), bevor die Wiedergabe losläuft (Decoder_Prefill). Prefill skaliert mit (Ring/8).

## Senderliste: Aufbau, Suche, eigene Sender

- Reihe 1: **„Search stations...

## Senderliste: Aufbau, Suche, eigene Sender

- Reihe 1: **Search stations...** — offnet die Suche (Name), Ergebnis ersetzt die Liste. X-Taste geht ebenfalls.
- Reihe 2: **Add custom station...** — eigener Sender: erst Name, dann Stream-URL (http://). Wird in `/dsxp_radio_custom.txt` auf der SD gespeichert und steht ab dann immer oben in der Liste (custom).
- Dann die eigenen Sender, dann die API-Topliste ( spielbare http+MP3 zuerst sortiert).
- Limit: 128 API-Sender + 16 eigene (RAM-Limit des DS-Mode-Speicherbilds; mehr passt nicht ohne Opus-Puffer zu verkleinern).

## Opus: warum es ruckelt und was geändert wurde

Opus dekodiert immer mit 48 kHz (CELT/SILK), die Engine resamplet auf
32768 Hz. Die Dekodierlast pro Sekunde Audio ist hoch - auf der DSi liegt
Opus nahe an der CPU-Grenze. Der bisherige Worker-Boost war ring-gesteuert:
war der (8 s) Ring voll, lief der Decoder mit IDLE-Prio - gerade dann, wenn
Opus am meisten CPU braucht. Deshalb ruckelt es trotz vollem Puffer.

Änderungen (zwei Runden, die erste war ein Fehlgriff):
- **Fehlgriff revertiert:** Dauerhaft URGENT-Prio für den Worker ließ den
  Decoder ohne Yield laufen und hungerte den Main-Thread aus - der gesamte
  DSi fing sich ein. Nicht wieder so machen.
- **Stattdessen:** Opus startet mit der günstigeren Resampler-Stufe
  RESAMPLE_FAST (8 Taps statt 24) - die Relief-Release stellt auch wieder
  FAST statt BEST her. Der Worker boostet für Opus früher ein
  (queued < 16384) und bleibt länger boosting (bis > 24576). Puffer
  (8 s Ring, 3 s Prefill) bleiben als Schutz gegen kurze Hänger.

Ehrliche Grenzen:
- DS-Modus (67 MHz, ARM946E): Opus kann dort voraussichtlich NICHT
  Echtzeit-definiert dekodieren - bitte immer im DSi-Modus mit 133/134 MHz
  starten (TWiLightMenu "Run in DSi mode").
- DSi-Modus 134 MHz: sollte mit dauerhaft urgent Worker ausreichen; falls
  weiterhin Ruckeln: als nächsten Schritt die Resampler-Stufe für Opus auf
  RESAMPLE_FAST senken (Qualität gegen Stabilität) - nicht ohne Hardware-
  Test umsetzbar, deshalb noch nicht eingebaut.
