#include <Arduino.h>
#include <Wire.h>
#include <Preferences.h>
#include <esp_system.h>
#include <esp_attr.h>
#include <esp_bt.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <ArduinoJson.h>
#include "secrets.h"
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Adafruit_SSD1306.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLE2902.h>
#include <atomic>
#include <BLEScan.h>
#include <BLERemoteCharacteristic.h>
#include <freertos/queue.h>
#include <driver/rmt.h>

namespace {
constexpr uint32_t BootIntoPrint = 0x5052494e;
constexpr uint32_t BootIntoWiim = 0x5749494d;
constexpr uint32_t BootIntoHome = 0x434f4646;
RTC_NOINIT_ATTR uint32_t requestedBootMode;
bool wiimOnly;
bool printOnly;
constexpr int RowPins[] = {0, 4, 5, 12};
constexpr int ColumnPins[] = {16, 15, 14, 13};
enum class BrewKey : uint8_t { None, Tare, Toggle, Reset, FreshStart };
constexpr BrewKey BrewKeys[] = {BrewKey::Tare, BrewKey::Toggle,
                               BrewKey::Reset, BrewKey::FreshStart};
constexpr uint8_t TareCommand = 0x01;
constexpr uint8_t StartCommand = 0x04;
constexpr uint8_t StopCommand = 0x05;
constexpr uint8_t ResetCommand = 0x06;
constexpr uint8_t FreshStartCommand = 0x07;
constexpr uint8_t ShutdownCommand = 0x15;
constexpr uint32_t TimerQuietMs = 750;
constexpr uint32_t CommandTimeoutMs = 2500;
constexpr uint32_t StaleMs = 2000;
BLEUUID scaleService((uint16_t)0x0ffe);
BLEUUID weightCharacteristic((uint16_t)0xff11);
BLEUUID commandCharacteristic((uint16_t)0xff12);
Adafruit_SSD1306 display(128, 64, &Wire, -1);
BLEClient *client;
BLERemoteCharacteristic *command;
QueueHandle_t samples;
bool displayReady;
bool haveWeight;
struct Button {
  bool raw = false;
  bool stable = false;
  uint32_t changed = 0;
  bool update(bool pressed, uint32_t now, uint32_t debounceMs = 25) {
    if (raw != pressed) {
      raw = pressed;
      changed = now;
    }
    if (stable == raw || now - changed < debounceMs) return false;
    stable = raw;
    return stable;
  }
};
struct Encoder {
  int pinA, pinB;
  Encoder(int a, int b) : pinA(a), pinB(b) {}
  uint8_t previous = 0;
  int steps = 0;
  int update() {
    const uint8_t state = (digitalRead(pinA) << 1) | digitalRead(pinB);
    constexpr int8_t turns[] = {0, 1, -1, 0, -1, 0, 0, 1,
                                1, 0, 0, -1, 0, -1, 1, 0};
    if ((previous ^ state) == 3) steps = 0;
    steps += turns[(previous << 2) | state];
    previous = state;
    if (abs(steps) < 4) return 0;
    const int direction = steps > 0 ? 1 : -1;
    steps = 0;
    return direction;
  }
};
Encoder leftKnob{25, 26}, rightKnob{33, 32};
Button leftPress, rightPress, keys[4][4];
constexpr int LeftPressPin = 34;
constexpr int RightPressPin = 27;
enum Page { Weight, Flow, Guide, Recipes, History, Setup, Bridge, Scales, Wiim, Rating, Home };
constexpr const char *MenuItems[] = {
    "Manual", "Flow", "Guide", "Recipes", "Brew log", "Brew Setup", "Bridge", "Scale Setup", "WiiM"
};
constexpr int MenuCount = sizeof(MenuItems) / sizeof(MenuItems[0]);
int selected = 0;
int page = Home;
bool menuOpen = false;
uint32_t lastScan;
uint32_t lastRender;
uint32_t sampleTime;
int32_t weightHundredths;
int32_t flowHundredths;
uint32_t timerMs;
uint8_t scaleBattery;
uint32_t lastTimerAdvance;
uint32_t timerCommandAt;
uint32_t stopRequestedAt;
bool timerAdvanced;
bool startPending;
bool stopPending;
bool resetPending;

struct ManualTimer {
  bool running = false;
  uint32_t startedAt = 0;
  uint32_t accumulated = 0;

  uint32_t elapsed(uint32_t now) const {
    return accumulated + (running ? now - startedAt : 0);
  }
  void stop(uint32_t now) {
    accumulated = elapsed(now);
    running = false;
  }
  void resume(uint32_t now) {
    startedAt = now;
    running = true;
  }
  void clear() {
    accumulated = 0;
    running = false;
  }
};

ManualTimer manualTimer;

bool manualView() {
  return page == Weight || page == Flow;
}

bool timerRunning(uint32_t now) {
  return startPending || (timerAdvanced && now - lastTimerAdvance < TimerQuietMs);
}

struct Pour { uint16_t grams; uint16_t seconds; };
struct Recipe {
  const char *name;
  uint8_t dose;
  uint8_t pourCount;
  Pour pours[5];
};
constexpr Recipe Presets[] = {
    {"HOFFMANN ONE-CUP", 15, 5, {{50, 0}, {100, 45}, {150, 70}, {200, 90}, {250, 110}}},
    {"KASUYA 4:6", 20, 5, {{60, 0}, {120, 45}, {180, 90}, {240, 135}, {300, 180}}},
    {"HOFFMANN ULTIMATE", 30, 3, {{60, 0}, {300, 45}, {500, 75}}},
    {"HEDRICK 1-2-1", 18, 2, {{54, 0}, {306, 120}}},
    {"JAPANESE ICED V60", 30, 2, {{90, 0}, {300, 45}}},
};
constexpr uint8_t IcedPreset = 4;
constexpr int MinDose = 5, MaxDose = 60;
constexpr int DigitPositions[] = {0, 1, 2, 4, 5, 6, 8, 9, 10};
constexpr int TareKey = 3, RunKey = 7, ResetKey = 11;
constexpr int BackKey = 12, UpKey = 13, DownKey = 14, EnterKey = 15;
constexpr uint16_t keyBit(int key) { return uint16_t(1u << key); }
bool choosingRecipe;
int recipeCursor;
bool scaleRestartPending;
uint32_t scaleResetAt;
uint16_t digitLights(int count) {
  uint16_t mask = 0;
  for (int i = 0; i < count; ++i) mask |= keyBit(DigitPositions[i]);
  return mask;
}
constexpr int PresetCount = sizeof(Presets) / sizeof(Presets[0]);
constexpr uint8_t LogCapacity = 24;
constexpr const char *TasteNames[] = {"Dry", "Bitter", "Sour", "Thin", "Balanced"};
struct BrewRecord {
  uint16_t durationSeconds;
  uint16_t waterTenths;
  uint16_t grinderClicks;
  uint8_t coffee;
  uint8_t taste;
};
struct LegacyBrews {
  uint32_t version;
  uint8_t next;
  uint8_t count;
  uint8_t coffee;
  uint8_t reserved;
  uint16_t grinderClicks;
  BrewRecord records[LogCapacity];
};
struct SavedBrewsV2 : LegacyBrews {
  uint8_t recipeBySlot[LogCapacity] = {};
};
struct SavedBrews : SavedBrewsV2 {
  uint8_t doseByPreset[PresetCount] = {};
  uint8_t doseBySlot[LogCapacity] = {};
};
Preferences preferences;
SavedBrews saved{};
uint8_t brewRecipe;
uint8_t brewDose;

bool storageReady;
bool brewActive;
bool brewStarting;
constexpr uint32_t RestartHoldMs = 1000;
bool restartArmed;
uint32_t restartPressedAt;
const Recipe &currentRecipe() {
  return Presets[(brewActive || brewStarting) ? brewRecipe : saved.reserved];
}
uint8_t selectedDose() {
  const uint8_t id = saved.reserved;
  return saved.doseByPreset[id] ? saved.doseByPreset[id] : Presets[id].dose;
}

uint8_t currentDose() {
  return (brewActive || brewStarting) ? brewDose : selectedDose();
}

uint16_t scaleGrams(uint16_t grams, uint8_t dose, uint8_t originalDose) {
  return (uint32_t(grams) * dose + originalDose / 2) / originalDose;
}

uint16_t pourTarget(const Recipe &recipe, int step) {
  return scaleGrams(recipe.pours[step].grams, currentDose(), recipe.dose);
}

uint16_t brewGrinderClicks;
uint8_t brewCoffee;
uint32_t brewStart;
uint32_t brewRequestedAt;
uint32_t offHeldAt;
bool offHeld;
bool offSent;
int32_t brewWaterHundredths;
int32_t pourStartHundredths;
int pourIndex;
bool pourComplete;
int historyIndex;
bool editGrind;
const char *notice;
uint32_t noticeAt;

void showNotice(const char *message, uint32_t now) {
  notice = message;
  noticeAt = now;
}

struct WiimSettings {
  char ssid[33];
  char password[65];
  char ip[16];
};
WiimSettings wiimSettings{};
constexpr uint8_t WiimSpeakerCount = 3;
struct WiimSpeaker {
  char name[15];
  char ip[16];
};
struct WiimSpeakers {
  WiimSpeaker slots[WiimSpeakerCount];
  uint8_t selected;
};
WiimSpeakers wiimSpeakers{};
bool wiimSpeakerPicker;
bool wiimPresetPicker;
constexpr int WiimPresetCount = 9;
constexpr int WiimPresetRows = 4;
constexpr int WiimPresetNameLength = 18;
char wiimPresetNames[WiimPresetCount][WiimPresetNameLength + 1];
bool wiimPresetListPending;
bool wiimPresetListReady;
int wiimPresetCursor;

const char *wiimSpeakerIp(uint8_t slot) {
  const char *ip = wiimSpeakers.slots[slot].ip;
  return !ip[0] && slot == 0 ? wiimSettings.ip : ip;
}

const char *wiimSpeakerName(uint8_t slot) {
  const char *name = wiimSpeakers.slots[slot].name;
  return name[0] ? name : "Speaker 1";
}
bool wiimWifiOn;
char wiimSerialLine[128];
size_t wiimSerialLength;
bool wiimSerialOverflow;

constexpr int WiimVolumeStep = 5;
constexpr int WiimMaxVolume = 100;
constexpr int WiimMaxVolumeSteps = WiimMaxVolume / WiimVolumeStep;
constexpr uint32_t WiimVolumeBurstMs = 140;
constexpr uint32_t WiimCommandGapMs = 200;
constexpr uint32_t WiimStatusIntervalMs = 12000;
enum class WiimAction : uint8_t { Idle, Preset, Toggle, Volume, Status, Print, PresetList };
enum class PrintFeedback : uint8_t { Off, Success, Neutral, Error };
PrintFeedback printFeedback;
uint32_t printFeedbackAt;
bool printPending;
uint32_t printRequestedAt;
struct WiimRequest {
  WiimAction action;
  int value;
  char ip[16];
};

struct WiimResult {
  const char *notice;
  int volume;
  PrintFeedback print;
  char names[WiimPresetCount][WiimPresetNameLength + 1];
};

QueueHandle_t wiimRequests;
QueueHandle_t wiimResults;
WiimAction wiimInFlight = WiimAction::Idle;
int wiimPendingPreset;
int wiimPendingVolume;
bool wiimPendingToggle;
bool wiimShowResult;
uint32_t wiimVolumeTapAt;
uint32_t wiimNextCommandAt;
uint32_t wiimLastStatusAt;
int wiimDisplayVolume = -1;
bool wiimStatusAttempted;


bool privateWiimIp(const IPAddress &ip) {
  return ip[0] == 10 || (ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31) ||
         (ip[0] == 192 && ip[1] == 168);
}

bool saveWiimSpeakers(const WiimSpeakers &next);
bool saveWiimSpeakers(const WiimSpeakers &next) {
  if (!storageReady || preferences.putBytes("wiimSpeakers", &next, sizeof(next)) != sizeof(next))
    return false;
  wiimSpeakers = next;
  return true;
}

void configureWiimSpeaker(char *fields) {
  char *name = strchr(fields, '\t');
  char *ip = name ? strchr(name + 1, '\t') : nullptr;
  bool savedSpeaker = false;
  IPAddress address;
  if (name && ip) {
    *name++ = '\0';
    *ip++ = '\0';
    const int slot = fields[0] - '1';
    if (strlen(fields) == 1 && slot >= 0 && slot < WiimSpeakerCount &&
        *name && strlen(name) < sizeof(WiimSpeaker::name) &&
        strlen(ip) < sizeof(WiimSpeaker::ip) && address.fromString(ip) &&
        privateWiimIp(address)) {
      WiimSpeakers next = wiimSpeakers;
      strcpy(next.slots[slot].name, name);
      strcpy(next.slots[slot].ip, ip);
      savedSpeaker = saveWiimSpeakers(next);
    }
  }
  if (savedSpeaker) {
    wiimDisplayVolume = -1;
    wiimStatusAttempted = false;
    wiimPendingVolume = wiimPendingPreset = 0;
    wiimPendingToggle = false;
  }
  Serial.println(savedSpeaker ? "SPEAKER SAVED" : "SPEAKER CONFIG ERROR");
}

void readWiimSettings() {
  // Accept provisioning only on the WiiM page, over the USB serial port.
  while (Serial.available()) {
    const char ch = Serial.read();
    if (ch != '\n') {
      if (wiimSerialLength + 1 < sizeof(wiimSerialLine)) wiimSerialLine[wiimSerialLength++] = ch;
      else wiimSerialOverflow = true;
      continue;
    }
    wiimSerialLine[wiimSerialLength] = '\0';
    if (!wiimSerialOverflow && strncmp(wiimSerialLine, "SPEAKER\t", 8) == 0) {
      configureWiimSpeaker(wiimSerialLine + 8);
    } else if (!wiimSerialOverflow && strncmp(wiimSerialLine, "WIIM\t", 5) == 0) {
      char *ssid = wiimSerialLine + 5;
      char *password = strchr(ssid, '\t');
      char *ip = password ? strchr(password + 1, '\t') : nullptr;
      WiimSettings next{};
      IPAddress address;
      bool savedWiim = false;
      if (password && ip) {
        *password++ = '\0';
        *ip++ = '\0';
        if (*ssid && strlen(ssid) < sizeof(next.ssid) &&
            strlen(password) < sizeof(next.password) && strlen(ip) < sizeof(next.ip) &&
            address.fromString(ip) && privateWiimIp(address)) {
          strcpy(next.ssid, ssid);
          strcpy(next.password, password);
          strcpy(next.ip, ip);
          savedWiim = storageReady &&
              preferences.putBytes("wiim", &next, sizeof(next)) == sizeof(next);
          if (savedWiim) {
            wiimSettings = next;
            if (wiimWifiOn) WiFi.mode(WIFI_OFF);
            wiimWifiOn = false;
          }
        }
      }
      Serial.println(savedWiim ? "WIIM SAVED" : "WIIM CONFIG ERROR");
    }
    memset(wiimSerialLine, 0, sizeof(wiimSerialLine));
    wiimSerialLength = 0;
    wiimSerialOverflow = false;
  }
}

int wiimRequest(const char *ip, const char *commandText, String &body) {
  body = "";
  WiFiClientSecure socket;
  socket.setInsecure(); // The WiiM local endpoint uses a device certificate.
  socket.setHandshakeTimeout(6);
  IPAddress target;
  if (!target.fromString(ip) || !privateWiimIp(target)) return 0;

  // Retry only a failed connection. No HTTP command has been sent yet.
  for (int attempt = 1; !socket.connected(); ++attempt) {
    if (WiFi.status() != WL_CONNECTED) return 0;
    if (socket.connect(target, 443, 5000)) break;
    char detail[96]{};
    const int error = socket.lastError(detail, sizeof(detail));
    Serial.printf("WiiM TLS attempt %d to %s failed: %d %s; WiFi=%d RSSI=%ld heap=%u\r\n",
                  attempt, ip, error, detail, WiFi.status(), long(WiFi.RSSI()), ESP.getFreeHeap());
    socket.stop();
    if (attempt == 2) return 0;
    vTaskDelay(pdMS_TO_TICKS(200));
  }

  HTTPClient http;
  http.setConnectTimeout(5000);
  http.setTimeout(3500);
  http.setReuse(false);
  const String url = String("https://") + ip + "/httpapi.asp?command=" + commandText;
  if (!http.begin(socket, url)) return 0;
  const int status = http.GET();
  if (status == 200) body = http.getString();
  http.end();
  body.trim();
  if (status != 200) Serial.printf("WiiM %s: HTTP/client status %d\r\n", commandText, status);
  return status;
}

WiimResult printMorningReport();
WiimResult printMorningReport() {
  if (!PRINT_TOKEN[0] || strcmp(PRINT_TOKEN, "PUT_TOKEN_HERE") == 0)
    return {"Set print token", -1, PrintFeedback::Error};
  if (WiFi.status() != WL_CONNECTED)
    return {"Print: WiFi offline", -1, PrintFeedback::Error};
  IPAddress target(0, 0, 0, 0);
  if (MDNS.begin("deepdeck-print")) {
    target = MDNS.queryHost("report-mini", 1500);
    MDNS.end();
  }
  if (!privateWiimIp(target)) {
    if (!target.fromString(PRINT_FALLBACK_IP) || !privateWiimIp(target))
      return {"Report host not found", -1, PrintFeedback::Error};
  }
  WiFiClient socket;
  HTTPClient http;
  http.setConnectTimeout(5000);
  http.setTimeout(5000);
  http.setReuse(false);
  const String url = String("http://") + target.toString() + ":8788/print";
  if (!http.begin(socket, url)) return {"Print connection err", -1, PrintFeedback::Error};
  http.addHeader("X-Print-Token", PRINT_TOKEN);
  http.addHeader("Content-Length", "0");
  const int response = http.POST(static_cast<uint8_t *>(nullptr), 0);
  http.end();
  Serial.printf("Morning report HTTP/client status %d\r\n", response);
  switch (response) {
    case 202: return {"Report printing", -1, PrintFeedback::Success};
    case 409: case 429: return {"Printing / recent", -1, PrintFeedback::Neutral};
    case 403: return {"Bad print token", -1, PrintFeedback::Error};
    default: return {"Report print failed", -1, PrintFeedback::Error};
  }
}

void finishPrint(const char *message, PrintFeedback feedback, uint32_t now);
void finishPrint(const char *message, PrintFeedback feedback, uint32_t now) {
  showNotice(message, now);
  printFeedback = feedback;
  printFeedbackAt = now;
}

WiimResult readWiimPresets(const char *ip);
WiimResult readWiimPresets(const char *ip) {
  WiimResult result{};
  result.volume = -1;
  String body;
  if (wiimRequest(ip, "getPresetInfo", body) != 200) {
    result.notice = "Preset request failed";
    return result;
  }
  StaticJsonDocument<256> filter;
  filter["preset_list"][0]["number"] = true;
  filter["preset_list"][0]["name"] = true;
  DynamicJsonDocument document(4096);
  if (deserializeJson(document, body, DeserializationOption::Filter(filter)) ||
      !document["preset_list"].is<JsonArray>()) {
    result.notice = "Preset list unreadable";
    return result;
  }
  for (JsonObject preset : document["preset_list"].as<JsonArray>()) {
    const int number = preset["number"].as<int>();
    if (number < 1 || number > WiimPresetCount) continue;
    const char *name = preset["name"] | "";
    size_t length = 0;
    for (const unsigned char *c = reinterpret_cast<const unsigned char *>(name);
         *c && length < WiimPresetNameLength; ++c) {
      if ((*c & 0xc0) == 0x80) continue; // Skip UTF-8 continuation bytes.
      result.names[number - 1][length++] = *c >= 32 && *c <= 126 ? char(*c) : '?';
    }
    if (!length) strcpy(result.names[number - 1], "(unnamed)");
  }
  return result;
}

WiimResult runWiimRequest(const WiimRequest &job);
WiimResult runWiimRequest(const WiimRequest &job) {
  if (job.action == WiimAction::Print) return printMorningReport();
  if (job.action == WiimAction::PresetList) return readWiimPresets(job.ip);
  char commandText[40];
  String response;
  int volume = -1;
  if (job.action == WiimAction::Preset) {
    snprintf(commandText, sizeof(commandText), "MCUKeyShortClick:%d", job.value);
  } else if (job.action == WiimAction::Toggle) {
    strcpy(commandText, "setPlayerCmd:onepause");
  } else {
    if (wiimRequest(job.ip, "getPlayerStatus", response) != 200)
      return {"WiiM status failed", -1};
    int pos = response.indexOf("\"vol\"");
    pos = pos >= 0 ? response.indexOf(':', pos) : -1;
    if (pos >= 0) {
      ++pos;
      while (pos < int(response.length()) &&
             (isSpace(response[pos]) || response[pos] == '"')) ++pos;
    }
    if (pos < 0 || !isDigit(response[pos])) return {"No WiiM volume data", -1};
    const int current = constrain(int(response.substring(pos).toInt()), 0, WiimMaxVolume);
    if (job.action == WiimAction::Status) return {nullptr, current};
    volume = constrain(current + job.value * WiimVolumeStep, 0, WiimMaxVolume);
    if (volume == current) return {"Volume at limit", current};
    snprintf(commandText, sizeof(commandText), "setPlayerCmd:vol:%d", volume);
  }
  const int status = wiimRequest(job.ip, commandText, response);
  if (status == 200 && response.equalsIgnoreCase("OK")) return {"WiiM command sent", volume};
  if (status == 200) {
    Serial.printf("WiiM %s: unexpected reply %.80s\r\n", commandText, response.c_str());
    return {"WiiM reply unconfirmed", -1};
  }
  return {status <= 0 ? "WiiM no confirmation" : "WiiM HTTP error", -1};
}

void wiimWorker(void *) {
  WiimRequest job{};
  for (;;) {
    if (xQueueReceive(wiimRequests, &job, portMAX_DELAY) == pdTRUE) {
      const WiimResult result = runWiimRequest(job);
      xQueueOverwrite(wiimResults, &result);
    }
  }
}

void updateWiim() {
  const bool open = page == Wiim && !menuOpen && !brewActive && !brewStarting;
  const uint32_t now = millis();
  WiimResult result{};
  if (wiimResults && xQueueReceive(wiimResults, &result, 0) == pdTRUE) {
    const WiimAction completed = wiimInFlight;
    wiimInFlight = WiimAction::Idle;
    wiimNextCommandAt = now + WiimCommandGapMs;
    if (open && wiimShowResult) {
      if (completed == WiimAction::Status || completed == WiimAction::Volume) {
        if (result.volume >= 0) wiimDisplayVolume = result.volume;
        wiimStatusAttempted = completed == WiimAction::Status || result.volume >= 0;
        wiimLastStatusAt = now;
      } else if (completed == WiimAction::Preset) {
        wiimStatusAttempted = false;
      }
      if (completed == WiimAction::PresetList && wiimPresetPicker) {
        wiimPresetListReady = result.notice == nullptr;
        memcpy(wiimPresetNames, result.names, sizeof(wiimPresetNames));
      }
      if (completed == WiimAction::Print) finishPrint(result.notice, result.print, now);
      else if (completed != WiimAction::Status && result.notice &&
               (completed != WiimAction::PresetList || wiimPresetPicker)) showNotice(result.notice, now);
    }
  }
  if (!open) {
    if (wiimWifiOn) WiFi.mode(WIFI_OFF);
    wiimWifiOn = false;
    wiimShowResult = false;
    wiimDisplayVolume = -1;
    wiimStatusAttempted = false;
    wiimPendingPreset = wiimPendingVolume = 0;
    wiimPendingToggle = false;
    wiimSerialLength = 0;
    wiimSerialOverflow = false;
    while (Serial.available()) Serial.read();
    return;
  }
  if (wiimInFlight != WiimAction::Idle) return;
  readWiimSettings();
  if (WiFi.status() != WL_CONNECTED) {
    wiimDisplayVolume = -1;
    wiimStatusAttempted = false;
  }
  if (!wiimWifiOn && wiimSettings.ssid[0]) {
    WiFi.persistent(false);
    Serial.printf("WiiM starting WiFi; free heap=%u\r\n", ESP.getFreeHeap());
    if (!WiFi.mode(WIFI_STA)) {
      showNotice("WiFi startup failed", now);
      wiimWifiOn = true; // Back exits this session before another attempt.
      Serial.println("WiiM station mode failed");
      return;
    }
    WiFi.setAutoReconnect(true);
    Serial.println("WiiM starting network join");
    WiFi.begin(wiimSettings.ssid, wiimSettings.password);
    Serial.printf("WiiM network join requested; free heap=%u\r\n", ESP.getFreeHeap());
    wiimWifiOn = true;
  }
  if (printPending) {
    if (!wiimSettings.ssid[0] || !wiimRequests || now - printRequestedAt >= 12000) {
      printPending = false;
      finishPrint("Print: WiFi offline", PrintFeedback::Error, now);
    } else if (WiFi.status() == WL_CONNECTED) {
      const WiimRequest job{WiimAction::Print, 0, {}};
      if (xQueueSend(wiimRequests, &job, 0) == pdTRUE) {
        printPending = false;
        wiimInFlight = WiimAction::Print;
        wiimShowResult = true;
        showNotice("Sending report...", now);
      }
    }
    return;
  }
  if (printOnly || wiimSpeakerPicker || !wiimSpeakerIp(wiimSpeakers.selected)[0] ||
      !wiimRequests || WiFi.status() != WL_CONNECTED ||
      int32_t(now - wiimNextCommandAt) < 0) return;

  WiimRequest job{};
  if (wiimPresetPicker && wiimPresetListPending) {
    job.action = WiimAction::PresetList;
    wiimPresetListPending = false;
  } else if (wiimPendingPreset) {
    job.action = WiimAction::Preset;
    job.value = wiimPendingPreset;
    wiimPendingPreset = 0;
  } else if (wiimPendingToggle) {
    job.action = WiimAction::Toggle;
    wiimPendingToggle = false;
  } else if (wiimPendingVolume && now - wiimVolumeTapAt >= WiimVolumeBurstMs) {
    job.action = WiimAction::Volume;
    job.value = wiimPendingVolume;
    wiimPendingVolume = 0;
  } else if (!wiimPresetPicker && !wiimPendingVolume &&
             (!wiimStatusAttempted || now - wiimLastStatusAt >= WiimStatusIntervalMs)) {
    job.action = WiimAction::Status;
  } else {
    return;
  }
  strcpy(job.ip, wiimSpeakerIp(wiimSpeakers.selected));
  if (xQueueSend(wiimRequests, &job, 0) == pdTRUE) {
    wiimInFlight = job.action;
    wiimShowResult = true;
    if (job.action != WiimAction::Status) notice = nullptr;
  }
}

void controlWiim(int preset, bool enter, int delta, uint32_t now) {
  if (!preset && !enter && !delta) return;
  if (!wiimRequests) {
    showNotice("WiiM task unavailable", now);
    return;
  }
  if (WiFi.status() != WL_CONNECTED) {
    showNotice(wiimSettings.ssid[0] ? "WiFi connecting" : "USB setup needed", now);
    return;
  }
  if (preset) {
    wiimPendingPreset = preset;
  } else if (enter) {
    if (wiimInFlight != WiimAction::Toggle) wiimPendingToggle = true;
  } else {
    wiimPendingVolume = constrain(wiimPendingVolume + delta, -WiimMaxVolumeSteps, WiimMaxVolumeSteps);
    wiimVolumeTapAt = now;
  }
}

bool saveBrews() {
  return storageReady && preferences.putBytes("brews", &saved, sizeof(saved)) == sizeof(saved);
}

int logSlot(int index) {
  return (saved.next + LogCapacity - 1 - index) % LogCapacity;
}

BrewRecord &recordFromNewest(int index) {
  return saved.records[logSlot(index)];
}

uint8_t historyDose(int index) {
  const int slot = logSlot(index);
  const uint8_t dose = saved.doseBySlot[slot];
  return dose ? dose : Presets[saved.recipeBySlot[slot]].dose;
}

void addBrew(uint32_t now) {
  SavedBrews previous = saved;
  BrewRecord &record = saved.records[saved.next];
  record = {uint16_t(min(65535UL, (now - brewStart) / 1000UL)),
            uint16_t(constrain(brewWaterHundredths / 10, 0, 65535)),
            brewGrinderClicks, brewCoffee, 0};
  saved.recipeBySlot[saved.next] = brewRecipe;
  saved.doseBySlot[saved.next] = brewDose;
  saved.next = (saved.next + 1) % LogCapacity;
  if (saved.count < LogCapacity) ++saved.count;
  if (saveBrews()) {
    historyIndex = 0;
    page = History;
    menuOpen = false;
    showNotice("Brew saved", now);
  } else {
    saved = previous;
    showNotice("Save failed: retry", now);
  }
}

const char *grindHint(const BrewRecord &record) {
  if (!record.taste) return "ENTER: Rate latest";
  if (record.taste & 8) return "Check dose / ratio";
  if (record.taste == 16) return "Keep this setting";
  if (record.taste & 16) return "Hold grind";
  for (int i = 1; i < saved.count; ++i) {
    const BrewRecord &baseline = recordFromNewest(i);
    if (saved.recipeBySlot[logSlot(i)] != saved.recipeBySlot[logSlot(0)] ||
        historyDose(i) != historyDose(0) || baseline.coffee != record.coffee || baseline.taste != 16 ||
        abs(int(baseline.waterTenths) - int(record.waterTenths)) > 30) continue;
    int difference = int(record.durationSeconds) - int(baseline.durationSeconds);
    if ((record.taste & 3) && !(record.taste & 4) && difference >= 15) return "Try 1 click coarser";
    if (record.taste == 4 && difference <= -15) return "Try 1 click finer";
    break;
  }
  return "Hold grind";
}

void updateBrew(uint32_t now, bool live) {
  if (brewStarting) {
    if (live && sampleTime - brewRequestedAt < 2500 &&
        abs(weightHundredths) <= 100) {
      brewStarting = false;
      brewActive = true;
      brewGrinderClicks = saved.grinderClicks;
      brewCoffee = saved.coffee;
      brewStart = sampleTime;
      brewWaterHundredths = 0;
      pourStartHundredths = 0;
      pourIndex = 0;
      pourComplete = false;
    } else if (now - brewRequestedAt >= 2500) {
      brewStarting = false;
      showNotice("Tare timeout: retry", now);
    }
  }
  if (!brewActive || !live) return;
  brewWaterHundredths = weightHundredths;
  const Recipe &recipe = currentRecipe();
  if (brewWaterHundredths >= pourTarget(recipe, pourIndex) * 100) pourComplete = true;
  if (pourComplete && pourIndex + 1 < recipe.pourCount &&
      now - brewStart >= uint32_t(recipe.pours[pourIndex + 1].seconds) * 1000) {
    ++pourIndex;
    pourStartHundredths = brewWaterHundredths;
    pourComplete = brewWaterHundredths >= pourTarget(recipe, pourIndex) * 100;
  }
}

struct WeightSample {
  int32_t hundredths;
  uint32_t receivedAt;
  int32_t flow;
  uint32_t timer;
  uint8_t battery;
};

void receiveWeight(BLERemoteCharacteristic *, uint8_t *data, size_t len, bool) {
  if (len != 20 || data[0] != 0x03 || data[1] != 0x0b) return;
  uint8_t checksum = 0;
  for (size_t i = 0; i < len - 1; ++i) checksum ^= data[i];
  const uint8_t sign = data[6];
  if (checksum != data[len - 1] ||
      (sign != '+' && sign != '-' && sign != ' ' && sign != 0)) return;
  int32_t magnitude = (int32_t(data[7]) << 16) |
                      (int32_t(data[8]) << 8) | data[9];
  int32_t flow = (int32_t(data[11]) << 8) | data[12];
  if (data[10] == '-') flow = -flow;
  uint32_t timer = (uint32_t(data[2]) << 16) | (uint32_t(data[3]) << 8) | data[4];
  WeightSample sample{sign == '-' ? -magnitude : magnitude, millis(), flow, timer, uint8_t(min(int(data[13]), 100))};
  xQueueOverwrite(samples, &sample);
}

constexpr const char *ScaleLabels[] = {"POUROVER", "ESPRESSO", "MINI"};
constexpr int ScaleCount = sizeof(ScaleLabels) / sizeof(ScaleLabels[0]);
constexpr uint8_t AutoScale = 255;
struct ScaleSlots {
  uint8_t active = AutoScale;
  uint8_t address[ScaleCount][6]{};
};
ScaleSlots scaleSlots;
int enrollingScale = -1;

bool scaleRegistered(int slot) {
  for (uint8_t octet : scaleSlots.address[slot]) if (octet) return true;
  return false;
}

bool saveScaleSlots(const ScaleSlots &next) {
  if (!storageReady || preferences.putBytes("scaleSlots", &next, sizeof(next)) != sizeof(next))
    return false;
  scaleSlots = next;
  return true;
}

bool isScaleCandidate(BLEAdvertisedDevice &device) {
  String name = device.getName().c_str();
  name.toLowerCase();
  return device.isAdvertisingService(scaleService) || name.startsWith("bookoo") ||
         name.indexOf("themis") >= 0;
}

bool connectScale() {
  BLEScan *scan = BLEDevice::getScan();
  BLEScanResults results = scan->start(3, false);
  const int slot = enrollingScale;
  enrollingScale = -1;
  if (slot >= 0) {
    int count = 0;
    for (int i = 0; i < results.getCount(); ++i) {
      auto device = results.getDevice(i);
      if (isScaleCandidate(device)) ++count;
    }
    if (count != 1) {
      scan->clearResults();
      showNotice(count ? "Leave one scale on" : "No scale: retry", millis());
      return false;
    }
  }
  for (int i = 0; i < results.getCount(); ++i) {
    auto device = results.getDevice(i);
    if (!isScaleCandidate(device)) continue;
    auto address = device.getAddress();
    if (slot < 0 && scaleSlots.active != AutoScale &&
        memcmp(scaleSlots.address[scaleSlots.active], *address.getNative(), 6) != 0) continue;
    if (slot >= 0) {
      for (int other = 0; other < ScaleCount; ++other) {
        if (other != slot && scaleRegistered(other) &&
            memcmp(scaleSlots.address[other], *address.getNative(), 6) == 0) {
          scan->clearResults();
          showNotice("Already assigned", millis());
          return false;
        }
      }
    }
    Serial.printf("Trying %s\n", device.toString().c_str());
    if (!client->connect(&device)) continue;
    BLERemoteService *service = client->getService(scaleService);
    auto *weight = service ? service->getCharacteristic(weightCharacteristic) : nullptr;
    auto *control = service ? service->getCharacteristic(commandCharacteristic) : nullptr;
    if (weight && weight->canNotify() && control &&
        (control->canWrite() || control->canWriteNoResponse())) {
      if (slot >= 0) {
        ScaleSlots next = scaleSlots;
        next.active = slot;
        memcpy(next.address[slot], *address.getNative(), 6);
        if (!saveScaleSlots(next)) {
          client->disconnect();
          scan->clearResults();
          showNotice("Scale save failed", millis());
          return false;
        }
        showNotice("Scale saved", millis());
      }
      xQueueReset(samples);
      command = control;
      weight->registerForNotify(receiveWeight);
      scan->clearResults();
      Serial.println("BOOKOO connected");
      return true;
    }
    client->disconnect();
    break;
  }
  scan->clearResults();
  if (slot >= 0) showNotice("Cannot pair: retry", millis());
  return false;
}

void sendCommand(uint8_t action);

constexpr uint32_t BridgeFreshMs = 750;
constexpr uint32_t BridgeTareMs = 1800;
constexpr uint16_t NoPeer = 0xffff;
constexpr char LunarName[] = "LUNAR-900001";
constexpr char LunarService[] = "49535343-fe7d-4ae5-8fa9-9fafd205e455";
constexpr char LunarNotify[] = "49535343-1e4d-4bd9-ba61-23c647249616";
constexpr char LunarWrite[] = "49535343-8841-43f4-a8d4-ecbe34729bb3";
enum class PeerEventType : uint8_t { Connect, Disconnect, Write, Subscribe };
struct PeerEvent {
  PeerEventType kind;
  uint16_t peer;
  uint8_t length;
  uint8_t bytes[32];
  uint8_t channel;
};
QueueHandle_t peerEvents;
std::atomic<bool> peerEventLost{false};
BLEServer *lunarServer;
struct LunarChannel {
  BLECharacteristic *characteristic;
  BLE2902 *descriptor;
  bool subscribed;
  esp_gatt_if_t interface;
};
LunarChannel lunarChannels[3];
uint8_t lunarWriteChannel(const BLECharacteristic *characteristic) {
  for (uint8_t i = 0; i < 3; ++i) {
    if (lunarChannels[i].characteristic == characteristic) return i;
  }
  return 3;
}
BLEAdvertising *lunarAdvertising;
uint16_t lunarPeer = NoPeer;
bool bridgeAdvertised;
bool bridgeWasReady;
uint32_t bridgeNextAdvertiseAt;
bool bridgeDisconnecting;
bool bridgeStreaming;
bool bridgeTarePending;
uint32_t bridgeTareAt;
uint32_t bridgeLastSample;
bool bridgeSentSample;

void queuePeerEvent(const PeerEvent &event) {
  if (xQueueSend(peerEvents, &event, 0) != pdTRUE) peerEventLost = true;
}

class LunarPeerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer *, esp_ble_gatts_cb_param_t *param) override {
    queuePeerEvent({PeerEventType::Connect, param->connect.conn_id, 0, {}});
  }
  void onDisconnect(BLEServer *, esp_ble_gatts_cb_param_t *param) override {
    queuePeerEvent({PeerEventType::Disconnect, param->disconnect.conn_id, 0, {}});
  }
};

class LunarWriteCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *characteristic, esp_ble_gatts_cb_param_t *param) override {
    PeerEvent event{PeerEventType::Write, param->write.conn_id, 0, {}};
    event.channel = lunarWriteChannel(characteristic);
    const auto value = characteristic->getValue();
    if (value.empty() || value.size() > sizeof(event.bytes)) return;
    event.length = value.size();
    memcpy(event.bytes, value.data(), event.length);
    queuePeerEvent(event);
  }
};

void logBridgeGap(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *data) {
  switch (event) {
    case ESP_GAP_BLE_ADV_DATA_RAW_SET_COMPLETE_EVT:
      Serial.printf("Bridge advertisement data status=%d\n", data->adv_data_raw_cmpl.status);
      break;
    case ESP_GAP_BLE_SCAN_RSP_DATA_RAW_SET_COMPLETE_EVT:
      Serial.printf("Bridge scan response status=%d\n", data->scan_rsp_data_raw_cmpl.status);
      break;
    case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
      Serial.printf("Bridge advertising start status=%d\n", data->adv_start_cmpl.status);
      break;
    case ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT:
      Serial.printf("Bridge advertising stop status=%d\n", data->adv_stop_cmpl.status);
      break;
    default:
      break;
  }
}

void initLunarBridge() {
  peerEvents = xQueueCreate(12, sizeof(PeerEvent));
  if (!peerEvents) return;
  lunarServer = BLEDevice::createServer();
  static LunarPeerCallbacks peerCallbacks;
  lunarServer->setCallbacks(&peerCallbacks);
  constexpr auto writeNotify = BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_NOTIFY;
  constexpr auto writeBoth = BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR;
  auto *combined = lunarServer->createService("49535343-c9d0-cc83-a44a-6fe238d06d33");
  lunarChannels[0].characteristic = combined->createCharacteristic(
      "49535343-aca3-481c-91ec-d85e28a60318", writeNotify);
  auto *service = lunarServer->createService(LunarService);
  lunarChannels[1].characteristic = service->createCharacteristic(LunarNotify, writeNotify);
  auto *write = service->createCharacteristic(LunarWrite, writeBoth);
  lunarChannels[2].characteristic = service->createCharacteristic(
      "49535343-4c8a-39b3-2f49-511cff073b7e", writeBoth | BLECharacteristic::PROPERTY_NOTIFY);
  static LunarWriteCallbacks writeCallbacks;
  for (auto &channel : lunarChannels) {
    channel.descriptor = new BLE2902();
    channel.characteristic->addDescriptor(channel.descriptor);
    channel.characteristic->setCallbacks(&writeCallbacks);
  }
  write->setCallbacks(&writeCallbacks);
  combined->start();
  service->start();
  BLEDevice::setCustomGattsHandler([](esp_gatts_cb_event_t event, esp_gatt_if_t interface,
                                     esp_ble_gatts_cb_param_t *param) {
    if (event != ESP_GATTS_WRITE_EVT || param->write.is_prep || param->write.len != 2) return;
    for (uint8_t i = 0; i < 3; ++i) {
      if (param->write.handle == lunarChannels[i].descriptor->getHandle()) {
        queuePeerEvent({PeerEventType::Subscribe, param->write.conn_id, 1,
                        {uint8_t(param->write.value[0] & 1), interface}, i});
        return;
      }
    }
  });
  BLEDevice::setCustomGapHandler(logBridgeGap);
  lunarAdvertising = BLEDevice::getAdvertising();
  BLEAdvertisementData advertisement;
  advertisement.setFlags(0x06);
  advertisement.setName(LunarName);
  // nRF Connect shows company ID 0x4242 followed by bytes 0x30, 0x31.
  advertisement.setManufacturerData(std::string("\x42\x42\x30\x31", 4));
  lunarAdvertising->setAdvertisementData(advertisement);
}

void notifyLunar(uint8_t opcode, const uint8_t *payload, size_t length) {
  uint8_t frame[20] = {0xef, 0xdd, opcode};
  for (size_t i = 0; i < length; ++i) {
    frame[3 + i] = payload[i];
    frame[3 + length + (i & 1)] += payload[i];
  }
  for (const auto &channel : lunarChannels) {
    if (!channel.subscribed) continue;
    const auto result = esp_ble_gatts_send_indicate(
        channel.interface, lunarPeer, channel.characteristic->getHandle(),
        length + 5, frame, false);
    if (result != ESP_OK) Serial.printf("Lunar TX failed: %s\r\n", esp_err_to_name(result));
  }
}

void endBridgeLink() {
  if (bridgeAdvertised) {
    lunarAdvertising->stop();
    bridgeAdvertised = false;
  }
  if (lunarPeer != NoPeer && !bridgeDisconnecting) {
    bridgeDisconnecting = true;
    lunarServer->disconnect(lunarPeer);
  }
  bridgeStreaming = bridgeTarePending = bridgeSentSample = false;
}

void handleLunarWrite(const PeerEvent &event) {
  size_t start = 0;
  while (event.length - start >= 6) {
    const uint8_t *frame = event.bytes + start;
    if (frame[0] != 0xef || frame[1] != 0xdd) return;
    Serial.printf("Lunar RX opcode %02x\n", frame[2]);
    size_t length;
    switch (frame[2]) {
      case 0: case 13: length = 2; break;
      case 4: length = 1; break;
      case 11: length = 15; break;
      case 12: length = frame[3]; break;
      case 38: length = 3; break;
      default: return;
    }
    if (length == 0 || length + 5 > event.length - start) return;
    uint8_t sum[2] = {};
    for (size_t i = 0; i < length; ++i) sum[i & 1] += frame[3 + i];
    if (sum[0] != frame[3 + length] || sum[1] != frame[4 + length]) return;
    switch (frame[2]) {
      case 11: {
        const uint8_t settings[] = {9, scaleBattery, 2, 16, 1, 0, 1, 1, 0};
        notifyLunar(8, settings, sizeof(settings));
        break;
      }
      case 12:
        break;
      case 4:
        if (frame[3] == 0 && !bridgeTarePending && command && client->isConnected()) {
          sendCommand(TareCommand);
          bridgeTareAt = millis();
          bridgeTarePending = true;
          Serial.println("Spiritello tare requested");
        }
        break;
      default:
        // Pairing test: accept heartbeats. Weight and tare are the only translated controls.
        break;
    }
    start += length + 5;
  }
}

void updateLunarBridge(uint32_t now, bool live) {
  if (!lunarServer) return;
  const bool ready = page == Bridge && !menuOpen && !brewActive && !brewStarting &&
                     live && now - sampleTime < BridgeFreshMs;
  if (ready != bridgeWasReady) {
    Serial.printf("Bridge ready=%d peer=%u\n", ready, unsigned(lunarPeer));
    bridgeWasReady = ready;
    bridgeNextAdvertiseAt = now;
  }
  PeerEvent event;
  while (xQueueReceive(peerEvents, &event, 0) == pdTRUE) {
    if (event.kind == PeerEventType::Connect) {
      if (!bridgeAdvertised || lunarPeer != NoPeer) {
        Serial.printf("Bridge ignored unsolicited peer id=%u\n", unsigned(event.peer));
        continue;
      }
      Serial.printf("Bridge peer connected id=%u\n", unsigned(event.peer));
      lunarPeer = event.peer;
      for (auto &channel : lunarChannels) channel.subscribed = false;
      bridgeAdvertised = bridgeDisconnecting = false;
      bridgeStreaming = bridgeTarePending = bridgeSentSample = false;
    } else if (event.kind == PeerEventType::Disconnect && event.peer == lunarPeer) {
      Serial.printf("Bridge peer disconnected id=%u\n", unsigned(event.peer));
      lunarPeer = NoPeer;
      bridgeDisconnecting = false;
      bridgeStreaming = bridgeTarePending = bridgeSentSample = false;
    } else if (event.kind == PeerEventType::Subscribe && event.peer == lunarPeer &&
               ready && !bridgeDisconnecting) {
      lunarChannels[event.channel].subscribed = event.bytes[0];
      lunarChannels[event.channel].interface = event.bytes[1];
      Serial.printf("Lunar subscription channel=%u enabled=%u\r\n", event.channel, event.bytes[0]);
      if (event.bytes[0]) bridgeSentSample = false;
    } else if (event.kind == PeerEventType::Write && event.peer == lunarPeer &&
               ready && !bridgeDisconnecting) {
      Serial.printf("Lunar write channel=%u bytes=%u\r\n", event.channel, event.length);
      handleLunarWrite(event);
    }
  }
  if (peerEventLost.exchange(false)) {
    endBridgeLink();
    // A dropped peer event makes the link state uncertain until the board restarts.
    Serial.println("Bridge event queue overflow; reboot required");
    lunarAdvertising = nullptr;
    return;
  }
  if (!ready || !lunarAdvertising) {
    endBridgeLink();
    return;
  }
  if (lunarPeer == NoPeer) {
    if (!bridgeAdvertised && int32_t(now - bridgeNextAdvertiseAt) >= 0) {
      esp_ble_adv_params_t params{};
      params.adv_int_min = 0x20;
      params.adv_int_max = 0x40;
      params.adv_type = ADV_TYPE_IND;
      params.own_addr_type = BLE_ADDR_TYPE_PUBLIC;
      params.channel_map = ADV_CHNL_ALL;
      params.adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY;
      const esp_err_t result = esp_ble_gap_start_advertising(&params);
      Serial.printf("Bridge advertising request %s: %s (0x%x)\n",
                    LunarName, esp_err_to_name(result), unsigned(result));
      bridgeAdvertised = result == ESP_OK;
      bridgeNextAdvertiseAt = now + 2000;
    }
    return;
  }
  if (bridgeDisconnecting) return;
  if (bridgeTarePending) {
    if (sampleTime - bridgeTareAt < BridgeTareMs && abs(weightHundredths) <= 30) {
      const uint8_t ack[] = {4, 11, 0, 0x80};
      notifyLunar(12, ack, sizeof(ack));
      bridgeTarePending = false;
      Serial.println("Spiritello tare confirmed");
    } else {
      if (millis() - bridgeTareAt >= BridgeTareMs) {
        endBridgeLink();
        showNotice("Tare failed", now);
      }
      return;
    }
  }
  const bool subscribed = lunarChannels[0].subscribed || lunarChannels[1].subscribed ||
                          lunarChannels[2].subscribed;
  bridgeStreaming = subscribed;
  if (!subscribed || (bridgeSentSample && bridgeLastSample == sampleTime)) return;
  if (!bridgeSentSample) Serial.println("Lunar sending live weight");
  const uint32_t weight = abs(weightHundredths);
  const uint8_t payload[] = {
      8, 5, uint8_t(weight), uint8_t(weight >> 8), uint8_t(weight >> 16),
      uint8_t(weight >> 24), 2, uint8_t(weightHundredths < 0 ? 2 : 0)
  };
  notifyLunar(12, payload, sizeof(payload));
  bridgeLastSample = sampleTime;
  bridgeSentSample = true;
}

void drawManualTime() {
  const uint32_t now = millis();
  const uint32_t elapsed = brewActive ? now - brewStart : manualTimer.elapsed(now);
  display.printf("%lu:%02lu", static_cast<unsigned long>(elapsed / 60000),
                 static_cast<unsigned long>((elapsed / 1000) % 60));
}

// The stock two-color display is yellow at y=0–15 and teal below it.
constexpr int TealStartY = 16;

void drawTitle(const char *title) {
  display.setCursor(0, 0);
  display.print(title);
  display.setCursor(0, TealStartY);
}

// Ahuyama schematic: GPIO35 (ADC1) sees VBAT through R4/R6, both 10 kΩ.
constexpr uint8_t DeckBatteryPin = 35;
constexpr int DeckBatteryEmptyMv = 3400;
constexpr int DeckBatteryFullMv = 4200;

int deckBatteryPercent() {
  static uint32_t lastRead;
  static bool sampled;
  static int percent = -1;
  const uint32_t now = millis();
  if (sampled && now - lastRead < 3000) return percent;
  lastRead = now;
  sampled = true;

  constexpr int sampleCount = 16;
  uint32_t sum = 0;
  for (int sample = 0; sample < sampleCount; ++sample)
    sum += analogReadMilliVolts(DeckBatteryPin);
  const int batteryMv = (2 * sum + sampleCount / 2) / sampleCount;
  if (batteryMv < 2500 || batteryMv > 4400) {
    percent = -1;
  } else {
    const int clamped = constrain(batteryMv, DeckBatteryEmptyMv, DeckBatteryFullMv);
    const int span = DeckBatteryFullMv - DeckBatteryEmptyMv;
    percent = ((clamped - DeckBatteryEmptyMv) * 100 + span / 2) / span;
  }
  return percent;
}

void render(const char *status, bool live = false) {
  if (!displayReady) return;
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  if (menuOpen) {
    drawTitle("MENU");
    const int first = constrain(selected - 2, 0, MenuCount - 5);
    for (int i = first; i < first + 5; ++i)
      display.printf("%c%d %s\n", i == selected ? '>' : ' ', i + 1, MenuItems[i]);
    display.println("Number or ENTER");
  } else if (page == Home) {
    drawTitle("HOME");
    display.setCursor(80, 0);
    const int battery = deckBatteryPercent();
    if (battery >= 0) display.printf("BAT %d%%", battery);
    else display.print("BAT --");
    display.setCursor(0, TealStartY);
    display.println("1: Coffee");
    display.println("7: Spiritello Bridge");
    display.println("9: WiiM");
    display.println("ENTER: Full menu");
    display.println("RIGHT KNOB: Report");
  } else if (page == Recipes && choosingRecipe && !brewActive && !brewStarting) {
    drawTitle("RECIPES");
    const char *names[] = {"One-Cup V60", "Kasuya 4:6", "Ultimate V60", "Hedrick 1-2-1", "Japanese Iced"};
    for (int i = 0; i < PresetCount; ++i)
      display.printf("%c%d %s\n", i == recipeCursor ? '>' : ' ', i + 1, names[i]);
    display.println("Number or ENTER");
  } else if (page == Bridge) {
    drawTitle("SPIRITELLO TEST");
    display.printf("%s: %s\n", scaleSlots.active == AutoScale ? "Scale" : ScaleLabels[scaleSlots.active],
                   live ? "online" : "waiting");
    display.println((brewActive || brewStarting) ? "Finish V60 first" :
                    bridgeStreaming ? "Spiritello: streaming" :
                    lunarPeer != NoPeer ? "Spiritello: paired" : "Pair LUNAR-900001");
    if (live) display.printf("Live: %.1f g\n", weightHundredths / 100.0);
    if (bridgeTarePending) display.println("Taring Ultra...");
    display.setCursor(0, 56);
    display.print("BACK: Exit");
  } else if (page == Recipes) {
    const Recipe &recipe = currentRecipe();
    drawTitle(recipe.name);
    if (brewActive) {
      const int remaining = pourComplete ? 0 : max(0, int(pourTarget(recipe, pourIndex) * 100 - brewWaterHundredths));
      const uint32_t elapsed = millis() - brewStart;
      const uint32_t seconds = elapsed / 1000;
      display.printf("Dose: %u g\n", currentDose());
      display.printf("Pour %d/%d: %u g\n", pourIndex + 1, recipe.pourCount, pourTarget(recipe, pourIndex));
      display.printf("Time: %lu:%02lu\n", static_cast<unsigned long>(seconds / 60),
                     static_cast<unsigned long>(seconds % 60));
      const bool swirl = !remaining &&
          ((brewRecipe == 0 && ((pourIndex == 0 && seconds >= 10 && seconds < 16) ||
            (pourIndex + 1 == recipe.pourCount && seconds >= 120 && seconds < 126))) ||
           (brewRecipe == 2 && pourIndex == 0 && seconds < 45));
      if (!live) display.println("Scale lost");
      else if (remaining) display.printf("Grams left: %.1f\n", ((remaining + 9) / 10) / 10.0);
      else if (swirl) display.println("Gently swirl");
      else if (pourIndex + 1 == recipe.pourCount) display.println("Drawdown");
      else {
        const uint32_t next = uint32_t(recipe.pours[pourIndex + 1].seconds) * 1000;
        display.printf("Wait: %lu s\n", static_cast<unsigned long>(next > elapsed ? (next - elapsed + 999) / 1000 : 0));
      }
      display.println("ENTER: Finish");
      display.println("Hold START: Restart");    } else {
      display.printf("Dose: %u g\n", currentDose());
      display.printf("Water: %u g\n", pourTarget(recipe, recipe.pourCount - 1));
      if (saved.reserved == IcedPreset) {
        display.printf("Ice: %u g after TARE\n", scaleGrams(200, currentDose(), recipe.dose));
        if (live) display.printf("Scale: %.1f g\n", weightHundredths / 100.0);
        else display.println("Scale: waiting");
      } else {
        display.printf("Coffee: %c\n", 'A' + saved.coffee);
        display.printf("Grind: %u clicks\n", saved.grinderClicks);
      }
      display.println("UP/DOWN: Dose");
      display.println(brewStarting ? "Taring..." : "START: Brew");
    }
  } else if (page == History) {
    drawTitle("BREW LOG");
    if (!saved.count) display.println("No brews saved");
    else {
      const BrewRecord &record = recordFromNewest(historyIndex);
      display.printf("Dose: %u g\n", historyDose(historyIndex));
      display.printf("Water: %.1f g\n", record.waterTenths / 10.0);
      display.printf("Time: %u:%02u\n", record.durationSeconds / 60, record.durationSeconds % 60);
      display.printf("Grind: %u clicks\n", record.grinderClicks);
      display.print("Taste: ");
      const char *shortNotes[] = {"Dry", "Btr", "Sr", "Thin", "OK"};
      int shown = 0;
      for (int i = 0; i < 5; ++i) if (record.taste & (1 << i)) {
        if (shown++) display.print('/');
        display.print(shortNotes[i]);
      }
      if (!shown) display.print("Unrated");
      display.setCursor(0, 56);
      display.print(historyIndex == 0 ? grindHint(record) : "UP/DOWN: Browse");
    }
  } else if (page == Setup) {
    drawTitle("BREW SETUP");
    display.printf("%c Coffee profile %c\n", editGrind ? ' ' : '>', 'A' + saved.coffee);
    display.printf("%c K-Ultra %u clicks\n", editGrind ? '>' : ' ', saved.grinderClicks);
    display.println("UP/DOWN: Adjust");
    display.println("ENTER: Next field");
    display.println("BACK: Save");
  } else if (printOnly) {
    drawTitle("MORNING REPORT");
    display.println(printPending ? "Joining WiFi..." :
                    wiimInFlight == WiimAction::Print ? "Sending request..." :
                    "RIGHT KNOB: Print");
    display.println("BACK: Home");
  } else if (page == Wiim && wiimPresetPicker) {
    drawTitle("WIIM PRESETS 1-9");
    if (wiimPresetListReady) {
      const int first = constrain(wiimPresetCursor - 2, 0, WiimPresetCount - WiimPresetRows);
      for (int slot = first; slot < first + WiimPresetRows; ++slot) {
        const char *name = wiimPresetNames[slot];
        display.printf("%c%d %s\n", slot == wiimPresetCursor ? '>' : ' ', slot + 1,
                       name[0] ? name : "(empty)");
      }
      display.println("UP/DOWN: Browse");
    } else if (WiFi.status() != WL_CONNECTED) {
      display.println("Waiting for WiFi...");
    } else if (wiimPresetListPending || wiimInFlight == WiimAction::PresetList) {
      display.println("Reading presets...");
    } else {
      display.println("TARE: Retry");
    }
    display.setCursor(0, 56);
    display.print("BACK: WiiM");
  } else if (page == Wiim && wiimSpeakerPicker) {
    drawTitle("WIIM SPEAKERS");
    for (uint8_t slot = 0; slot < WiimSpeakerCount; ++slot) {
      display.printf("%c%d %s\n", slot == wiimSpeakers.selected ? '*' : ' ', slot + 1,
                     wiimSpeakerIp(slot)[0] ? wiimSpeakerName(slot) : "(empty)");
    }
    display.println("1-3: Select speaker");
    display.println("BACK: WiiM");
  } else if (page == Wiim) {
    char title[22];
    snprintf(title, sizeof(title), "WIIM %s", wiimSpeakerName(wiimSpeakers.selected));
    drawTitle(title);
    display.setTextSize(2);
    if (wiimDisplayVolume >= 0) display.printf("VOL %3d", wiimDisplayVolume);
    else display.print("VOL  --");
    display.setTextSize(1);
    display.setCursor(88, 24);
    display.print("/100");
    display.setCursor(0, 40);
    display.println("UP/DOWN: Volume");
    display.println("TARE: Preset list");
    const char *footer = "LEFT KNOB: Speakers";
    if (!wiimSettings.ssid[0]) footer = "USB setup needed";
    else if (WiFi.status() != WL_CONNECTED) footer = "WiFi: Connecting";
    else if (wiimInFlight != WiimAction::Idle && wiimInFlight != WiimAction::Status)
      footer = "Sending to WiiM...";
    display.print(footer);
  } else if (page == Scales) {
    drawTitle("SCALES");
    for (int i = 0; i < ScaleCount; ++i) {
      display.printf("%c%d %-8s %s\n", scaleSlots.active == i ? '*' : ' ', i + 1,
                     ScaleLabels[i], scaleRegistered(i) ? "Saved" : "Add");
    }
    display.println(enrollingScale >= 0 ? "Searching..." :
                    live ? "Scale online" : "One scale on to add");
    display.println("4: Automatic");
    display.println("BACK: Menu");
  } else if (page == Rating) {
    drawTitle("RATE LAST BREW");
    for (int i = 0; i < 5; ++i) {
      const bool rated = saved.count && (recordFromNewest(0).taste & (1 << i));
      display.printf("%c%d %s\n", rated ? '*' : ' ', i + 1, TasteNames[i]);
    }
    display.println("BACK: Brew log");
  } else if (page == Guide) {
    drawTitle("KEY GUIDE");
    display.println("TARE: Zero weight");
    display.println("START/STOP: Timer");
    display.println("RESET: Clear timer");
    display.println("Hold RESET: Off");
    display.println("ENTER: Select/menu");
    display.println("BACK: Exit");
  } else {
    drawTitle(page == Weight ? "MANUAL BREW" : "FLOW / TIMER");
    if (live) display.printf(page == Weight ? "Weight: %.1f g\n" : "Flow: %.1f g/s\n",
                             (page == Weight ? weightHundredths : flowHundredths) / 100.0);
    else display.println(status);
    display.print("Time: ");
    drawManualTime();
    display.println();
    display.println("TARE: Zero weight");
    display.println(manualTimer.running ? "START/STOP: Stop" : "START/STOP: Start");
    display.println("RESET: Clear time");
    display.println("ENTER: Menu");
  }
  if (notice && millis() - noticeAt < 2500) {
    display.fillRect(0, 56, 128, 8, SSD1306_BLACK);
    display.setTextSize(1);
    display.setCursor(0, 56);
    display.print(notice);
  }
  display.display();
}

void sendCommand(uint8_t action) {
  uint8_t packet[] = {0x03, 0x0a, action, 0, 0, uint8_t(0x03 ^ 0x0a ^ action)};
  command->writeValue(packet, sizeof(packet), command->canWrite());
}

void handleManualKey(int key, uint32_t now, bool scaleReady) {
  switch (key) {
    case 1:
      if (scaleReady) sendCommand(TareCommand);
      break;
    case 2:
      if (manualTimer.running) {
        manualTimer.stop(now);
        showNotice("Timer stopped", now);
        scaleRestartPending = false;
        if (scaleReady) sendCommand(StopCommand);
      } else {
        manualTimer.resume(now);
        if (scaleReady && timerMs) {
          sendCommand(ResetCommand);
          scaleResetAt = millis();
          scaleRestartPending = true;
        } else if (scaleReady) sendCommand(StartCommand);
      }
      break;
    case 3:
      scaleRestartPending = false;
      manualTimer.clear();
      if (scaleReady) {
        sendCommand(StopCommand);
        sendCommand(ResetCommand);
      }
      break;
    case 4:
      scaleRestartPending = false;
      manualTimer.clear();
      if (scaleReady) {
        sendCommand(StopCommand);
        sendCommand(ResetCommand);
        sendCommand(TareCommand);
      } else {
        showNotice("Scale offline", now);
      }
      break;
  }
}

void handleBrewKey(BrewKey key, uint32_t now) {
  switch (key) {
    case BrewKey::Tare:
      sendCommand(TareCommand);
      break;
    case BrewKey::Toggle:
      if (stopPending || resetPending) break;
      timerCommandAt = now;
      if (timerRunning(now)) {
        sendCommand(StopCommand);
        startPending = false;
        stopPending = true;
        stopRequestedAt = now;
      } else {
        sendCommand(StartCommand);
        startPending = true;
      }
      break;
    case BrewKey::Reset:
      if (timerRunning(now) || stopPending) {
        if (!stopPending) {
          sendCommand(StopCommand);
          stopRequestedAt = now;
          stopPending = true;
          startPending = false;
        }
        resetPending = true;
      } else {
        sendCommand(ResetCommand);
      }
      break;
    case BrewKey::FreshStart:
      if (stopPending || resetPending) break;
      sendCommand(FreshStartCommand);
      timerCommandAt = now;
      startPending = true;
      break;
    case BrewKey::None:
      break;
  }
}

void updateTimerCommands(uint32_t now, bool live) {
  if (!live) {
    startPending = stopPending = resetPending = timerAdvanced = false;
    return;
  }
  if (startPending && now - timerCommandAt >= CommandTimeoutMs) startPending = false;
  if (!stopPending) return;
  if (now - stopRequestedAt >= CommandTimeoutMs) {
    stopPending = resetPending = false;
  } else if (now - stopRequestedAt >= TimerQuietMs && !timerRunning(now)) {
    stopPending = false;
    if (resetPending && command && client->isConnected()) sendCommand(ResetCommand);
    resetPending = false;
  }
}

constexpr int KeyLedCount = 16;
constexpr auto KeyLedChannel = RMT_CHANNEL_0;
bool keyLedsReady;
uint16_t previousLights = 0xffff;
bool previousRunRed;
int previousPourProgress = -1;

struct KeyColor { uint8_t red, green, blue; };
KeyColor keyColor(int key, bool runRed);

KeyColor keyColor(int key, bool runRed) {
  switch (key) {
    case TareKey:  return {  0, 220, 255}; // cyan
    case RunKey:   return runRed ? KeyColor{255, 0, 0} : KeyColor{0, 255, 0};
    case ResetKey: return {255,  20, 110}; // pink
    case BackKey:  return {140,   0, 255}; // violet
    case UpKey:    return {255,  85,   0}; // amber
    case DownKey:  return {  0,  45, 255}; // cool blue
    case EnterKey: return { 60, 255, 100}; // mint
    default:       return {255, 255, 255}; // digits
  }
}

uint16_t activeKeyLights(bool live) {
  const uint16_t navigation = keyBit(BackKey) | keyBit(UpKey) | keyBit(DownKey) | keyBit(EnterKey);
  if (menuOpen) return digitLights(MenuCount) | navigation;
  if (page == Home)
    return keyBit(DigitPositions[Weight]) | keyBit(DigitPositions[Bridge]) |
           keyBit(DigitPositions[Wiim]) | keyBit(EnterKey);
  if (page == Rating) return (saved.count ? digitLights(5) : 0) | keyBit(BackKey);
  if (page == Wiim) {
    if (printOnly) return keyBit(BackKey);
    if (wiimSpeakerPicker) return digitLights(WiimSpeakerCount) | keyBit(BackKey);
    return digitLights(WiimPresetCount) | navigation | keyBit(TareKey);
  }
  if (page == Scales) return digitLights(4) | keyBit(BackKey);
  if (page == History || page == Setup) return navigation;
  if (page == Guide || page == Bridge) return keyBit(BackKey);
  if (page == Recipes) {
    if (choosingRecipe && !brewActive && !brewStarting) return digitLights(PresetCount) | navigation;
    if (brewActive) return keyBit(EnterKey) | keyBit(BackKey) |
        (live ? keyBit(RunKey) : 0);
    return navigation | (live ? keyBit(RunKey) | keyBit(TareKey) : 0);
  }
  return keyBit(RunKey) | keyBit(ResetKey) | keyBit(EnterKey) | (live ? keyBit(TareKey) : 0);
}

void updateKeyLights(uint16_t mask, bool live = false) {
  const bool runRed = manualView() && manualTimer.running;
  // -1 is normal lighting, 0–254 is a live pour, and 255 is lights out.
  int pourProgress = -1;
  if (!menuOpen && page == Recipes && brewActive) {
    pourProgress = 255;
    if (live && !pourComplete) {
      const int32_t span = pourTarget(currentRecipe(), pourIndex) * 100L - pourStartHundredths;
      const int32_t poured = brewWaterHundredths - pourStartHundredths;
      if (span > 0) pourProgress = constrain(poured, int32_t(0), span) * 255 / span;
    }
  }
  static uint8_t previousFlash;
  uint8_t flash = 0;
  const uint32_t sincePrint = millis() - printFeedbackAt;
  if (printFeedback != PrintFeedback::Off && sincePrint < 900)
    flash = sincePrint % 300 < 150 ? uint8_t(printFeedback) : 4;
  if (!keyLedsReady || (flash == previousFlash && mask == previousLights && runRed == previousRunRed &&
                       pourProgress == previousPourProgress)) return;
  // Stock DeepDeck uses a row-major, 16-pixel GRB chain on GPIO17.
  // RMT runs at 40 MHz with the stock SK6812 pulse timings.
  static rmt_item32_t frame[KeyLedCount * 24 + 1];
  for (int key = 0; key < KeyLedCount; ++key) {
    KeyColor color = keyColor(key, runRed);
    if (flash == uint8_t(PrintFeedback::Success)) color = {0, 255, 0};
    else if (flash == uint8_t(PrintFeedback::Neutral)) color = {255, 255, 255};
    else if (flash == uint8_t(PrintFeedback::Error)) color = {255, 0, 0};
    uint8_t level = flash ? (flash == 4 ? 0 : 48) : (mask & keyBit(key) ? 48 : 9);
    if (!flash && pourProgress >= 0) {
      level = 0;
      if (pourProgress < 255) {
        // Green to yellow to red. Fade the last segment smoothly as the bar shrinks.
        color = {uint8_t(min(pourProgress * 2, 255)),
                 uint8_t(min((255 - pourProgress) * 2, 255)), 0};
        const int remaining = (255 - pourProgress) * 9;
        for (int digit = 0; digit < 9; ++digit) {
          if (key != DigitPositions[digit]) continue;
          const int fill = constrain(remaining - digit * 255, 0, 255);
          level = (fill * 160 + 254) / 255;
          break;
        }
      }
    }
    const uint8_t grb[] = {
      uint8_t(color.green * level / 255),
      uint8_t(color.red * level / 255),
      uint8_t(color.blue * level / 255),
    };
    for (int bit = 0; bit < 24; ++bit) {
      const bool one = grb[bit / 8] & (0x80 >> (bit % 8));
      rmt_item32_t &pulse = frame[key * 24 + bit];
      pulse.level0 = 1;
      pulse.duration0 = one ? 30 : 14;
      pulse.level1 = 0;
      pulse.duration1 = one ? 16 : 32;
    }
  }
  frame[KeyLedCount * 24].level0 = 0;
  frame[KeyLedCount * 24].duration0 = 11200;
  frame[KeyLedCount * 24].level1 = 0;
  frame[KeyLedCount * 24].duration1 = 1;
  if (rmt_write_items(KeyLedChannel, frame, KeyLedCount * 24 + 1, true) == ESP_OK) {
    previousFlash = flash;
    previousLights = mask;
    previousRunRed = runRed;
    previousPourProgress = pourProgress;
  }
}

void requestRecipeStart(bool restart, uint32_t now) {
  if (brewStarting || stopPending || resetPending) {
    showNotice("Wait, then retry", now);
    return;
  }
  if (!restart) {
    brewRecipe = saved.reserved;
    brewDose = selectedDose();
  }
  handleBrewKey(BrewKey::FreshStart, now);
  brewActive = false;
  brewStarting = true;
  brewRequestedAt = millis();
  if (restart) showNotice("Restarting brew", now);
}

bool handleRestartHold(uint16_t pressed, uint32_t now, bool live) {
  if (page != Recipes || menuOpen || !brewActive || !keys[1][3].raw) {
    restartArmed = false;
    return false;
  }
  if (pressed & keyBit(RunKey)) {
    restartArmed = true;
    restartPressedAt = now;
    showNotice("Hold to restart", now);
    return true;
  }
  if (!restartArmed || now - restartPressedAt < RestartHoldMs) return false;
  restartArmed = false;
  if (live && command && client->isConnected()) requestRecipeStart(true, now);
  else showNotice("Reconnect to restart", now);
  return true;
}

void enterMenuItem(int item) {
  if (item == Wiim) {
    if (brewActive || brewStarting || manualTimer.running) {
      showNotice("Stop brew first", millis());
      return;
    }
    requestedBootMode = BootIntoWiim;
    ESP.restart();
    return;
  }
  page = selected = item;
  menuOpen = false;
  if (page == Recipes) {
    choosingRecipe = !brewActive && !brewStarting;
    recipeCursor = saved.reserved;
  }
}

void choosePreset(int item, uint32_t now) {
  if (saved.reserved != item) {
    saved.reserved = item;
    if (!saveBrews()) showNotice("Preset not saved", now);
  }
  choosingRecipe = false;
}

void readControls(uint32_t now, bool live) {
  uint16_t pressed = 0;
  for (int col = 0; col < 4; ++col) {
    digitalWrite(ColumnPins[col], HIGH);
    delayMicroseconds(8);
    for (int row = 0; row < 4; ++row) {
      const int key = row * 4 + col;
      if (keys[row][col].update(digitalRead(RowPins[row]), now, key == RunKey ? 55 : 25))
        pressed |= keyBit(key);
    }
    digitalWrite(ColumnPins[col], LOW);
  }
  const int movement = leftKnob.update() + rightKnob.update();
  const bool left = leftPress.update(digitalRead(LeftPressPin), now);
  const bool right = rightPress.update(digitalRead(RightPressPin), now);
  const bool back = pressed & keyBit(BackKey);
  const bool enter = pressed & keyBit(EnterKey);
  const int delta = movement + bool(pressed & keyBit(DownKey)) - bool(pressed & keyBit(UpKey));
  int digit = -1;
  for (int i = 0; i < 9; ++i) if (pressed & keyBit(DigitPositions[i])) { digit = i; break; }
  if (right) {
    if (wiimOnly) {
      if (!printPending && wiimInFlight != WiimAction::Print) {
        printPending = true;
        printRequestedAt = now;
        showNotice("Report queued", now);
      }
    } else if (brewActive || brewStarting || manualTimer.running ||
               (page == Bridge && lunarPeer != NoPeer)) {
      showNotice("Finish brew first", now);
    } else if (page == Setup && !saveBrews()) {
      showNotice("Setup save failed", now);
    } else {
      requestedBootMode = BootIntoPrint;
      ESP.restart();
    }
    return;
  }
  const bool scaleReady = live && command && client->isConnected();
  if (back) {
    if (wiimOnly) {
      if (wiimSpeakerPicker || wiimPresetPicker) {
        wiimSpeakerPicker = wiimPresetPicker = false;
        wiimPresetListPending = false;
        wiimPendingPreset = 0;
        notice = nullptr;
        return;
      }
      requestedBootMode = BootIntoHome;
      ESP.restart();
      return;
    }
    if (menuOpen) {
      menuOpen = false;
      if (!brewActive && !brewStarting && !manualTimer.running) page = Home;
    } else if (page == Home) return;
    else if (page == Rating) page = History;
    else if (page == Recipes && !choosingRecipe && !brewActive && !brewStarting) choosingRecipe = true;
    else {
      if (page == Setup && !saveBrews()) showNotice("Setup save failed", now);
      menuOpen = true;
      selected = min(page, MenuCount - 1);
    }
    return;
  }
  if (printOnly) return;
  if (menuOpen) {
    selected = constrain(selected + delta, 0, MenuCount - 1);
    if (digit >= 0 && digit < MenuCount) enterMenuItem(digit);
    else if (enter || left) enterMenuItem(selected);
    return;
  }
  if (page == Home) {
    if (digit == Weight || digit == Bridge || digit == Wiim) enterMenuItem(digit);
    else if (enter || left) {
      selected = Weight;
      menuOpen = true;
    }
    return;
  }
  if (page == Wiim) {
    if (left) {
      wiimPresetPicker = false;
      wiimPresetListPending = false;
      wiimSpeakerPicker = !wiimSpeakerPicker;
      wiimPendingPreset = wiimPendingVolume = 0;
      wiimPendingToggle = false;
      notice = nullptr;
      return;
    }
    if (wiimSpeakerPicker) {
      if (digit < 0 || digit >= WiimSpeakerCount) return;
      if (!wiimSpeakerIp(digit)[0]) {
        showNotice("Set speaker via USB", now);
      } else if (wiimInFlight != WiimAction::Idle) {
        showNotice("Wait for WiiM", now);
      } else {
        WiimSpeakers next = wiimSpeakers;
        next.selected = digit;
        if (digit == wiimSpeakers.selected || saveWiimSpeakers(next)) {
          wiimDisplayVolume = -1;
          wiimStatusAttempted = false;
          wiimSpeakerPicker = false;
          notice = nullptr;
        } else {
          showNotice("Speaker save failed", now);
        }
      }
      return;
    }
    if (brewActive || brewStarting) {
      showNotice("Finish brew first", now);
      return;
    }
    if (pressed & keyBit(TareKey)) {
      wiimPresetPicker = true;
      wiimPresetListReady = false;
      wiimPresetListPending = wiimInFlight != WiimAction::PresetList;
      wiimPresetCursor = 0;
      wiimPendingPreset = wiimPendingVolume = 0;
      wiimPendingToggle = false;
      notice = nullptr;
      return;
    }
    if (wiimPresetPicker) {
      wiimPresetCursor = constrain(wiimPresetCursor + delta, 0, WiimPresetCount - 1);
      if (wiimPresetListReady && (enter || digit >= 0)) {
        if (digit >= 0) wiimPresetCursor = digit;
        if (wiimPresetNames[wiimPresetCursor][0])
          controlWiim(wiimPresetCursor + 1, false, 0, now);
        else showNotice("Preset is empty", now);
      }
      return;
    }
    controlWiim(digit + 1, enter, -delta, now);
    return;
  }
  if (page == Scales && digit >= 0 && digit <= ScaleCount) {
    if (brewActive || brewStarting || manualTimer.running) {
      showNotice("Stop brew first", now);
      return;
    }
    if (digit < ScaleCount && !scaleRegistered(digit)) {
      enrollingScale = digit;
    } else {
      ScaleSlots next = scaleSlots;
      next.active = digit == ScaleCount ? AutoScale : digit;
      if (next.active == scaleSlots.active) return;
      if (!saveScaleSlots(next)) {
        showNotice("Scale save failed", now);
        return;
      }
    }
    if (client->isConnected()) client->disconnect();
    haveWeight = false;
    command = nullptr;
    scaleRestartPending = false;
    lastScan = millis() - 5000;
    return;
  }
  if (left || (enter && (manualView() || page == Guide || page == Bridge))) {
    selected = min(page, MenuCount - 1);
    menuOpen = true;
    return;
  }

  if (manualView() && keys[2][3].stable) {
    if (!offHeld) { offHeld = true; offHeldAt = now; }
    if (now - offHeldAt >= 1200 && !offSent && scaleReady && !brewActive && !brewStarting) {
      offSent = true;
      sendCommand(ShutdownCommand);
      showNotice("Scale off requested", now);
    }
  } else offHeld = offSent = false;

  if (page == Recipes) {
    if (brewStarting) return;
    if (brewActive) {
      if (handleRestartHold(pressed, now, live)) return;
      if (enter) {
        if (!scaleReady) { showNotice("Reconnect to finish", now); return; }
        const int priorNext = saved.next;
        addBrew(now);
        if (saved.next != priorNext) {
          brewActive = false;
          sendCommand(StopCommand);
        }
      } else if ((pressed & keyBit(UpKey)) && pourIndex + 1 < currentRecipe().pourCount) {
        ++pourIndex;
        pourStartHundredths = brewWaterHundredths;
        pourComplete = brewWaterHundredths >= pourTarget(currentRecipe(), pourIndex) * 100;
      }
      return;
    }
    restartArmed = false;
    if (choosingRecipe) {
      recipeCursor = constrain(recipeCursor + delta, 0, PresetCount - 1);
      if (digit >= 0 && digit < PresetCount) choosePreset(digit, now);
      else if (enter) choosePreset(recipeCursor, now);
      return;
    }
    const int dose = constrain(int(selectedDose()) - delta, MinDose, MaxDose);
    if (dose != selectedDose()) {
      auto &choice = saved.doseByPreset[saved.reserved];
      const uint8_t previous = choice;
      choice = dose;
      if (!saveBrews()) { choice = previous; showNotice("Dose save failed", now); }
    }
    if (scaleReady && (pressed & keyBit(TareKey))) sendCommand(TareCommand);
    if (scaleReady && (pressed & keyBit(RunKey))) requestRecipeStart(false, now);
    if (enter) choosingRecipe = true;
    return;
  }
  if (page == Setup) {
    if (enter) editGrind = !editGrind;
    if (editGrind) saved.grinderClicks = constrain(int(saved.grinderClicks) - delta, 0, 999);
    else saved.coffee = (int(saved.coffee) + delta % 4 + 4) % 4;
  } else if (page == History && saved.count) {
    historyIndex = constrain(historyIndex + delta, 0, int(saved.count) - 1);
    if (enter) page = Rating;
  } else if (page == Rating && saved.count && digit >= 0 && digit < 5) {
    auto &last = recordFromNewest(0);
    const uint8_t previous = last.taste;
    last.taste = digit == 4 ? (previous == 16 ? 0 : 16) : ((previous & 15) ^ (1u << digit));
    if (!saveBrews()) { last.taste = previous; showNotice("Rating save failed", now); }
  } else if (manualView() && !brewActive && !brewStarting) {
    if (pressed & keyBit(TareKey)) handleManualKey(1, now, scaleReady);
    else if (pressed & keyBit(RunKey)) handleManualKey(2, now, scaleReady);
    else if (pressed & keyBit(ResetKey)) handleManualKey(3, now, scaleReady);
  }
}

}

void setup() {
  Serial.begin(115200);
  const auto resetReason = esp_reset_reason();
  const uint32_t bootMode = resetReason == ESP_RST_SW ? requestedBootMode : 0;
  requestedBootMode = 0;
  printOnly = bootMode == BootIntoPrint;
  wiimOnly = bootMode == BootIntoWiim || printOnly;
  if (printOnly) {
    printPending = true;
    printRequestedAt = millis();
  }
  if (wiimOnly) {
    page = selected = Wiim;
    const esp_err_t released = esp_bt_mem_release(ESP_BT_MODE_BTDM);
    Serial.printf("WiiM Bluetooth memory release: %s; free heap=%u\r\n",
                  esp_err_to_name(released), ESP.getFreeHeap());
  }
  Serial.printf("DeepDeck v38 %s boot reset_reason=%d\r\n",
                printOnly ? "report" : wiimOnly ? "WiiM" : "home", resetReason);
  rmt_config_t ledConfig = RMT_DEFAULT_CONFIG_TX(GPIO_NUM_17, KeyLedChannel);
  ledConfig.clk_div = 2;
  keyLedsReady = rmt_config(&ledConfig) == ESP_OK &&
                 rmt_driver_install(KeyLedChannel, 0, 0) == ESP_OK;
  updateKeyLights(0);
  saved.version = 3;
  saved.grinderClicks = 60;
  storageReady = preferences.begin("coffee", false);
  if (storageReady) {
    if (preferences.getBytesLength("wiim") == sizeof(wiimSettings))
      preferences.getBytes("wiim", &wiimSettings, sizeof(wiimSettings));
    if (preferences.getBytesLength("wiimSpeakers") == sizeof(wiimSpeakers)) {
      preferences.getBytes("wiimSpeakers", &wiimSpeakers, sizeof(wiimSpeakers));
      if (wiimSpeakers.selected >= WiimSpeakerCount || !wiimSpeakerIp(wiimSpeakers.selected)[0])
        wiimSpeakers.selected = 0;
    }
    ScaleSlots storedScales;
    if (preferences.getBytesLength("scaleSlots") == sizeof(storedScales) &&
        preferences.getBytes("scaleSlots", &storedScales, sizeof(storedScales)) == sizeof(storedScales) &&
        (storedScales.active == AutoScale || storedScales.active < ScaleCount)) {
      scaleSlots = storedScales;
      if (scaleSlots.active != AutoScale && !scaleRegistered(scaleSlots.active))
        scaleSlots.active = AutoScale;
    }
    const size_t length = preferences.getBytesLength("brews");
    SavedBrews stored{};
    bool valid = false;
    if (length == sizeof(stored)) {
      valid = preferences.getBytes("brews", &stored, length) == length &&
              stored.version == 3;
      for (uint8_t dose : stored.doseByPreset)
        valid = valid && (!dose || (dose >= MinDose && dose <= MaxDose));
      for (uint8_t dose : stored.doseBySlot)
        valid = valid && (!dose || (dose >= MinDose && dose <= MaxDose));
    } else if (length == sizeof(SavedBrewsV2)) {
      SavedBrewsV2 previous{};
      valid = preferences.getBytes("brews", &previous, length) == length &&
              previous.version == 2;
      static_cast<SavedBrewsV2 &>(stored) = previous;
      stored.version = 3;
    } else if (length == sizeof(LegacyBrews)) {
      LegacyBrews legacy{};
      valid = preferences.getBytes("brews", &legacy, length) == length && legacy.version == 1;
      static_cast<LegacyBrews &>(stored) = legacy;
      stored.version = 3;
      stored.reserved = 0;
    }
    for (uint8_t id : stored.recipeBySlot) valid = valid && id < PresetCount;
    if (valid && stored.reserved < PresetCount && stored.count <= LogCapacity && stored.next < LogCapacity && stored.coffee < 4) {
      saved = stored;
    }
  }
  pinMode(LeftPressPin, INPUT); // GPIO34 uses the board's external resistor.
  pinMode(RightPressPin, INPUT_PULLDOWN);
  leftPress.raw = leftPress.stable = digitalRead(LeftPressPin);
  rightPress.raw = rightPress.stable = digitalRead(RightPressPin);
  for (int pin : RowPins) pinMode(pin, INPUT_PULLDOWN);
  for (int pin : ColumnPins) {
    pinMode(pin, OUTPUT);
    digitalWrite(pin, LOW);
  }
  for (int pin : {25, 26, 33, 32}) pinMode(pin, INPUT_PULLUP);
  leftKnob.previous = (digitalRead(leftKnob.pinA) << 1) | digitalRead(leftKnob.pinB);
  rightKnob.previous = (digitalRead(rightKnob.pinA) << 1) | digitalRead(rightKnob.pinB);
  Wire.begin(21, 22);
  displayReady = display.begin(SSD1306_SWITCHCAPVCC, 0x3c, true, false);
  if (wiimOnly || bootMode == BootIntoHome) {
    // A key held through the restart must be released before it can fire.
    for (int col = 0; col < 4; ++col) {
      digitalWrite(ColumnPins[col], HIGH);
      delayMicroseconds(8);
      for (int row = 0; row < 4; ++row)
        keys[row][col].raw = keys[row][col].stable = digitalRead(RowPins[row]);
      digitalWrite(ColumnPins[col], LOW);
    }
  }
  if (wiimOnly) {
    wiimRequests = xQueueCreate(1, sizeof(WiimRequest));
    wiimResults = xQueueCreate(1, sizeof(WiimResult));
    if (!wiimRequests || !wiimResults ||
        xTaskCreate(wiimWorker, "WiiM", 8192, nullptr, 1, nullptr) != pdPASS) {
      if (wiimRequests) vQueueDelete(wiimRequests);
      if (wiimResults) vQueueDelete(wiimResults);
      wiimRequests = wiimResults = nullptr;
      Serial.println("WiiM worker unavailable");
    }
    render("");
    return;
  }
  analogSetPinAttenuation(DeckBatteryPin, ADC_11db);
  samples = xQueueCreate(1, sizeof(WeightSample));
  if (!samples) {
    render("Memory error");
    for (;;) delay(1000);
  }
  render("Looking for scale");
  BLEDevice::init(LunarName);
  initLunarBridge();
  BLEDevice::getScan()->setActiveScan(true);
  client = BLEDevice::createClient();
  lastScan = millis() - 5000;
}

void loop() {
  if (wiimOnly) {
    const uint32_t now = millis();
    readControls(now, false);
    updateWiim();
    updateKeyLights(activeKeyLights(false));
    if (now - lastRender >= 125) {
      lastRender = now;
      render("");
    }
    delay(2);
    return;
  }
  bool connected = client->isConnected();
  if (!connected) {
    command = nullptr;
    haveWeight = false;
    updateLunarBridge(millis(), false);
    if (page != Home && page != Wiim && (page != Scales || enrollingScale >= 0 || scaleSlots.active != AutoScale) &&
        millis() - lastScan >= 5000) {
      updateKeyLights(activeKeyLights(false));
      render("Looking for scale");
      connected = connectScale();
      lastScan = millis();
    }
  }

  WeightSample sample;
  if (connected && xQueueReceive(samples, &sample, 0) == pdTRUE) {
    if (haveWeight && sample.timer > timerMs) {
      lastTimerAdvance = sample.receivedAt;
      timerAdvanced = true;
      startPending = false;
    }
    haveWeight = true;
    sampleTime = sample.receivedAt;
    weightHundredths = sample.hundredths;
    flowHundredths = sample.flow;
    timerMs = sample.timer;
    scaleBattery = sample.battery;
  }
  const uint32_t now = millis();
  const bool live = connected && haveWeight && now - sampleTime < StaleMs;
  updateTimerCommands(now, live);
  updateBrew(now, live);
  readControls(now, live);
  if (scaleRestartPending && (!live || !manualView() || menuOpen || !manualTimer.running))
    scaleRestartPending = false;
  if (scaleRestartPending && millis() - scaleResetAt >= 150 && command && client->isConnected()) {
    scaleRestartPending = false;
    sendCommand(StartCommand);
  }
  updateLunarBridge(now, live);
  updateKeyLights(activeKeyLights(live), live);
  if (now - lastRender >= 125) {
    lastRender = now;
    const char *status = connected ? "Waiting for weight" : "Looking for scale";
    if (live) {
      status = stopPending ? "Stopping timer..." :
               (timerRunning(now) ? "1:Tare  2:Stop" : "1:Tare  2:Start");
    }
    render(status, live);
  }
  delay(2);
}
