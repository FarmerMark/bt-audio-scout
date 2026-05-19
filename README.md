# BT Audio Scout

An ESP32 Arduino sketch that scans for nearby Bluetooth Classic audio devices (speakers, headphones, car head units), connects as an A2DP source, plays a WAV file through them, sends custom AVRCP "Now Playing" metadata (your text shows on car displays), and logs everything to SPIFFS.

## What it does

1. **Scans** — GAP inquiry finds all Bluetooth Classic devices in range
2. **Identifies** — filters for Audio/Video devices using Class of Device (CoD)
3. **Connects** — pairs as an A2DP source (the ESP32 looks like a phone/media player)
4. **Plays** — streams a WAV file from SD card (or falls back to a 440 Hz sine tone)
5. **Metadata** — sends AVRCP "Now Playing" info; custom title/artist shows on car head unit displays
6. **Logs** — writes JSON device records to `/scan_log.jsonl` on SPIFFS
7. **Repeats** — disconnects and moves to the next audio device automatically

## Hardware

- Any **ESP32** board (DevKit, WROOM-32, WROVER, etc.)
- MicroSD card module (SPI) — optional, fallback tone plays without it

### SD card wiring (SPI)

| SD pin | ESP32 GPIO |
|--------|-----------|
| CS     | 5         |
| SCK    | 18        |
| MOSI   | 23        |
| MISO   | 19        |

## Libraries

Install via Arduino Library Manager:

- **ESP32-A2DP** by Phil Schatzmann (v1.8.0+)
- **ArduinoJson** by Benoit Blanchon (v6.x)
- **SD** — built into the ESP32 Arduino core

## WAV file

Place a file named `track.wav` in the root of the SD card.

**Required format:** 44100 Hz, 16-bit PCM, mono or stereo

Convert with Audacity: `File → Export → Export as WAV → 44100 Hz, 16-bit PCM`

If no SD card or WAV file is present, the sketch falls back to a 440 Hz sine tone.

## AVRCP metadata (car display text)

Edit these lines in `BTAudioScout.ino` to control what shows on head unit displays:

```cpp
static const char *TRACK_TITLE  = "BT Audio Scout";
static const char *TRACK_ARTIST = "ESP32";
static const char *TRACK_ALBUM  = "Scan Session";
```

Car head units request this info automatically when an A2DP source connects and sends a "Now Playing" notification.

## Output

### Serial monitor (115200 baud)

```
[GAP] AA:BB:CC:DD:EE:FF  Toyota Audio              CoD=0x200428 (Audio/Video [Car Audio])  RSSI=-62
[GAP] 11:22:33:44:55:66  JBL Flip 6                CoD=0x240404 (Audio/Video [Loudspeaker])  RSSI=-71
[GAP] Scan complete — 4 device(s) found

[FSM] Device 1/4  AA:BB:CC:DD:EE:FF  Toyota Audio [Car Audio]
[A2DP] Connected
[FSM] Connected — playing audio for 6000 ms
[A2DP] Disconnected
[LOG] {"mac":"AA:BB:CC:DD:EE:FF","name":"Toyota Audio",...,"connect_ok":true,"audio_played":true}
```

### SPIFFS log (`/scan_log.jsonl`)

One JSON object per line:

```json
{"mac":"AA:BB:CC:DD:EE:FF","name":"Toyota Audio","cod":2097192,"cod_class":"Audio/Video","cod_minor":" [Car Audio]","rssi_dbm":-62,"is_audio":true,"connect_ok":true,"audio_played":true,"ts_ms":18432}
```

## Notes

- Car head units in **open pairing mode** (no phone connected) connect almost instantly
- If a head unit is already paired to a phone, the connection will time out — that's expected
- Bluetooth Classic range is roughly 10 m
- Results persist in SPIFFS across reboots; delete `/scan_log.jsonl` via SPIFFS to clear

## Configuration

| Constant        | Default | Description                          |
|-----------------|---------|--------------------------------------|
| `SCAN_SECS`     | 15      | GAP inquiry duration (seconds)       |
| `PLAY_MS`       | 6000    | Max audio playback per device (ms)   |
| `CONNECT_TMO_MS`| 8000    | Connection attempt timeout (ms)      |
| `MAX_DEVS`      | 30      | Max devices tracked per scan         |
| `WAV_PATH`      | /track.wav | WAV file path on SD card          |
