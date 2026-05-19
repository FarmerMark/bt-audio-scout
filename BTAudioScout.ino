/*
 * ╔══════════════════════════════════════════════════════════════════════════╗
 * ║               BT Audio Scout  v2.0  —  ESP32                           ║
 * ╠══════════════════════════════════════════════════════════════════════════╣
 * ║  • Scans for Bluetooth Classic audio devices (speakers, headphones,    ║
 * ║    car head units) using GAP inquiry                                   ║
 * ║  • Connects as an A2DP source (acts like a phone/media player)         ║
 * ║  • Sends AVRCP "Now Playing" metadata — custom text shows on car       ║
 * ║    head unit displays                                                  ║
 * ║  • Plays a WAV file from SD card through the connected device          ║
 * ║  • Logs full device info (MAC, name, CoD, RSSI, connection result)     ║
 * ║    to SPIFFS as newline-delimited JSON                                 ║
 * ║  • Disconnects and moves to the next audio device automatically        ║
 * ╠══════════════════════════════════════════════════════════════════════════╣
 * ║  Board:     Any ESP32 (DevKit, WROOM-32, WROVER, etc.)                 ║
 * ║  Libraries: ESP32-A2DP  by Phil Schatzmann  (v1.8.0+)                  ║
 * ║             ArduinoJson by Benoit Blanchon  (v6.x)                     ║
 * ║             SD          built into ESP32 Arduino core                  ║
 * ╠══════════════════════════════════════════════════════════════════════════╣
 * ║  SD card wiring (SPI):                                                 ║
 * ║    CS   → GPIO 5     SCK  → GPIO 18                                    ║
 * ║    MOSI → GPIO 23    MISO → GPIO 19                                    ║
 * ║                                                                        ║
 * ║  WAV file: place /track.wav on the SD card root                        ║
 * ║    Format: 44100 Hz, 16-bit PCM, mono or stereo                        ║
 * ║    (Use Audacity: File → Export → WAV, 44100 Hz, 16-bit PCM)           ║
 * ╚══════════════════════════════════════════════════════════════════════════╝
 */

#include <Arduino.h>
#include <SD.h>
#include <SPIFFS.h>
#include <SPI.h>
#include <ArduinoJson.h>
#include "BluetoothA2DPSource.h"
#include "esp_gap_bt_api.h"
#include "esp_avrc_api.h"
#include "esp_bt_device.h"
#include <math.h>

// ─── Config ──────────────────────────────────────────────────────────────────
static const int   SCAN_SECS      = 15;     // GAP inquiry window (seconds)
static const int   PLAY_MS        = 6000;   // Max audio duration per device (ms)
static const int   CONNECT_TMO_MS = 8000;   // Give up connecting after this
static const int   DISC_TMO_MS    = 3000;   // Max wait for clean disconnect
static const int   MAX_DEVS       = 30;
static const char *LOG_PATH       = "/scan_log.jsonl";
static const char *WAV_PATH       = "/track.wav";

// SD card SPI pins
static const int SD_CS   = 5;
static const int SD_SCK  = 18;
static const int SD_MOSI = 23;
static const int SD_MISO = 19;

// AVRCP "Now Playing" metadata — this text displays on car head units
static const char *TRACK_TITLE  = "BT Audio Scout";
static const char *TRACK_ARTIST = "ESP32";
static const char *TRACK_ALBUM  = "Scan Session";


// ─── WAV player ──────────────────────────────────────────────────────────────
class WavPlayer {
public:
  struct Info {
    uint32_t sampleRate;
    uint16_t numChannels;
    uint16_t bitsPerSample;
    uint32_t dataBytes;
    bool     valid;
  };

  bool     open(const char *path) {
    if (_file) { _file.close(); }
    _file = SD.open(path, FILE_READ);
    if (!_file) { Serial.printf("[WAV] Cannot open %s\n", path); return false; }
    if (!parseHeader()) { _file.close(); return false; }
    _done = false;
    Serial.printf("[WAV] %s — %lu Hz, %u ch, %u-bit, %lu bytes\n",
                  path, _info.sampleRate, _info.numChannels,
                  _info.bitsPerSample, _info.dataBytes);
    return true;
  }

  void     close() { if (_file) _file.close(); }
  bool     done()  { return _done; }
  Info     info()  { return _info; }

  // Fill a stereo 16-bit frame buffer. Handles mono→stereo upmix.
  int32_t  read(Frame *frames, int32_t count) {
    if (!_file || _done) {
      memset(frames, 0, count * sizeof(Frame));
      return count;
    }
    for (int i = 0; i < count; i++) {
      int16_t left = 0, right = 0;
      if (_info.numChannels == 1) {
        if (!readSample(left)) { _done = true; padZero(frames + i, count - i); return count; }
        right = left;
      } else {
        if (!readSample(left) || !readSample(right)) {
          _done = true; padZero(frames + i, count - i); return count;
        }
      }
      frames[i].channel1 = left;
      frames[i].channel2 = right;
    }
    return count;
  }

private:
  File   _file;
  Info   _info = {};
  bool   _done = true;

  bool readSample(int16_t &out) {
    uint8_t buf[2];
    if (_file.read(buf, 2) != 2) return false;
    out = (int16_t)(buf[0] | (buf[1] << 8));
    return true;
  }

  void padZero(Frame *frames, int32_t count) {
    memset(frames, 0, count * sizeof(Frame));
  }

  bool parseHeader() {
    uint8_t hdr[44];
    if (_file.read(hdr, 44) != 44) {
      Serial.println(F("[WAV] Too short to be a WAV file"));
      return false;
    }
    // "RIFF" at 0, "WAVE" at 8, "fmt " at 12
    if (memcmp(hdr,      "RIFF", 4) != 0 ||
        memcmp(hdr + 8,  "WAVE", 4) != 0 ||
        memcmp(hdr + 12, "fmt ", 4) != 0) {
      Serial.println(F("[WAV] Not a valid WAV file"));
      return false;
    }
    _info.numChannels  = hdr[22] | (hdr[23] << 8);
    _info.sampleRate   = hdr[24] | (hdr[25] << 8) | (hdr[26] << 16) | (hdr[27] << 24);
    _info.bitsPerSample= hdr[34] | (hdr[35] << 8);
    _info.dataBytes    = hdr[40] | (hdr[41] << 8) | (hdr[42] << 16) | (hdr[43] << 24);

    if (_info.bitsPerSample != 16) {
      Serial.printf("[WAV] Only 16-bit PCM supported (got %u-bit)\n", _info.bitsPerSample);
      return false;
    }
    if (_info.sampleRate != 44100) {
      Serial.printf("[WAV] Warning: %lu Hz WAV (A2DP expects 44100 Hz)\n", _info.sampleRate);
      // Still attempt playback — may sound pitch-shifted
    }
    _info.valid = true;
    return true;
  }
};

static WavPlayer wavPlayer;
static bool      sdAvailable  = false;
static bool      streamActive = false;

// Fallback: 440 Hz sine tone when SD unavailable or WAV missing
static uint32_t  sinePos = 0;

int32_t audio_cb(Frame *frames, int32_t count) {
  if (!streamActive) {
    memset(frames, 0, count * sizeof(Frame));
    return count;
  }
  if (sdAvailable && !wavPlayer.done()) {
    return wavPlayer.read(frames, count);
  }
  // Fallback sine tone
  for (int i = 0; i < count; i++) {
    float t  = (float)sinePos++ / 44100.0f;
    int16_t s = (int16_t)(sinf(2.0f * M_PI * 440.0f * t) * 18000.0f);
    frames[i].channel1 = s;
    frames[i].channel2 = s;
  }
  return count;
}


// ─── Device record ───────────────────────────────────────────────────────────
struct Dev {
  uint8_t  bda[6];
  char     mac[18];
  char     name[64];
  uint32_t cod;
  int8_t   rssi;
  bool     isAudio;
  bool     connectOk;
  bool     audioPlayed;
};

static Dev  devs[MAX_DEVS];
static int  devCount  = 0;
static int  targetIdx = 0;
static bool scanDone  = false;
static volatile bool connected = false;


// ─── CoD helpers ─────────────────────────────────────────────────────────────
const char *codClass(uint32_t cod) {
  switch ((cod >> 8) & 0x1F) {
    case 0x01: return "Computer";
    case 0x02: return "Phone";
    case 0x03: return "LAN";
    case 0x04: return "Audio/Video";
    case 0x05: return "Peripheral";
    case 0x06: return "Imaging";
    case 0x07: return "Wearable";
    case 0x08: return "Toy";
    case 0x09: return "Health";
    default:   return "Other";
  }
}

const char *codAudioMinor(uint32_t cod) {
  if (((cod >> 8) & 0x1F) != 0x04) return "";
  switch ((cod >> 2) & 0x3F) {
    case 0x01: return " [Headset]";
    case 0x02: return " [Hands-free]";
    case 0x04: return " [Microphone]";
    case 0x05: return " [Loudspeaker]";
    case 0x06: return " [Headphones]";
    case 0x07: return " [Portable Audio]";
    case 0x08: return " [Car Audio]";       // ← car head units
    case 0x09: return " [Set-top Box]";
    case 0x0A: return " [HiFi Audio]";
    case 0x0B: return " [VCR]";
    case 0x0C: return " [Video Camera]";
    case 0x0E: return " [Video Monitor]";
    case 0x0F: return " [Display+Speaker]";
    case 0x10: return " [Video Conferencing]";
    case 0x12: return " [Gaming/Toy]";
    default:   return " [Audio]";
  }
}


// ─── AVRCP metadata callback ─────────────────────────────────────────────────
// Called by the BT stack when the remote device (e.g. car head unit)
// requests "Now Playing" info. Return pointers to static strings.
void avrc_metadata_cb(uint8_t attr_id,
                      const uint8_t **p_text,
                      uint8_t       *p_length) {
  switch (attr_id) {
    case ESP_AVRC_MD_ATTR_TITLE:
      *p_text   = (const uint8_t *)TRACK_TITLE;
      *p_length = strlen(TRACK_TITLE);
      break;
    case ESP_AVRC_MD_ATTR_ARTIST:
      *p_text   = (const uint8_t *)TRACK_ARTIST;
      *p_length = strlen(TRACK_ARTIST);
      break;
    case ESP_AVRC_MD_ATTR_ALBUM:
      *p_text   = (const uint8_t *)TRACK_ALBUM;
      *p_length = strlen(TRACK_ALBUM);
      break;
    default:
      *p_text   = (const uint8_t *)"";
      *p_length = 0;
      break;
  }
}


// ─── A2DP source ─────────────────────────────────────────────────────────────
BluetoothA2DPSource a2dp;

void conn_state_cb(esp_a2d_connection_state_t cs, void *) {
  if (cs == ESP_A2D_CONNECTION_STATE_CONNECTED) {
    Serial.println(F("[A2DP] Connected"));
    connected = true;
  } else if (cs == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
    Serial.println(F("[A2DP] Disconnected"));
    connected = false;
  }
}


// ─── GAP callback — collects scan results ────────────────────────────────────
void gap_cb(esp_bt_gap_cb_event_t ev, esp_bt_gap_cb_param_t *p) {

  if (ev == ESP_BT_GAP_DISC_RES_EVT) {
    const uint8_t *b = p->disc_res.bda;

    int idx = -1;
    for (int i = 0; i < devCount; i++)
      if (memcmp(devs[i].bda, b, 6) == 0) { idx = i; break; }

    if (idx < 0) {
      if (devCount >= MAX_DEVS) return;
      idx = devCount++;
      memset(&devs[idx], 0, sizeof(Dev));
      memcpy(devs[idx].bda, b, 6);
      snprintf(devs[idx].mac, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
               b[0], b[1], b[2], b[3], b[4], b[5]);
      devs[idx].rssi = -99;
    }

    for (int i = 0; i < p->disc_res.num_prop; i++) {
      auto &pr = p->disc_res.prop[i];
      switch (pr.type) {
        case ESP_BT_GAP_DEV_PROP_BDNAME: {
          int n = min((int)pr.len, 63);
          memcpy(devs[idx].name, pr.val, n);
          devs[idx].name[n] = '\0';
          break;
        }
        case ESP_BT_GAP_DEV_PROP_COD:
          devs[idx].cod     = *(uint32_t *)pr.val;
          devs[idx].isAudio = ((devs[idx].cod >> 8) & 0x1F) == 0x04;
          break;
        case ESP_BT_GAP_DEV_PROP_RSSI:
          devs[idx].rssi = *(int8_t *)pr.val;
          break;
        default: break;
      }
    }

    Serial.printf("[GAP] %-17s  %-28s  CoD=0x%06X (%s%s)  RSSI=%d\n",
      devs[idx].mac,
      devs[idx].name[0] ? devs[idx].name : "?",
      devs[idx].cod,
      codClass(devs[idx].cod),
      codAudioMinor(devs[idx].cod),
      devs[idx].rssi);
  }

  else if (ev == ESP_BT_GAP_DISC_STATE_CHANGED_EVT &&
           p->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
    Serial.printf("[GAP] Scan complete — %d device(s) found\n\n", devCount);
    scanDone = true;
  }
}


// ─── SPIFFS logging ───────────────────────────────────────────────────────────
void logDev(const Dev &d) {
  StaticJsonDocument<512> doc;
  doc["mac"]          = d.mac;
  doc["name"]         = d.name[0] ? d.name : nullptr;
  doc["cod"]          = d.cod;
  doc["cod_class"]    = codClass(d.cod);
  doc["cod_minor"]    = codAudioMinor(d.cod);
  doc["rssi_dbm"]     = d.rssi;
  doc["is_audio"]     = d.isAudio;
  doc["connect_ok"]   = d.connectOk;
  doc["audio_played"] = d.audioPlayed;
  doc["ts_ms"]        = millis();

  File f = SPIFFS.open(LOG_PATH, FILE_APPEND);
  if (f) { serializeJson(doc, f); f.println(); f.close(); }

  Serial.print(F("[LOG] "));
  serializeJson(doc, Serial);
  Serial.println();
}

void printSpiffsLog() {
  File f = SPIFFS.open(LOG_PATH, FILE_READ);
  if (!f || !f.size()) { Serial.println(F("[LOG] (empty)")); return; }
  Serial.printf("\n── %s  (%u bytes) ──\n", LOG_PATH, (unsigned)f.size());
  while (f.available()) Serial.write(f.read());
  f.close();
  Serial.println();
}


// ─── State machine ───────────────────────────────────────────────────────────
enum State {
  ST_SCAN,        // waiting for GAP inquiry to finish
  ST_NEXT,        // advance to next audio device
  ST_CONNECT,     // waiting for A2DP connection
  ST_PLAYING,     // streaming audio
  ST_DISC_WAIT,   // waiting for clean disconnect
  ST_DONE         // all devices processed
};

static State    state      = ST_SCAN;
static uint32_t stateEnter = 0;

void enterState(State s) { state = s; stateEnter = millis(); }


// ─── Setup ───────────────────────────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println(F("\n╔══════════════════════════════════╗"));
  Serial.println(F("║     BT Audio Scout  v2.0         ║"));
  Serial.println(F("╚══════════════════════════════════╝\n"));

  // SPIFFS
  if (!SPIFFS.begin(true)) {
    Serial.println(F("[ERR] SPIFFS mount failed — halting"));
    while (1) delay(1000);
  }
  Serial.println(F("[SPIFFS] OK"));

  // SD card
  SPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  if (SD.begin(SD_CS)) {
    sdAvailable = true;
    Serial.println(F("[SD] OK"));
    if (SD.exists(WAV_PATH)) {
      Serial.printf("[SD] Found %s\n", WAV_PATH);
    } else {
      Serial.printf("[SD] %s not found — will use fallback sine tone\n", WAV_PATH);
    }
  } else {
    Serial.println(F("[SD] No card — will use fallback sine tone"));
  }

  // A2DP source — init BT stack but don't connect to anything yet
  a2dp.set_auto_reconnect(false);
  a2dp.set_on_connection_state_changed(conn_state_cb);

  // AVRCP: register which metadata attributes we can serve
  a2dp.set_avrc_metadata_attribute_mask(
    ESP_AVRC_MD_ATTR_TITLE  |
    ESP_AVRC_MD_ATTR_ARTIST |
    ESP_AVRC_MD_ATTR_ALBUM
  );
  a2dp.set_avrc_metadata_rsp_callback(avrc_metadata_cb);

  a2dp.start("", audio_cb);  // "" = no target, just initialise the stack

  // Register our GAP callback on top of the now-running BT stack
  esp_bt_gap_register_callback(gap_cb);
  esp_bt_dev_set_device_name("ESP32-Scout");
  esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);

  Serial.printf("[SCAN] Scanning for %d seconds...\n\n", SCAN_SECS);
  esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, SCAN_SECS, 0);
  enterState(ST_SCAN);
}


// ─── Loop ────────────────────────────────────────────────────────────────────
void loop() {
  uint32_t now = millis();

  switch (state) {

    // ── Wait for GAP inquiry to finish ───────────────────────────────────────
    case ST_SCAN:
      if (scanDone) {
        Serial.println(F("[FSM] Processing audio devices...\n"));
        targetIdx = 0;
        enterState(ST_NEXT);
      }
      break;

    // ── Pick next audio device ────────────────────────────────────────────────
    case ST_NEXT:
      // Log and skip any non-audio devices in sequence
      while (targetIdx < devCount && !devs[targetIdx].isAudio) {
        logDev(devs[targetIdx++]);
      }
      if (targetIdx >= devCount) {
        enterState(ST_DONE);
        break;
      }
      {
        Dev &d = devs[targetIdx];
        Serial.printf("\n[FSM] Device %d/%d  %s  %s%s\n",
          targetIdx + 1, devCount,
          d.mac,
          d.name[0] ? d.name : "unnamed",
          codAudioMinor(d.cod));

        // Prepare audio
        streamActive = false;
        sinePos      = 0;
        if (sdAvailable && SD.exists(WAV_PATH)) {
          wavPlayer.open(WAV_PATH);
        }

        // Attempt A2DP connection
        connected = false;
        a2dp.connect(d.bda);
        enterState(ST_CONNECT);
      }
      break;

    // ── Wait for connection ───────────────────────────────────────────────────
    case ST_CONNECT:
      if (connected) {
        Serial.printf("[FSM] Connected — playing audio for %d ms\n", PLAY_MS);
        // Trigger "Now Playing" notification — car head units will request
        // metadata via AVRCP, our callback responds with TRACK_TITLE etc.
        esp_avrc_tg_send_rn_play_status_change(ESP_AVRC_PLAYBACK_PLAYING);
        devs[targetIdx].connectOk = true;
        streamActive = true;
        enterState(ST_PLAYING);
      } else if (now - stateEnter > CONNECT_TMO_MS) {
        Serial.println(F("[FSM] Connection timed out"));
        wavPlayer.close();
        logDev(devs[targetIdx++]);
        enterState(ST_NEXT);
      }
      break;

    // ── Stream audio ─────────────────────────────────────────────────────────
    case ST_PLAYING: {
      bool wavDone = sdAvailable && wavPlayer.done();
      bool timeDone = (now - stateEnter) >= (uint32_t)PLAY_MS;
      if (wavDone || timeDone) {
        streamActive = false;
        devs[targetIdx].audioPlayed = true;
        wavPlayer.close();
        Serial.println(F("[FSM] Audio done — disconnecting"));
        esp_avrc_tg_send_rn_play_status_change(ESP_AVRC_PLAYBACK_STOPPED);
        a2dp.disconnect();
        enterState(ST_DISC_WAIT);
      }
      break;
    }

    // ── Wait for clean disconnect, then log ───────────────────────────────────
    case ST_DISC_WAIT:
      if (!connected || (now - stateEnter) > (uint32_t)DISC_TMO_MS) {
        logDev(devs[targetIdx++]);
        enterState(ST_NEXT);
      }
      break;

    // ── All done ──────────────────────────────────────────────────────────────
    case ST_DONE: {
      static bool printed = false;
      if (!printed) {
        printed = true;
        int audioCount = 0, hitCount = 0;
        for (int i = 0; i < devCount; i++) {
          if (devs[i].isAudio)    audioCount++;
          if (devs[i].connectOk)  hitCount++;
        }
        Serial.println(F("\n╔══════════════════════════════════╗"));
        Serial.printf( "║  Scan complete                   ║\n");
        Serial.printf( "║  Total devices : %3d             ║\n", devCount);
        Serial.printf( "║  Audio devices : %3d             ║\n", audioCount);
        Serial.printf( "║  Connected     : %3d             ║\n", hitCount);
        Serial.println(F("╚══════════════════════════════════╝"));
        printSpiffsLog();
      }
      delay(10000);
      break;
    }
  }
}
