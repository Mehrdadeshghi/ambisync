/*
  AmbiSync – ESP32-Firmware für das Fernseher-Ambilight

  Empfängt Farben vom Fernseher (AmbiSync-TV-App) und steuert einen WS2812B/SK6812-Streifen.

  * UDP 21324: WLED-Echtzeitprotokoll (WARLS, DRGB, DRGBW, DNRGB) – das sendet die TV-App,
               aber auch HyperHDR/Hyperion können es.
  * UDP 4048:  DDP (optional, z. B. HyperHDR).
  * UDP 21325: Statuspaket der TV-App (nur Zahlen, wird in der Weboberfläche angezeigt).
  * HTTP 80:   Weboberfläche, Einstellungen, Testbilder, Firmware-Update.
               /tv/control liefert der TV-App ihre Einstellungen (Helligkeit, Mapping, Menümodus ...).

  Erster Start: Der ESP32 öffnet das WLAN "AmbiSync-Setup" (Passwort: ambisync-setup).
  Verbinden, http://192.168.4.1 öffnen, Heim-WLAN eintragen.

  Benötigt: Arduino-ESP32-Core 3.x und die Bibliothek "NimBLE-Arduino" (getestet 2.5.2, Bibliotheksverwalter).
*/

#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <AsyncUDP.h>
#include <Preferences.h>
#include <Update.h>
#include "driver/rmt_tx.h"
#include <atomic>
#include "esp_core_dump.h"
#include "webui.h"

// Bluetooth-Test: die TV-App kann die Farben per Bluetooth LE statt per WLAN schicken (Einstellung "ble",
// ab Werk aus). Braucht mehr Speicher: in der Arduino IDE Partition Scheme "Minimal SPIFFS (1.9MB APP with OTA)".
#ifndef AMBI_BLE
#define AMBI_BLE 1
#endif
#if AMBI_BLE
// NimBLE statt Bluedroid: gemessen braucht Bluedroid ~65 KB Arbeitsspeicher, das passt neben WLAN und
// Weboberfläche nicht. Bibliothek "NimBLE-Arduino" (h2zero), getestet mit 2.5.2.
#include <NimBLEDevice.h>
#include <esp_mac.h>
#include <esp_bt.h>
#include "esp_coexist.h"
#include "esp_wifi.h"

// 1.6.27: WLAN nur per WPA2 anmelden. Bei WPA2+WPA3-Routern waehlt der ESP sonst WPA3 (SAE). Diese Anmeldung
// lief bei schwachem WLAN staendig neu und stuerzte mit aktivem Bluetooth im WLAN-Stack ab (gemessen:
// BTC_TASK, assert xQueueSemaphoreTake, Backtrace sae_derive_keys / resend_eapol_handle) -> Neustart.
// WPA3 verlangt PMF; ohne PMF-Faehigkeit nimmt der ESP im Uebergangsmodus WPA2. Gilt auch fuer Auto-Reconnect.
// Rueckfall: klappt WPA2 dreimal nicht (z. B. Router nur WPA3), jeder zweite Versuch wieder mit WPA3.
static uint8_t wifiFailBegins = 0;
static void wifiBegin(const char *ssid, const char *pass, int32_t chan = 0, const uint8_t *bssid = nullptr) {
  bool allowWpa3 = wifiFailBegins >= 3 && (wifiFailBegins & 1);
  if (wifiFailBegins < 250) wifiFailBegins++;
  WiFi.begin(ssid, pass, chan, bssid, false);
  wifi_config_t c;
  if (!allowWpa3 && esp_wifi_get_config(WIFI_IF_STA, &c) == ESP_OK) {
    c.sta.pmf_cfg.capable = false;
    c.sta.pmf_cfg.required = false;
    esp_wifi_set_config(WIFI_IF_STA, &c);
  }
  esp_wifi_connect();
}
#endif
static volatile bool bleConnected = false;
static volatile uint16_t bleMtu = 0;      // ausgehandelte MTU (0 = noch keine)
static volatile int bleMtuNote = 0;
static volatile int bleDiscReason = 0, bleDiscs = 0;
static volatile uint16_t bleConnHandle = 0xFFFF;
// Blink-Diagnose (je 10 s im Log): Szenenwechsel, Ausreißer, sofort übernommene Ausreißer, große Sprünge am Ausgang,
// Leerlauf-Einblendung, Strombegrenzung, Quellenwechsel Bluetooth/WLAN
static uint32_t dgCut = 0, dgOut = 0, dgSnap = 0, dgBig = 0, dgIdle = 0, dgLim = 0, dgSrc = 0, dgFrames = 0;   // letzter Trenngrund (NimBLE-Code, 0x208 = Zeitüberschreitung)       // Fehlercode, falls der ESP32 den MTU-Austausch nicht anstoßen konnte
static volatile uint32_t bleWrites = 0, bleBytes = 0, bleConnects = 0;
static uint32_t bleLastDataAt = 0;   // millis() des letzten Bluetooth-Pakets (WLAN-Neuverbinden drosseln, 1.6.18)
static bool bleRunning = false;
static uint64_t bleMacNum = 0;      // eigene Bluetooth-Adresse als Zahl (geht so durch den Steuerkanal)
static char bleMacStr[18] = "";

// Vorwärtsdeklarationen (Funktionen werden vor ihrer Definition benutzt)
bool pinSafe(int p);
int defaultPin();
void defaultRgbPins();
void logTvDetails(bool force);
static int tokenInt(const String &tokens, const char *key, int def);
void sendBeacon();
static String jget(const char *js, const char *key, const char *from);

// ---- Protokoll im seriellen Monitor (115200 Baud): alles, was der ESP32 tut ----
// Bei ESP32-C3/-S3 mit "USB CDC On Boot: Disabled" landet Serial auf den UART-Pins statt am USB-Kabel.
// Dann zusätzlich über den eingebauten USB-Port ausgeben, damit der Monitor trotzdem etwas zeigt.
#if defined(SOC_USB_SERIAL_JTAG_SUPPORTED) && SOC_USB_SERIAL_JTAG_SUPPORTED && ARDUINO_USB_MODE && !ARDUINO_USB_CDC_ON_BOOT
#define AMB_USB_MIRROR 1
HWCDC usbLog;
#endif

static const int LOG_LINES = 40, LOG_W = 160;   // klein halten: jeder Puffer kostet Arbeitsspeicher
// Im ".noinit"-Speicher: übersteht Absturz und Software-Neustart (nicht Stromausfall). So zeigt /api/log
// auch die Zeilen kurz vor einem Absturz. logInit() prüft beim Start, ob der Inhalt gültig ist.
__NOINIT_ATTR static char logRing[LOG_LINES][LOG_W];
__NOINIT_ATTR static int logHead;
__NOINIT_ATTR static uint32_t logSeq;
__NOINIT_ATTR static uint32_t logMagic;
__NOINIT_ATTR static uint32_t crashCount;   // Abstürze hintereinander (für den abgesicherten Modus)
static const uint32_t LOG_MAGIC = 0xA3B5106Eu;
static bool safeMode = false;               // nach 2 Abstürzen hintereinander: ohne Bluetooth und LED-Ausgabe starten

void logInit() {
  esp_reset_reason_t r = esp_reset_reason();
  bool crashed = r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT;
  bool kept = logMagic == LOG_MAGIC && logHead >= 0 && logHead < LOG_LINES && (crashed || r == ESP_RST_SW);
  if (!kept) { memset(logRing, 0, sizeof(logRing)); logHead = 0; logSeq = 0; crashCount = 0; logMagic = LOG_MAGIC; }
  else for (int i = 0; i < LOG_LINES; i++) logRing[i][LOG_W - 1] = 0;   // sicher abschließen
  crashCount = crashed ? crashCount + 1 : 0;
}
static portMUX_TYPE logMux = portMUX_INITIALIZER_UNLOCKED;

void outRaw(const char *s) {
  Serial.println(s);
#ifdef AMB_USB_MIRROR
  usbLog.println(s);
#endif
}
void logLine(const char *s) {
  outRaw(s);
  portENTER_CRITICAL(&logMux);
  strlcpy(logRing[logHead], s, LOG_W);
  logHead = (logHead + 1) % LOG_LINES;
  logSeq++;
  portEXIT_CRITICAL(&logMux);
}
void ambLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void ambLog(const char *fmt, ...) {
  char b[320];
  int n = snprintf(b, sizeof(b), "[%8.1f s] ", millis() / 1000.0);
  va_list a; va_start(a, fmt); vsnprintf(b + n, sizeof(b) - n, fmt, a); va_end(a);
  logLine(b);
}
#define LOG(fmt, ...) ambLog(fmt, ##__VA_ARGS__)

// letzte Protokollzeilen als Text (für die Weboberfläche)
String logText() {
  String o; o.reserve(LOG_LINES * 80);
  portENTER_CRITICAL(&logMux);
  int cnt = logSeq < (uint32_t)LOG_LINES ? (int)logSeq : LOG_LINES;
  int start = (logHead - cnt + LOG_LINES) % LOG_LINES;
  static char copy[LOG_LINES][LOG_W];
  for (int i = 0; i < cnt; i++) memcpy(copy[i], logRing[(start + i) % LOG_LINES], LOG_W);
  portEXIT_CRITICAL(&logMux);
  for (int i = 0; i < cnt; i++) { o += copy[i]; o += '\n'; }
  return o;
}

const char *wlStatusName(int s) {
  switch (s) {
    case WL_IDLE_STATUS: return "wartet";
    case WL_NO_SSID_AVAIL: return "Netz nicht gefunden";
    case WL_SCAN_COMPLETED: return "Suche fertig";
    case WL_CONNECTED: return "verbunden";
    case WL_CONNECT_FAILED: return "Verbindung fehlgeschlagen (Passwort?)";
    case WL_CONNECTION_LOST: return "Verbindung verloren";
    case WL_DISCONNECTED: return "nicht verbunden";
    default: return "unbekannt";
  }
}

#define FW_VERSION "1.6.29"

// RMT-Speicher des Kanals (Symbole): mehr Puffer = weniger anfällig, wenn WLAN-Interrupts das Nachfüllen verzögern
#if defined(CONFIG_IDF_TARGET_ESP32) || defined(CONFIG_IDF_TARGET_ESP32S3)
#define AMB_RMT_SYMBOLS (SOC_RMT_MEM_WORDS_PER_CHANNEL * 4)
#else
#define AMB_RMT_SYMBOLS (SOC_RMT_MEM_WORDS_PER_CHANNEL * 2)
#endif

// ------------------------------------------------------------------ Grenzen
static const int MAX_LEDS = 300;                 // 1.6.14: 300 statt 490 (Grenze von DRGB), spart ~19 KB RAM - sonst reicht der Speicher nicht für Bluetooth
static const int PORT_REALTIME = 21324;
static const int PORT_DDP = 4048;
static const int PORT_TVSTATUS = 21325;
static const int PORT_DISCOVERY = 21326;   // TV-App sucht den ESP32 per Broadcast
static const int PORT_BEACON = 21327;      // ESP32 meldet sich selbst (TV-App hört mit)
// Fest eingebautes Heim-WLAN (optional). Wird benutzt, wenn keins gespeichert ist oder das
// gespeicherte nicht erreichbar ist. Leer lassen = Einrichtung nur über die Webseite / den Monitor.
#define WIFI_SSID_BUILTIN ""
#define WIFI_PASS_BUILTIN ""
// Art des LED-Streifens beim ersten Start: 0 = WS2812B, 1 = normaler RGB-Streifen (R, G, B, +)
#define STRIP_TYPE_DEFAULT 0

static const char *AP_SSID = "AmbiSync-Setup";
static const char *AP_PASS = "ambisync-setup";

// ------------------------------------------------------------------ Einstellungen
struct Settings {
  String ssid, pass;
  String hostname = "ambisync";
  String adminPass;           // leer = keine Anmeldung nötig
  int ledPin = 16;
  int stripType = 0;          // 0 = WS2812B (jede LED einzeln), 1 = normaler RGB-Streifen (R, G, B, +) über 3 MOSFETs
  int pinR = 25, pinG = 26, pinB = 27;
  int pinW = -1;
  int rgbMode = 0;            // RGB-Streifen: 0 = vorherrschende Farbe, 1 = Durchschnitt aller Zonen              // optional: Weiß-Kanal (RGBW/RGBWW-Streifen), -1 = keiner
  int ledCount = 60;
  int colorOrder = 0;         // 0 GRB, 1 RGB, 2 BRG, 3 RBG, 4 GBR, 5 BGR
  int brightness = 255;       // 0..255
  int maxCurrent = 10000;     // mA, 0 = keine Begrenzung
  int mAPerChannel = 20;      // WS2812B: ~20 mA pro Farbkanal bei voller Helligkeit
  int smoothing = 40;         // 0..95 %: Überblendzeit (40 % = genau ein Bildabstand des Fernsehers)
  int ble = 0;                // 1 = Farben vom TV per Bluetooth LE annehmen (Test)
  int ledGamma = 22;          // WS2812B: Gamma x10 (22 = 2,2; 10 = aus). Videofarben sind gamma-codiert, LEDs linear
  int dither = 0;             // 1 = zeitliches Dithering (feinere Stufen, kann flimmern); 0 = Flacker-Filter
  int wbR = 100, wbG = 100, wbB = 88;
  int mode = 0;               // Bildmodus: 0 Film, 1 Sport, 2 Spiel, 3 Ruhig, 4 Eigene (Regler + eigene Werte)   // Weißabgleich in %: WS2812B-Weiß ist kühler (bläulicher) als ein Fernsehbild
  int idleMode = 0;           // 0 aus, 1 feste Farbe
  uint32_t idleColor = 0x201000;
  int idleBrightness = 64;
  String allowIp;             // leer = Farben von jeder Quelle annehmen
  String tvTokens;            // Einstellungen für die TV-App, z. B. "gain=1.2,ui=1"
} cfg;

Preferences prefs;
static std::atomic<uint32_t> allowIpNum{0};   // 0 = alle; als Zahl, damit UDP-Task und Web-Task sich nicht stören

void applyAllowIp() {
  IPAddress a;
  allowIpNum = (cfg.allowIp.length() && a.fromString(cfg.allowIp)) ? (uint32_t)a : 0;
}

void loadSettings() {
  prefs.begin("ambisync", true);
  cfg.ssid = prefs.getString("ssid", "");
  cfg.pass = prefs.getString("pass", "");
  cfg.hostname = prefs.getString("host", "ambisync");
  cfg.adminPass = prefs.getString("admin", "");
  cfg.ledPin = prefs.getInt("pin", -1);
  if (!pinSafe(cfg.ledPin)) cfg.ledPin = defaultPin();
  cfg.stripType = constrain(prefs.getInt("type", STRIP_TYPE_DEFAULT), 0, 1);
  cfg.pinR = prefs.getInt("pinR", -1); cfg.pinG = prefs.getInt("pinG", -1); cfg.pinB = prefs.getInt("pinB", -1);
  if (!pinSafe(cfg.pinR) || !pinSafe(cfg.pinG) || !pinSafe(cfg.pinB)) defaultRgbPins();
  cfg.pinW = prefs.getInt("pinW", -1);
  cfg.rgbMode = constrain(prefs.getInt("rgbMode", 0), 0, 1);
  if (cfg.pinW >= 0 && (!pinSafe(cfg.pinW) || cfg.pinW == cfg.pinR || cfg.pinW == cfg.pinG || cfg.pinW == cfg.pinB)) cfg.pinW = -1;
  cfg.ledCount = constrain(prefs.getInt("leds", 60), 1, MAX_LEDS);
  cfg.colorOrder = constrain(prefs.getInt("order", 0), 0, 5);
  cfg.brightness = constrain(prefs.getInt("bri", 255), 0, 255);
  { int v = prefs.getInt("maxmA", 10000); cfg.maxCurrent = v < 0 ? 0 : v; }
  cfg.mAPerChannel = constrain(prefs.getInt("mAch", 20), 1, 60);
  cfg.smoothing = constrain(prefs.getInt("smooth", 40), 0, 95);
  cfg.ble = prefs.getInt("ble", 1) ? 1 : 0;   // 1.6.17: Bluetooth ab Werk an - Farben vom Fernseher immer per Bluetooth, WLAN nur Ersatz
  cfg.dither = prefs.getInt("dith2", 0) ? 1 : 0;   // neuer Schlüssel: ab 1.4 standardmäßig aus (Flacker-Filter statt Dithering)
  cfg.ledGamma = constrain(prefs.getInt("lgam", 22), 10, 30);
  cfg.wbR = constrain(prefs.getInt("wbR", 100), 0, 100);
  cfg.wbG = constrain(prefs.getInt("wbG", 100), 0, 100);
  cfg.wbB = constrain(prefs.getInt("wbB", 88), 0, 100);
  cfg.mode = constrain(prefs.getInt("mode", 0), 0, 4);
  cfg.idleMode = constrain(prefs.getInt("idle", 0), 0, 1);
  cfg.idleColor = prefs.getUInt("idleCol", 0x201000);
  cfg.idleBrightness = constrain(prefs.getInt("idleBri", 64), 0, 255);
  cfg.allowIp = prefs.getString("allow", "");
  cfg.tvTokens = prefs.getString("tv", "");
  prefs.end();
  applyAllowIp();
}

void saveSettings() {
  prefs.begin("ambisync", false);
  prefs.putString("ssid", cfg.ssid);
  prefs.putString("pass", cfg.pass);
  prefs.putString("host", cfg.hostname);
  prefs.putString("admin", cfg.adminPass);
  prefs.putInt("pin", cfg.ledPin);
  prefs.putInt("leds", cfg.ledCount);
  prefs.putInt("type", cfg.stripType);
  prefs.putInt("pinR", cfg.pinR); prefs.putInt("pinG", cfg.pinG); prefs.putInt("pinB", cfg.pinB); prefs.putInt("pinW", cfg.pinW); prefs.putInt("rgbMode", cfg.rgbMode);
  prefs.putInt("order", cfg.colorOrder);
  prefs.putInt("bri", cfg.brightness);
  prefs.putInt("maxmA", cfg.maxCurrent);
  prefs.putInt("mAch", cfg.mAPerChannel);
  prefs.putInt("smooth", cfg.smoothing);
  prefs.putInt("ble", cfg.ble);
  prefs.putInt("dith2", cfg.dither);
  prefs.putInt("lgam", cfg.ledGamma);
  prefs.putInt("mode", cfg.mode);
  prefs.putInt("wbR", cfg.wbR); prefs.putInt("wbG", cfg.wbG); prefs.putInt("wbB", cfg.wbB);
  prefs.putInt("idle", cfg.idleMode);
  prefs.putUInt("idleCol", cfg.idleColor);
  prefs.putInt("idleBri", cfg.idleBrightness);
  prefs.putString("allow", cfg.allowIp);
  prefs.putString("tv", cfg.tvTokens);
  prefs.end();
}

// Pins, an denen der LED-Ausgang ungefährlich ist (kein Flash/PSRAM/USB/Boot-Strapping-Problem)
bool pinSafe(int p) {
#if defined(CONFIG_IDF_TARGET_ESP32)
  static const int ok[] = {2, 4, 5, 13, 14, 15, 16, 17, 18, 19, 21, 22, 23, 25, 26, 27, 32, 33};
  bool psram = psramFound();
  for (int q : ok) if (q == p) return !(psram && (p == 16 || p == 17));
  return false;
#elif defined(CONFIG_IDF_TARGET_ESP32S3)
  return (p >= 1 && p <= 18) || p == 21 || (p >= 38 && p <= 48);
#elif defined(CONFIG_IDF_TARGET_ESP32C3)
  return (p >= 0 && p <= 7) || p == 10 || p == 20 || p == 21;
#else
  return p >= 0 && p <= 48;
#endif
}

void defaultRgbPins() {
#if defined(CONFIG_IDF_TARGET_ESP32C3)
  cfg.pinR = 5; cfg.pinG = 6; cfg.pinB = 7;
#elif defined(CONFIG_IDF_TARGET_ESP32S3)
  cfg.pinR = 4; cfg.pinG = 5; cfg.pinB = 6;
#else
  cfg.pinR = 25; cfg.pinG = 26; cfg.pinB = 27;
#endif
}

int defaultPin() {
#if defined(CONFIG_IDF_TARGET_ESP32C3)
  return 4;
#else
  return pinSafe(16) ? 16 : 18;
#endif
}

// ------------------------------------------------------------------ Bildpuffer
// target: was zuletzt empfangen wurde. out: was gerade auf dem Streifen ist (weich nachgeführt).
static uint8_t target[MAX_LEDS * 3];
static portMUX_TYPE frameMux = portMUX_INITIALIZER_UNLOCKED;
// Nachführen wie bei HyperHDR (Standard "HybridRgbInterpolator"): jede LED-Farbe hängt an einer kritisch
// gedämpften Feder, die zur zuletzt empfangenen Farbe zieht. Kommt ein neues Bild, ändert sich nur das Ziel -
// Position und Geschwindigkeit bleiben. Dadurch gibt es kein Neustarten pro Bild, keine Stufen und kein
// "Verrücktwerden", wenn zwei Szenen kurz nacheinander kommen. Gerechnet wird exakt (nicht schrittweise
// angenähert), also stabil bei jeder Bildrate.
static float *springPos;   // im Heap (Bluetooth braucht den festen Speicher)
static float *springVel;   // im Heap (Bluetooth braucht den festen Speicher)
static float *lastOutF;   // im Heap. Flacker-Filter: zuletzt ausgegebener Wert je Kanal
static float *ditherAcc;   // im Heap. Rest für das (optionale) zeitliche Dithering
static volatile float frameIntervalMs = 40;  // gemessener Abstand der TV-Bilder (gleitender Mittelwert)
static volatile float glideMsNow = 120;      // Reaktionszeit (50 %) für die Statusseite

static volatile uint32_t lastRealtimeMs = 0;     // 0 = noch nie
static volatile uint32_t realtimeTimeoutMs = 0;  // 0 = nie ablaufen
static std::atomic<uint32_t> rtPackets{0}, rtRejected{0}, rtFrames{0};
static volatile uint32_t rtSourceIp = 0;          // IPv4 als Zahl (thread-sicher)
static const char *volatile rtProtocol = "-";

// ---- Bildmodi ----
// Wie bei Hyperion/HyperHDR gibt es genau EINE zeitliche Glättung, und zwar am Ausgang (hier, mit fester
// Rate). Die TV-App schickt die Farben ungeglättet (alpha=1) und ohne szenenabhängige Helligkeitskurve (ag=0);
// zwei hintereinander geschaltete Glättungen machten das Licht träge und bei schnellen Schnitten unruhig.
struct ModePreset { const char *name; int smooth; float alpha, afast, sat; };
static const ModePreset MODES[4] = {
  {"Film",  40, 1.00f, 1.00f, 1.10f},   // weich, aber ohne spürbare Verzögerung (Standard)
  {"Sport", 20, 1.00f, 1.00f, 1.15f},   // schnell, kräftige Farben
  {"Spiel",  5, 1.00f, 1.00f, 1.00f},   // so direkt wie möglich
  {"Ruhig", 95, 1.00f, 1.00f, 1.00f},   // gemütliches Hintergrundlicht, langsame Wechsel
};
int effSmoothing() { return cfg.mode < 4 ? MODES[cfg.mode].smooth : cfg.smoothing; }

// Wie lange ein Paket "gilt": das Timeout aus dem Paket plus Spielraum. Ohne Spielraum blendete der
// ESP32 kurz Richtung Leerlauf, sobald ein Paket bei langsamer Bildquelle oder schwachem WLAN etwas
// später kam, und die LEDs "atmeten" bei jedem Bild.
uint32_t rtAllowMs() {
  // 1.6.14: 8 s statt 1,5 s. Bricht Bluetooth ab, braucht der Fernseher einige Sekunden bis WLAN übernimmt; vorher
  // blendete der ESP32 dabei zur Leerlauf-Farbe und zurück (alle LEDs blinkten)
  uint32_t grace = (uint32_t)max(8000.0f, 3.0f * (float)frameIntervalMs);
  return realtimeTimeoutMs + grace;
}

// Testbilder (haben Vorrang vor allem anderen, solange aktiv)
enum TestMode { TEST_NONE, TEST_EDGES, TEST_FIRST, TEST_WHITE, TEST_RAINBOW, TEST_OFF };
static volatile int testMode = TEST_NONE;
static volatile uint32_t testUntilMs = 0;

// TV-Status
static char tvStatusBuf[1401];
static volatile uint32_t tvStatusMs = 0;
static volatile uint32_t tvIpNum = 0;
static volatile bool tvPpi = false;   // TV-App nutzt die Ersatzquelle (Samsung-Farbmessung, DRM): wenige, verrauschte Messpunkte
// 1.6.28: Modus kommt mit jedem Farbpaket (Timeout-Byte, Bit7 = Flags gueltig, Bit6 = ppi). Das WLAN-Statuspaket
// war bei schwachem WLAN bis 71 s alt -> der ESP filterte im falschen Modus (alte Farben hingen / Rauschen sprang).
static volatile uint32_t tvModeInBandMs = 0;
static portMUX_TYPE tvMux = portMUX_INITIALIZER_UNLOCKED;

// Ausgabe-Statistik
static std::atomic<uint32_t> outFrames{0};
static std::atomic<uint32_t> discCount{0}, discIp{0};
static volatile float outFps = 0, rtFps = 0;
static volatile int estCurrent = 0;
static volatile bool limiting = false;

// ------------------------------------------------------------------ LED-Ausgabe (RMT, ohne Bibliothek)
// Der "Bytes-Encoder" des RMT-Treibers wandelt die Farbbytes erst beim Senden in WS2812-Takte um. Früher lag
// dafür ein Puffer mit 24 Takten je LED im Speicher (490 LEDs = 47 KB am Stück); jetzt nur 3 Byte je LED.
static rmt_channel_handle_t rmtCh = nullptr;
static rmt_encoder_handle_t rmtEnc = nullptr;
static uint8_t rmtWire[MAX_LEDS * 3];   // Bytes in Leitungs-Reihenfolge (GRB ...)
static int rmtLeds = 0;
static int rmtPin = -1;
static volatile bool ledReinit = true;

// normaler RGB-Streifen: drei PWM-Ausgänge (über MOSFETs), ganzer Streifen eine Farbe
static bool analogOn = false;
static int aPin[4] = {-1, -1, -1, -1};            // R, G, B, (W)
static uint8_t analogRgb[3] = {0, 0, 0};          // Durchschnittsfarbe (vor dem Aufteilen in Weiß)
static uint16_t analogPwm[4] = {0, 0, 0, 0};      // tatsächliche PWM-Werte 0..4095
static const int PWM_BITS = 12, PWM_FREQ = 5000;

void analogOff() {
  for (int c = 0; c < 4; c++) if (aPin[c] >= 0) { ledcWrite(aPin[c], 0); ledcDetach(aPin[c]); pinMode(aPin[c], OUTPUT); digitalWrite(aPin[c], LOW); aPin[c] = -1; }
  analogOn = false;
}

bool ledInit() {
  if (rmtCh) { rmt_tx_wait_all_done(rmtCh, 100); rmt_disable(rmtCh); rmt_del_channel(rmtCh); rmtCh = nullptr; }
  if (rmtEnc) { rmt_del_encoder(rmtEnc); rmtEnc = nullptr; }
  rmtPin = -1;
  analogOff();
  rmtLeds = cfg.ledCount;
  if (cfg.stripType == 1) {
    int pins[4] = {cfg.pinR, cfg.pinG, cfg.pinB, cfg.pinW};
    for (int c = 0; c < 4; c++) {
      if (pins[c] < 0) continue;
      if (!ledcAttach(pins[c], PWM_FREQ, PWM_BITS)) { LOG("LED: FEHLER – PWM auf GPIO %d lässt sich nicht starten", pins[c]); analogOff(); return false; }
      ledcWrite(pins[c], 0);
      aPin[c] = pins[c];
    }
    analogOn = true;
    LOG("LED: normaler RGB-Streifen – Rot an GPIO %d, Grün an GPIO %d, Blau an GPIO %d (PWM %d Hz), Helligkeit %d%%",
        aPin[0], aPin[1], aPin[2], PWM_FREQ, cfg.brightness * 100 / 255);
    if (aPin[3] >= 0) LOG("     Weiß-Kanal an GPIO %d (Weißanteil der Farbe geht auf die weißen LEDs)", aPin[3]);
    LOG("     Der ganze Streifen zeigt die Durchschnittsfarbe des Bildes (%d Zonen)", rmtLeds);
    return true;
  }
  rmt_tx_channel_config_t tc = {};
  tc.gpio_num = (gpio_num_t)cfg.ledPin;
  tc.clk_src = RMT_CLK_SRC_DEFAULT;
  tc.resolution_hz = 10000000;            // 10 MHz = 100 ns pro Takt
  tc.mem_block_symbols = AMB_RMT_SYMBOLS;
  tc.trans_queue_depth = 2;
  esp_err_t e = rmt_new_tx_channel(&tc, &rmtCh);
  if (e != ESP_OK) { rmtCh = nullptr; LOG("LED: FEHLER – Ausgang auf GPIO %d lässt sich nicht starten (%s)", cfg.ledPin, esp_err_to_name(e)); return false; }
  rmt_bytes_encoder_config_t ec = {};
  ec.bit0.level0 = 1; ec.bit0.duration0 = 4; ec.bit0.level1 = 0; ec.bit0.duration1 = 8;   // 0: 0,4 µs high / 0,8 µs low
  ec.bit1.level0 = 1; ec.bit1.duration0 = 8; ec.bit1.level1 = 0; ec.bit1.duration1 = 4;   // 1: 0,8 µs high / 0,4 µs low
  ec.flags.msb_first = 1;
  e = rmt_new_bytes_encoder(&ec, &rmtEnc);
  if (e == ESP_OK) e = rmt_enable(rmtCh);
  if (e != ESP_OK) {
    LOG("LED: FEHLER – RMT-Encoder auf GPIO %d (%s)", cfg.ledPin, esp_err_to_name(e));
    if (rmtEnc) { rmt_del_encoder(rmtEnc); rmtEnc = nullptr; }
    rmt_del_channel(rmtCh); rmtCh = nullptr;
    return false;
  }
  rmtPin = cfg.ledPin;
  static const char *ON[] = {"GRB", "RGB", "BRG", "RBG", "GBR", "BGR"};
  LOG("LED: %d LEDs an GPIO %d, Farbreihenfolge %s, Helligkeit %d%%, max. %d mA", rmtLeds, rmtPin, ON[cfg.colorOrder],
      cfg.brightness * 100 / 255, cfg.maxCurrent);
  return true;
}

// Reihenfolge der Bytes auf der Leitung je Farbordnung
static const uint8_t ORDER[6][3] = {
  {1, 0, 2},  // GRB
  {0, 1, 2},  // RGB
  {2, 0, 1},  // BRG
  {0, 2, 1},  // RBG
  {1, 2, 0},  // GBR
  {2, 1, 0},  // BGR
};

void ledShow(const uint8_t *rgb) {
  if (analogOn) {
    // Ein Streifen, eine Farbe. Reiner Durchschnitt macht bunte Bilder grau, daher (Standard) die
    // vorherrschende Farbe: Zonen nach Farbton in 12 Gruppen, stärkste Gruppe gewinnt (mit Hysterese),
    // deren Farbe wird mit der mittleren Helligkeit des ganzen Bildes ausgegeben.
    static int lastBin = -1;
    static float sm[3] = {0, 0, 0};
    float acc[3] = {0, 0, 0}, wsum = 0, bins[12] = {0}, vsum = 0, vmax = 0;
    int n = min(rmtLeds, MAX_LEDS);
    for (int i = 0; i < n; i++) {
      int r = rgb[i * 3], g = rgb[i * 3 + 1], b = rgb[i * 3 + 2];
      int mx = max(r, max(g, b)), mn = min(r, min(g, b));
      float w = 1.0f + (mx - mn) / 64.0f + mx / 128.0f;
      acc[0] += r * w; acc[1] += g * w; acc[2] += b * w; wsum += w;
      vsum += mx; if (mx > vmax) vmax = mx;
      if (mx > 8 && mx - mn > 12) {
        float d = mx - mn, h;
        if (mx == r) h = fmodf((g - b) / d + 6.0f, 6.0f); else if (mx == g) h = (b - r) / d + 2.0f; else h = (r - g) / d + 4.0f;
        bins[(int)(h * 2.0f) % 12] += (d / 255.0f) * (mx / 255.0f);
      }
    }
    float col[3];
    for (int c = 0; c < 3; c++) col[c] = wsum > 0 ? acc[c] / wsum : 0;
    float satTotal = 0; for (int k = 0; k < 12; k++) satTotal += bins[k];
    if (cfg.rgbMode == 0 && n > 0 && satTotal > 0.02f * n) {
      float sb[12];
      for (int k = 0; k < 12; k++) sb[k] = bins[k] + 0.5f * (bins[(k + 11) % 12] + bins[(k + 1) % 12]);
      int best = 0; for (int k = 1; k < 12; k++) if (sb[k] > sb[best]) best = k;
      if (lastBin >= 0 && sb[lastBin] * 1.3f >= sb[best]) best = lastBin;   // nicht zwischen zwei ähnlichen Farben springen
      lastBin = best;
      float a2[3] = {0, 0, 0}, w2 = 0;
      for (int i = 0; i < n; i++) {
        int r = rgb[i * 3], g = rgb[i * 3 + 1], b = rgb[i * 3 + 2];
        int mx = max(r, max(g, b)), mn = min(r, min(g, b));
        if (mx <= 8 || mx - mn <= 12) continue;
        float d = mx - mn, h;
        if (mx == r) h = fmodf((g - b) / d + 6.0f, 6.0f); else if (mx == g) h = (b - r) / d + 2.0f; else h = (r - g) / d + 4.0f;
        int k = (int)(h * 2.0f) % 12;
        int dist = abs(k - best); if (dist > 6) dist = 12 - dist;
        if (dist > 1) continue;
        float w = (d / 255.0f) * (mx / 255.0f);
        a2[0] += r * w; a2[1] += g * w; a2[2] += b * w; w2 += w;
      }
      if (w2 > 0) {
        float m = max(a2[0], max(a2[1], a2[2])) / w2;
        float target = (vsum / n) * 0.6f + vmax * 0.4f;   // Helligkeit: Mittel des Bildes, Spitzen zählen mit
        float k = m > 0 ? target / m : 0;
        for (int c = 0; c < 3; c++) col[c] = min(255.0f, a2[c] / w2 * k);
      }
    } else lastBin = -1;
    for (int c = 0; c < 3; c++) { sm[c] += (col[c] - sm[c]) * 0.2f; if (sm[c] < 0.05f) sm[c] = 0; }   // ~80 ms nachführen
    float v[4];
    for (int c = 0; c < 3; c++) { v[c] = sm[c]; analogRgb[c] = (uint8_t)(v[c] + 0.5f); }   // 0..255
    v[3] = 0;
    if (aPin[3] >= 0) {                                   // RGBW: gemeinsamen Weißanteil auf die weißen LEDs legen
      float w = min(v[0], min(v[1], v[2]));
      for (int c = 0; c < 3; c++) v[c] -= w;
      v[3] = w;
    }
    for (int c = 0; c < 4; c++) {
      float lin = powf(v[c] / 255.0f, 2.2f);             // Gamma: dunkle Töne sauber auflösen
      analogPwm[c] = (uint16_t)(lin * ((1 << PWM_BITS) - 1) + 0.5f);
      if (aPin[c] >= 0) ledcWrite(aPin[c], analogPwm[c]);
    }
    return;
  }
  if (rmtPin < 0 || !rmtCh || !rmtEnc) return;
  const uint8_t *ord = ORDER[cfg.colorOrder];
  int cnt = min(rmtLeds, MAX_LEDS);
  for (int i = 0; i < cnt; i++)
    for (int c = 0; c < 3; c++) rmtWire[i * 3 + c] = rgb[i * 3 + ord[c]];
  rmt_transmit_config_t txc = {};
  if (rmt_transmit(rmtCh, rmtEnc, rmtWire, (size_t)cnt * 3, &txc) == ESP_OK)
    rmt_tx_wait_all_done(rmtCh, 100);   // rmtWire darf erst nach dem Senden wieder beschrieben werden
}

// ------------------------------------------------------------------ Hilfen
uint32_t hsv(uint8_t h) {  // einfacher Regenbogen
  uint8_t r, g, b, s = h % 85, t = s * 3;
  if (h < 85) { r = 255 - t; g = t; b = 0; }
  else if (h < 170) { r = 0; g = 255 - t; b = t; }
  else { r = t; g = 0; b = 255 - t; }
  return ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
}

bool sourceAllowed(const IPAddress &ip) {
  uint32_t a = allowIpNum;
  return a == 0 || (uint32_t)ip == a;
}

// ------------------------------------------------------------------ UDP-Empfang
AsyncUDP udpRt, udpDdp, udpTv, udpDisc;

void storeRange(const uint8_t *rgb, int start, int count, int stride) {
  // Kopiert count Farben ab LED start; stride = 3 (RGB) oder 4 (RGBW, Weiß wird aufaddiert)
  portENTER_CRITICAL(&frameMux);
  for (int i = 0; i < count; i++) {
    int led = start + i;
    if (led < 0 || led >= MAX_LEDS) break;
    const uint8_t *p = rgb + i * stride;
    int r = p[0], g = p[1], b = p[2];
    if (stride == 4) { r = min(255, r + p[3]); g = min(255, g + p[3]); b = min(255, b + p[3]); }
    target[led * 3] = r; target[led * 3 + 1] = g; target[led * 3 + 2] = b;
  }
  portEXIT_CRITICAL(&frameMux);
}

void noteRealtime(const IPAddress &src, uint8_t timeoutSec, const char *proto) {
  lastRealtimeMs = millis();
  if (lastRealtimeMs == 0) lastRealtimeMs = 1;
  realtimeTimeoutMs = (timeoutSec == 255) ? 0 : (uint32_t)(timeoutSec == 0 ? 2 : timeoutSec) * 1000;
  rtSourceIp = (uint32_t)src;
  if (rtProtocol != proto) dgSrc++;
  rtProtocol = proto;
  rtFrames++;
}

void handleRealtime(const uint8_t *d, size_t n, const IPAddress &src, bool viaBle);

void onRealtime(AsyncUDPPacket &pkt) {
  rtPackets++;
  if (!sourceAllowed(pkt.remoteIP())) { rtRejected++; return; }
  handleRealtime(pkt.data(), pkt.length(), pkt.remoteIP(), false);
}

// gemeinsamer Empfang für WLAN (UDP) und Bluetooth (gleiches WLED-Format)
void handleRealtime(const uint8_t *d, size_t n, const IPAddress &srcIp, bool viaBle) {
  if (n < 2) return;
  struct PktSrc { IPAddress ip; bool ble; IPAddress remoteIP() const { return ip; } } pkt{srcIp, viaBle};
  uint8_t proto = d[0], tmo = d[1];
  if (tmo & 0x80) { tvPpi = (tmo & 0x40) != 0; tvModeInBandMs = millis() | 1; tmo &= 0x3F; if (!tmo) tmo = 1; }
  switch (proto) {
    case 1: {  // WARLS: [1, t, (idx, r, g, b)*]
      portENTER_CRITICAL(&frameMux);
      for (size_t i = 2; i + 3 < n; i += 4) {
        int led = d[i];
        if (led < MAX_LEDS) { target[led * 3] = d[i + 1]; target[led * 3 + 1] = d[i + 2]; target[led * 3 + 2] = d[i + 3]; }
      }
      portEXIT_CRITICAL(&frameMux);
      noteRealtime(pkt.remoteIP(), tmo, pkt.ble ? "WARLS/BT" : "WARLS");
      break;
    }
    case 2:  // DRGB: [2, t, (r, g, b)*]
      storeRange(d + 2, 0, (n - 2) / 3, 3);
      noteRealtime(pkt.remoteIP(), tmo, pkt.ble ? "DRGB/BT" : "DRGB");
      break;
    case 3:  // DRGBW: [3, t, (r, g, b, w)*]
      storeRange(d + 2, 0, (n - 2) / 4, 4);
      noteRealtime(pkt.remoteIP(), tmo, pkt.ble ? "DRGBW/BT" : "DRGBW");
      break;
    case 4:  // DNRGB: [4, t, startHi, startLo, (r, g, b)*]
      if (n < 4) return;
      storeRange(d + 4, (d[2] << 8) | d[3], (n - 4) / 3, 3);
      // DNRGB kommt per Bluetooth in Stücken (je Schreibvorgang max. ~500 Byte): erst das Stück mit der
      // letzten LED zählt als ganzes Bild, sonst stimmen Bilder/s und Zeitmessung nicht.
      if (!pkt.ble || (size_t)((d[2] << 8) | d[3]) + (n - 4) / 3 >= (size_t)cfg.ledCount)
        noteRealtime(pkt.remoteIP(), tmo, pkt.ble ? "DNRGB/BT" : "DNRGB");
      else lastRealtimeMs = millis() | 1;
      break;
    default:
      break;
  }
}

void onDdp(AsyncUDPPacket &pkt) {
  rtPackets++;
  if (!sourceAllowed(pkt.remoteIP())) { rtRejected++; return; }
  const uint8_t *d = pkt.data();
  size_t n = pkt.length();
  if (n < 10) return;
  bool hasTime = d[0] & 0x10;
  size_t hdr = hasTime ? 14 : 10;
  if (n < hdr) return;
  if (d[0] & 0x02) return;                     // Abfrage-Paket, keine Farben
  if (d[3] != 0 && d[3] != 1) return;          // nur die Standard-Ausgabe (keine Konfig-/Status-IDs)
  uint32_t offset = ((uint32_t)d[4] << 24) | ((uint32_t)d[5] << 16) | ((uint32_t)d[6] << 8) | d[7];
  uint16_t len = (d[8] << 8) | d[9];
  if (len > n - hdr) len = n - hdr;
  if (len < 3) return;
  storeRange(d + hdr, offset / 3, len / 3, 3);
  noteRealtime(pkt.remoteIP(), 2, "DDP");
}

// Prüft, dass das Paket genau EIN JSON-Objekt ist (Klammern ausgeglichen, Ende = letztes Zeichen),
// damit es beim Einbetten in /api/status nicht "ausbrechen" und eigene Felder setzen kann.
bool jsonObjectOk(const uint8_t *d, size_t n) {
  if (n < 2 || d[0] != '{') return false;
  int depth = 0; bool str = false, esc = false;
  for (size_t i = 0; i < n; i++) {
    uint8_t c = d[i];
    if (c < 0x20) return false;
    if (str) {
      if (esc) esc = false;
      else if (c == '\\') esc = true;
      else if (c == '"') str = false;
      continue;
    }
    if (c == '"') str = true;
    else if (c == '{' || c == '[') { if (++depth > 4) return false; }
    else if (c == '}' || c == ']') { if (--depth < 0) return false; if (depth == 0 && i != n - 1) return false; }
  }
  return depth == 0 && !str;
}

void onTvStatus(AsyncUDPPacket &pkt) {
  if (!sourceAllowed(pkt.remoteIP())) return;
  size_t n = min((size_t)1400, pkt.length());
  if (pkt.length() > 1400 || !jsonObjectOk(pkt.data(), n)) return;
  portENTER_CRITICAL(&tvMux);
  memcpy(tvStatusBuf, pkt.data(), n);
  tvStatusBuf[n] = 0;
  tvStatusMs = millis();
  tvIpNum = (uint32_t)pkt.remoteIP();
  portEXIT_CRITICAL(&tvMux);
  static const char PPI[] = "\"backend\":\"ppi";
  // nur wenn die App den Modus nicht im Farbpaket mitschickt (alte App-Version)
  if (!tvModeInBandMs || millis() - tvModeInBandMs > 5000) tvPpi = memmem(pkt.data(), n, PPI, sizeof(PPI) - 1) != nullptr;
}

// Antwort auf "AMBISYNC-DISCOVER": "AMBISYNC 1 leds=<n> port=21324"
void onDiscovery(AsyncUDPPacket &pkt) {
  static const char Q[] = "AMBISYNC-DISCOVER";
  if (pkt.length() < sizeof(Q) - 1 || memcmp(pkt.data(), Q, sizeof(Q) - 1) != 0) return;
  if (!sourceAllowed(pkt.remoteIP())) return;
  char reply[96];
  int n = snprintf(reply, sizeof(reply), "AMBISYNC 1 leds=%d port=%d fw=%s", cfg.ledCount, PORT_REALTIME, FW_VERSION);
  pkt.write((const uint8_t *)reply, n);
  discIp = (uint32_t)pkt.remoteIP();
  discCount++;
}

// ------------------------------------------------------------------ Render-Task (Kern 1)
static uint8_t frame[MAX_LEDS * 3];
uint16_t ppiEst16[MAX_LEDS * 3];   // Ausreißer-Filter der Ersatzquelle (gefilterter Wert x16)
static uint8_t viewWant[MAX_LEDS * 3];   // was der ESP32 gerade anzeigen will (vom TV/Test), für die Live-Ansicht

void renderTask(void *) {
  bool safeLogged = false;
  const uint32_t periodMs = 16;  // ~60 Bilder/s
  uint32_t fpsT0 = millis(), fpsN = 0, rtN0 = 0;
  float idleFade = 0;            // 0 = Echtzeit, 1 = Leerlauf (für weiches Ausblenden)
  uint32_t lastFrameSeen = 0, lastFrameAt = 0, lastTick = millis();
  for (;;) {
    uint32_t t0 = millis();
    if (ledReinit) {
      ledReinit = false;
      memset(frame, 0, sizeof(frame));
      ledShow(frame);                 // alter Streifen (alte Länge/Pin) aus
      if (safeMode) { if (!safeLogged) { LOG("ABGESICHERTER MODUS: LED-Ausgabe bleibt aus"); safeLogged = true; } }
      else ledInit();
      memset(frame, 0, sizeof(frame));
      int keep = rmtLeds; rmtLeds = MAX_LEDS; ledShow(frame); rmtLeds = keep;   // auch LEDs hinter dem neuen Ende aus
      for (int i = 0; i < MAX_LEDS * 3; i++) { springPos[i] = 0; springVel[i] = 0; ditherAcc[i] = 0; lastOutF[i] = 0; }
    }
    int n = rmtLeds;

    // ---- Quelle wählen ----
    uint32_t lrt = lastRealtimeMs;
    int32_t rtAge = (int32_t)(t0 - lrt);
    bool rt = lrt != 0 && (realtimeTimeoutMs == 0 || rtAge < (int32_t)rtAllowMs());
    int tm = testMode;
    if (tm != TEST_NONE && testUntilMs && (int32_t)(t0 - testUntilMs) > 0) { testMode = TEST_NONE; tm = TEST_NONE; }

    static uint8_t want[MAX_LEDS * 3];
    static float wantF[MAX_LEDS * 3];
    if (tm != TEST_NONE) {
      for (int i = 0; i < n; i++) {
        uint32_t c = 0;
        switch (tm) {
          case TEST_EDGES: {  // erste LED rot, zweite grün (zeigt Richtung), Rest gedimmt weiß, alle 10 blau
            if (i == 0) c = 0xFF0000; else if (i == 1) c = 0x00FF00; else if (i % 10 == 0) c = 0x0000FF; else c = 0x101010;
            break;
          }
          case TEST_FIRST: c = (i == 0) ? 0xFF0000 : 0; break;
          case TEST_WHITE: c = 0x808080; break;
          case TEST_RAINBOW: c = hsv((uint8_t)(i * 256 / max(1, n) + t0 / 20)); break;
          default: c = 0; break;
        }
        want[i * 3] = c >> 16; want[i * 3 + 1] = (c >> 8) & 0xFF; want[i * 3 + 2] = c & 0xFF;
        for (int ch = 0; ch < 3; ch++) wantF[i * 3 + ch] = want[i * 3 + ch];
      }
      idleFade = 0;
    } else {
      idleFade += ((rt ? 0.0f : 1.0f) - idleFade) * (rt ? 0.15f : 0.03f);
      if (idleFade > 0.05f) dgIdle++;   // zurück schnell, ausblenden ~1,5 s
      uint8_t ir = (cfg.idleColor >> 16) & 0xFF, ig = (cfg.idleColor >> 8) & 0xFF, ib = cfg.idleColor & 0xFF;
      if (cfg.idleMode == 0) { ir = ig = ib = 0; }
      else { ir = ir * cfg.idleBrightness / 255; ig = ig * cfg.idleBrightness / 255; ib = ib * cfg.idleBrightness / 255; }
      // ---- Bildabstand messen (nur Statistik + Gültigkeitsdauer der Pakete) ----
      uint32_t fr = rtFrames;
      bool newFrame = fr != lastFrameSeen;
      if (newFrame) {
        lastFrameSeen = fr;
        uint32_t gap = t0 - lastFrameAt;
        if (lastFrameAt != 0 && gap >= 8 && gap < 1500) frameIntervalMs += ((float)gap - frameIntervalMs) * 0.2f;
        lastFrameAt = t0;
      }
      // ---- kritisch gedämpfte Feder zum aktuellen Ziel ----
      // t50 = Zeit bis 50 % einer Sprungänderung; omega = 1,678 / t50 (Lösung von 1-(1+wt)e^-wt = 0,5)
      float t50 = 20.0f + effSmoothing() * 2.5f;            // Film (40) -> 120 ms, Sport (20) -> 70, Spiel (5) -> 32, Ruhig (95) -> 257
      // Nie kürzer als 1,5 Bildabstände der Quelle: liefert der Fernseher nur wenige Bilder/s (z. B. 5/s bei
      // DRM-Inhalten über die Samsung-Farbmessung oder per Bluetooth), gleitet die Farbe durchgehend von
      // Bild zu Bild statt alle 200 ms zu springen und dann stillzustehen. Mindestens 80 ms gegen Flackern.
      // 1.6.10: 1 Bildabstand, mindestens 40 ms (vorher 1,5 Bildabstände und mindestens 80 ms: bei der richtigen
      // Bildaufnahme mit ~24 Bildern/s waren das ~185 ms bis 90 % - spürbar verzögert). Die Ersatzquelle hat
      // unten ihren eigenen Ausreißer-Filter.
      t50 = max(t50, min(800.0f, max(40.0f, (float)frameIntervalMs)));
      // Ersatzquelle "ppi": nur 10 Messpunkte am Rand, nacheinander gemessen und auf alle LEDs verteilt. Jeder
      // neue Messwert weicht stark vom vorigen ab -> ohne lange Glättung springen die Farben ständig hin und her.
      portENTER_CRITICAL(&frameMux);
      memcpy(want, target, n * 3);
      portEXIT_CRITICAL(&frameMux);
      // Szenenwechsel erkennen: das Rauschen der Ersatzquelle trifft einzelne Messpunkte, der Mittelwert über
      // alle LEDs bleibt fast gleich. Springt der Mittelwert (je Farbkanal) deutlich, ist es ein echter Wechsel:
      // dann 0,5 s schnell folgen, sonst ruhig glätten. So bleibt das Licht ruhig, ohne bei Schnitten nachzuhinken.
      static float meanSlow[3] = {-1, -1, -1};
      static uint32_t fastUntil = 0;
      bool cutNow = false;
      if (newFrame && n > 0) {
        float m[3] = {0, 0, 0};
        for (int i = 0; i < n; i++) { m[0] += want[i * 3]; m[1] += want[i * 3 + 1]; m[2] += want[i * 3 + 2]; }
        float jump = 0;
        for (int c = 0; c < 3; c++) {
          m[c] /= n;
          if (meanSlow[c] < 0) meanSlow[c] = m[c];
          jump = max(jump, fabsf(m[c] - meanSlow[c]));
          meanSlow[c] += (m[c] - meanSlow[c]) * 0.35f;
        }
        bool cutHit = jump > 22.0f;
        if (tvPpi) {
          // 1.6.14: ein einzelner verrauschter Messpunkt verschiebt den Mittelwert schon über 22 (gemessen: 15-36
          // "Szenenwechsel" je 10 s, jeder ließ die Rohwerte ungefiltert durch -> Blinken). Echter Wechsel nur, wenn
          // mehr als die Hälfte der LEDs deutlich vom gefilterten Wert abweicht (Simulation: 5,8 -> 0,8 je 10 s).
          int far = 0;
          for (int i = 0; i < n; i++) {
            int dm = 0;
            for (int c = 0; c < 3; c++) dm = max(dm, abs((int)want[i * 3 + c] * 16 - (int)ppiEst16[i * 3 + c]));
            if (dm > 40 * 16) far++;
          }
          cutHit = far * 2 > n;
        }
        if (cutHit) { fastUntil = t0 + 500; cutNow = true; dgCut++; }
        dgFrames++;   // 22: ein einzelner Messpunkt (1/10 der LEDs) muss um >200 springen
      }
      bool sceneCut = fastUntil && (int32_t)(fastUntil - t0) > 0;
      // Ausreißer-Filter für die Ersatzquelle (in einer Simulation der ganzen Kette abgestimmt): sie misst auch bei
      // stehendem Bild jedes Mal etwas anderes. Eine harte Schwelle (1.6.5/1.6.6) ließ einzelne große Ausreißer
      // durch -> Blinken. Jetzt je Kanal, nur bei neuen Bildern vom Fernseher:
      //  - kleine Abweichung (<= PPI_G): sanft mitteln (Anteil PPI_A je Bild) -> Standbild ruhig
      //  - große Abweichung einmal: Ausreißer, nur wenig folgen; zweimal in dieselbe Richtung: echt, sofort übernehmen
      //  - Szenenwechsel (Mittelwert aller LEDs springt): alles sofort übernehmen
      uint16_t *est16 = ppiEst16;            // gefilterter Wert x16
      static uint16_t pendT[MAX_LEDS * 3];   // seit wann (ms, 16 Bit) der Ausreißer ansteht
      static int8_t pend[MAX_LEDS * 3];      // Richtung des letzten großen Ausreißers
      static uint8_t rawPrev[MAX_LEDS * 3];  // letzter Rohwert: nur GEÄNDERTE Werte sind neue Messungen
      static const int PPI_G = 40;            // abgestimmt in der Simulation mit TV-App 1.6.2 (sendet nach jedem Messpunktpaar)
      static const float PPI_A = 0.12f;
      if (tvPpi) {
        if (newFrame) {
          for (int i = 0; i < n * 3; i++) {
            // TV-App 1.6.2 schickt nach jedem neuen Messpunktpaar ein Bild; ein Ausreißer steht dann in mehreren
            // Bildern hintereinander und würde als "zweimal groß = echt" durchgehen. Darum zählt nur eine Änderung.
            if (want[i] == rawPrev[i] && !cutNow) continue;
            rawPrev[i] = want[i];
            int e = est16[i], d = (int)want[i] * 16 - e;
            if (cutNow) { e = want[i] * 16; pend[i] = 0; }
            else if (abs(d) <= PPI_G * 16) { e += (int)(d * PPI_A); pend[i] = 0; }
            else {
              int8_t sg = d > 0 ? 1 : -1;
              // 1.6.14: erst übernehmen, wenn die Abweichung länger als ein Messumlauf (~86 ms) ansteht. Die LEDs
              // zwischen zwei Messpunkten ändern sich auch, wenn nur der NACHBARpunkt neu gemessen wird; ein Ausreißer
              // galt so schon nach 1 Bild als "zweimal bestätigt" (Simulation: Sprünge/s 1768 -> 43)
              if (pend[i] == sg) { if ((uint16_t)((uint16_t)t0 - pendT[i]) >= 130) { e = want[i] * 16; pend[i] = 0; dgSnap++; } }
              else { pend[i] = sg; pendT[i] = (uint16_t)t0; e += (int)(sg * PPI_G * 16 * PPI_A); dgOut++; }
            }
            est16[i] = (uint16_t)constrain(e, 0, 255 * 16);
          }
        }
        for (int i = 0; i < n * 3; i++) want[i] = (uint8_t)((est16[i] + 8) >> 4);
        // 1.6.19: zwischen den Bildern des Fernsehers über 1,5 Bildabstände gleiten (vorher fest 30 ms: bei 6-29
        // Bildern/s sprang die Farbe und stand dann still, "0101" statt fließend). Simulation: größter Sprung je
        // LED-Takt 41 -> 13, Verzögerung +170 ms. Bei Szenenwechsel weiter schnell.
        t50 = 30.0f;   // 1.6.22: zurück auf 1.6.17 - schnell, responsiv (1.6.19 bis 400 ms war spürbar verzögert). Filtern macht der Ausreißer-Filter.
      } else {
        for (int i = 0; i < n * 3; i++) { est16[i] = want[i] * 16; pend[i] = 0; rawPrev[i] = want[i]; }
      }
      if (!tvPpi && sceneCut) t50 = min(t50, max(30.0f, 0.75f * (float)frameIntervalMs));
      glideMsNow = t50;
      float w = 1.678f / (t50 / 1000.0f);
      float dt = constrain((float)(t0 - lastTick), 1.0f, 100.0f) / 1000.0f;
      float ex = expf(-w * dt);
      for (int i = 0; i < n * 3; i++) {
        float T = want[i], e = springPos[i] - T, v = springVel[i];
        float c = v + w * e;
        springPos[i] = T + (e + c * dt) * ex;
        springVel[i] = (v - w * c * dt) * ex;
        float o = springPos[i];
        if (o < 0) o = 0; else if (o > 255) o = 255;
        wantF[i] = o;
        want[i] = (uint8_t)(o + 0.5f);
      }
      for (int i = 0; i < n; i++) {
        wantF[i * 3] = wantF[i * 3] * (1 - idleFade) + ir * idleFade;
        wantF[i * 3 + 1] = wantF[i * 3 + 1] * (1 - idleFade) + ig * idleFade;
        wantF[i * 3 + 2] = wantF[i * 3 + 2] * (1 - idleFade) + ib * idleFade;
        for (int c = 0; c < 3; c++) want[i * 3 + c] = (uint8_t)(wantF[i * 3 + c] + 0.5f);
      }
      if (idleFade > 0.995f) {  // ganz im Leerlauf: alten Echtzeit-Rest vergessen
        portENTER_CRITICAL(&frameMux);
        memset(target, 0, sizeof(target));
        portEXIT_CRITICAL(&frameMux);
        for (int i = 0; i < MAX_LEDS * 3; i++) { springPos[i] = 0; springVel[i] = 0; }
      }
    }

    lastTick = t0;
    if (tm != TEST_NONE) for (int i = 0; i < n * 3; i++) { springPos[i] = wantF[i]; springVel[i] = 0; }
    memcpy(viewWant, want, n * 3);

    // ---- Ausgabe: genau eine Glättung (die Feder oben), hier keine zweite ----
    float *outBuf = wantF;

    // ---- Helligkeit + Strombegrenzung (in Kommazahlen, damit dunkle Töne nicht stufig werden) ----
    // ---- Gamma (nur WS2812B; der RGB-Streifen hat seine eigene in ledShow) ----
    // Videofarben sind gamma-codiert, die LEDs leuchten linear: ohne diese Kurve mischte sich in kräftige Farben
    // Weiß (Rot wurde rosa, Pink weißlich). Erst hier am Ausgang, damit Glättung und Filter unverändert bleiben.
    static float gLut[257];
    static int gLutFor = -1;
    if (gLutFor != cfg.ledGamma) {
      gLutFor = cfg.ledGamma;
      for (int k = 0; k <= 255; k++) gLut[k] = 255.0f * powf(k / 255.0f, cfg.ledGamma / 10.0f);
      gLut[256] = gLut[255];
    }
    if (!analogOn && cfg.ledGamma != 10) {
      for (int i = 0; i < n * 3; i++) {
        float x = outBuf[i];
        if (x <= 0) { outBuf[i] = 0; continue; }
        if (x >= 255) { outBuf[i] = 255; continue; }
        int k = (int)x;
        outBuf[i] = gLut[k] + (gLut[k + 1] - gLut[k]) * (x - k);
      }
    }
    float bscale = cfg.brightness / 255.0f;
    float sumF = 0;
    for (int i = 0; i < n * 3; i++) sumF += outBuf[i] * bscale;
    int mA = (int)(sumF * cfg.mAPerChannel / 255.0f) + n;  // + ~1 mA Ruhestrom je LED
    estCurrent = mA;
    limiting = false;
    // Nur für WS2812B: beim normalen RGB-Streifen sind die "LEDs" nur Zonen, die Schätzung passt dort nicht
    // (490 Zonen bei Weiß = ~29 A geschätzt -> der Streifen würde grundlos auf ~34 % gedimmt).
    if (!analogOn && cfg.maxCurrent > 0 && mA > cfg.maxCurrent) {
      float s = (float)(cfg.maxCurrent - n) / max(1, mA - n);
      if (s < 0) s = 0;
      bscale *= s;
      limiting = true;
      dgLim++;
    }
    // Flacker-Filter (wie HyperHDR "antiFlickeringFilter"): ein Kanal ändert seinen 8-Bit-Wert erst, wenn der
    // genaue Wert um mehr als eine halbe Stufe vom zuletzt ausgegebenen abweicht. Sonst springt eine dunkle LED
    // zwischen z. B. 2 und 3 hin und her - das sieht man als Flackern. Zeitliches Dithering (feinere Stufen,
    // kann bei WS2812B aber flimmern) gibt es weiterhin als Option.
    bool dith = cfg.dither && !analogOn && tm == TEST_NONE;
    float wb[3] = {cfg.wbR / 100.0f, cfg.wbG / 100.0f, cfg.wbB / 100.0f};
    for (int i = 0; i < n * 3; i++) {
      float v = outBuf[i] * bscale * wb[i % 3];
      if (v < 0) v = 0; else if (v > 255) v = 255;
      int o;
      if (dith && v > 0.05f) {
        float a = v + ditherAcc[i];
        o = (int)a; if (o > 255) o = 255;
        ditherAcc[i] = a - o;
      } else {
        if (tm != TEST_NONE || fabsf(v - lastOutF[i]) > 0.49f) lastOutF[i] = v;
        o = (int)(lastOutF[i] + 0.5f);
        ditherAcc[i] = 0;
      }
      if (abs(o - (int)frame[i]) >= 8) dgBig++;
      frame[i] = (uint8_t)(o > 255 ? 255 : o);
    }

    ledShow(frame);

    // ---- Statistik ----
    fpsN++; outFrames++;
    if (t0 - fpsT0 >= 1000) {
      float dt = (t0 - fpsT0) / 1000.0f;
      outFps = fpsN / dt;
      rtFps = (rtFrames - rtN0) / dt;
      rtN0 = rtFrames; fpsN = 0; fpsT0 = t0;
    }
    uint32_t spent = millis() - t0;
    vTaskDelay(pdMS_TO_TICKS(spent < periodMs ? periodMs - spent : 1));
  }
}

// ------------------------------------------------------------------ Web
WebServer server(80);
DNSServer dns;
bool apMode = false;

// Schutz gegen DNS-Rebinding: nur Anfragen an die eigene IP bzw. den eigenen Namen beantworten.
bool hostOk() {
  String h = server.hostHeader();
  int c = h.indexOf(':'); if (c >= 0) h = h.substring(0, c);
  h.toLowerCase();
  if (h.length() == 0) return true;
  String name = cfg.hostname; name.toLowerCase();
  return h == WiFi.localIP().toString() || h == WiFi.softAPIP().toString() || h == name || h == name + ".local";
}

// Für alles, was liest oder ändert: richtiger Host + eigener Header (fremde Webseiten können ihn
// nicht setzen, ohne dass der Browser vorher fragt - und diese Frage beantwortet der ESP32 nie)
// + Admin-Passwort, falls gesetzt (auch im Einrichtungsmodus).
bool guard() {
  if (!hostOk()) { server.send(403, "text/plain", "Host nicht erlaubt"); return false; }
  if (server.header("X-AmbiSync") != "1") { server.send(403, "text/plain", "Header fehlt"); return false; }
  if (cfg.adminPass.length() == 0) return true;
  if (server.authenticate("admin", cfg.adminPass.c_str())) return true;
  server.requestAuthentication(BASIC_AUTH, "AmbiSync");
  return false;
}
bool authOk() { return guard(); }

String jsonEsc(const String &s) {
  String o; o.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') { o += '\\'; o += c; }
    else if ((uint8_t)c < 0x20) o += ' ';
    else o += c;
  }
  return o;
}

// TV-Tokens prüfen: nur "name=zahl" und die Wörter pause/run, nichts anderes geht an den Fernseher.
String sanitizeTokens(const String &in) {
  String out;
  int start = 0;
  String s = in + ",";
  for (int i = 0; i < (int)s.length(); i++) {
    char c = s[i];
    if (c == ',' || c == '\n' || c == ' ' || c == ';') {
      String t = s.substring(start, i);
      t.trim();
      start = i + 1;
      if (t.length() == 0 || t.length() > 24) continue;
      bool ok = true;
      t.toLowerCase();
      if (t == "pause" || t == "run") ok = true;
      else {
        int eq = t.indexOf('=');
        if (eq <= 0) ok = false;
        for (int j = 0; ok && j < (int)t.length(); j++) {
          char ch = t[j];
          if (j < eq) ok = isalnum(ch);
          else if (j > eq) ok = isdigit(ch) || ch == '.' || ch == '-';
        }
        if (ok) {
          // Positivliste: nur Einstellungen, die die TV-App kennt und die nichts außer Farben beeinflussen
          static const char *ALLOWED[] = {"map", "rev", "test", "leds", "alpha", "gain", "gamma", "sat", "hdr", "gamut",
                                          "zs", "fps", "ag", "gmin", "gmax", "atau", "ppibars", "psleep", "pz", "psat", "peak",
                                          "black", "afast", "acut", "spatial", "bars", "barhold", "brows", "bthr", "punch", "floor",
                                          "stale", "stalevel", "ui", "uifps", "uithr", "uistale"};
          String k = t.substring(0, eq);
          ok = false;
          for (const char *a : ALLOWED) if (k == a) { ok = true; break; }
        }
      }
      if (ok) { if (out.length()) out += ","; out += t; }
    }
  }
  return out;
}

void handleStatus() {
  uint32_t now = millis();
  uint32_t lrt = lastRealtimeMs;
  int32_t rtAge = lrt ? (int32_t)(now - lrt) : -1;
  if (lrt && rtAge < 0) rtAge = 0;
  bool rt = lrt != 0 && (realtimeTimeoutMs == 0 || rtAge < (int32_t)rtAllowMs());
  String j = "{";
  j += "\"fw\":\"" FW_VERSION "\",";
  j += "\"ap\":" + String(apMode ? "true" : "false") + ",";
  j += "\"ip\":\"" + (apMode ? WiFi.softAPIP().toString() : WiFi.localIP().toString()) + "\",";
  j += "\"host\":\"" + jsonEsc(cfg.hostname) + "\",";
  j += "\"rssi\":" + String(apMode ? 0 : WiFi.RSSI()) + ",";
  j += "\"txp\":" + String((int)WiFi.getTxPower() / 4.0f, 1) + ",";
  j += "\"uptime\":" + String(now / 1000) + ",";
  j += "\"heap\":" + String(ESP.getFreeHeap()) + ",";
  j += "\"leds\":" + String(cfg.ledCount) + ",";
  j += "\"pin\":" + String(cfg.ledPin) + ",";
  j += "\"ledOk\":" + String(rmtPin >= 0 || analogOn ? "true" : "false") + ",";
  j += "\"type\":" + String(cfg.stripType) + ",";
  j += "\"outFps\":" + String(outFps, 1) + ",";
  j += "\"rt\":{\"active\":" + String(rt ? "true" : "false") +
       ",\"fps\":" + String(rtFps, 1) +
       ",\"packets\":" + String((uint32_t)rtPackets) +
       ",\"rejected\":" + String((uint32_t)rtRejected) +
       ",\"proto\":\"" + String(rtProtocol) + "\"" +
       ",\"source\":\"" + (lastRealtimeMs ? IPAddress(rtSourceIp).toString() : String("")) + "\"" +
       ",\"ageMs\":" + String(rtAge) +
       ",\"intervalMs\":" + String(frameIntervalMs, 0) +
       ",\"glideMs\":" + String(glideMsNow, 0) + "},";
  j += "\"current\":" + String(estCurrent) + ",";
  j += "\"limiting\":" + String(limiting ? "true" : "false") + ",";
  j += "\"test\":" + String(testMode) + ",";
  j += "\"tvPaused\":" + String(tvPaused() ? "true" : "false") + ",";
  j += "\"ble\":{\"on\":" + String(cfg.ble ? "true" : "false") + ",\"running\":" + String(bleRunning ? "true" : "false") +
       ",\"connected\":" + String(bleConnected ? "true" : "false") + ",\"writes\":" + String((uint32_t)bleWrites) +
       ",\"bytes\":" + String((uint32_t)bleBytes) + ",\"connects\":" + String((uint32_t)bleConnects) +
       ",\"mtu\":" + String((unsigned)bleMtu) + ",\"discs\":" + String((int)bleDiscs) + ",\"discWhy\":" + String((int)bleDiscReason) + ",\"mac\":\"" + String(bleMacStr) + "\",\"built\":" + String(AMBI_BLE ? "true" : "false") + "},";
  static char tvCopy[1401];
  portENTER_CRITICAL(&tvMux);
  memcpy(tvCopy, tvStatusBuf, sizeof(tvCopy));
  uint32_t tvMs = tvStatusMs, tvIpCopy = tvIpNum;
  portEXIT_CRITICAL(&tvMux);
  j += "\"tvAgeMs\":" + String(tvMs ? (int)(now - tvMs) : -1) + ",";
  j += "\"tvIp\":\"" + (tvMs ? IPAddress(tvIpCopy).toString() : String("")) + "\",";
  j += "\"tv\":" + (tvCopy[0] == '{' ? String(tvCopy) : String("null"));
  j += "}";
  server.send(200, "application/json", j);
}

void handleGetConfig() {
  if (!authOk()) return;
  String j = "{";
  j += "\"ssid\":\"" + jsonEsc(cfg.ssid) + "\",";
  j += "\"host\":\"" + jsonEsc(cfg.hostname) + "\",";
  j += "\"hasAdmin\":" + String(cfg.adminPass.length() ? "true" : "false") + ",";
  j += "\"pin\":" + String(cfg.ledPin) + ",";
  j += "\"leds\":" + String(cfg.ledCount) + ",";
  j += "\"type\":" + String(cfg.stripType) + ",";
  j += "\"pinR\":" + String(cfg.pinR) + ",\"pinG\":" + String(cfg.pinG) + ",\"pinB\":" + String(cfg.pinB) + ",\"pinW\":" + String(cfg.pinW) + ",\"rgbMode\":" + String(cfg.rgbMode) + ",";
  j += "\"order\":" + String(cfg.colorOrder) + ",";
  j += "\"bri\":" + String(cfg.brightness) + ",";
  j += "\"maxmA\":" + String(cfg.maxCurrent) + ",";
  j += "\"mAch\":" + String(cfg.mAPerChannel) + ",";
  j += "\"smooth\":" + String(cfg.smoothing) + ",";
  j += "\"dither\":" + String(cfg.dither) + ",";
  j += "\"lgam\":" + String(cfg.ledGamma) + ",";
  j += "\"ble\":" + String(cfg.ble) + ",";
  j += "\"mode\":" + String(cfg.mode) + ",";
  j += "\"wbR\":" + String(cfg.wbR) + ",\"wbG\":" + String(cfg.wbG) + ",\"wbB\":" + String(cfg.wbB) + ",";
  j += "\"idle\":" + String(cfg.idleMode) + ",";
  char col[8]; snprintf(col, sizeof(col), "#%06X", (unsigned)(cfg.idleColor & 0xFFFFFF));
  j += "\"idleCol\":\"" + String(col) + "\",";
  j += "\"idleBri\":" + String(cfg.idleBrightness) + ",";
  j += "\"allow\":\"" + jsonEsc(cfg.allowIp) + "\",";
  j += "\"tv\":\"" + jsonEsc(cfg.tvTokens) + "\"";
  j += "}";
  server.send(200, "application/json", j);
}

int argInt(const char *n, int def, int lo, int hi) {
  if (!server.hasArg(n) || server.arg(n).length() == 0) return def;
  return constrain(server.arg(n).toInt(), lo, hi);
}

void handleSetConfig() {
  if (!authOk()) return;
  bool reLed = false, reboot = false;
  if (server.hasArg("admin")) {
    String a = server.arg("admin");
    if (a.length() > 0 && a.length() < 6) { LOG("Web: NICHT gespeichert – Admin-Passwort zu kurz (min. 6 Zeichen)"); server.send(400, "application/json", "{\"ok\":false,\"error\":\"Passwort zu kurz (min. 6)\"}"); return; }
    if (a.length() >= 6) cfg.adminPass = a;   // leeres Feld = unverändert
  }
  if (server.hasArg("type") && server.arg("type").length()) {
    int t = argInt("type", cfg.stripType, 0, 1);
    int r = argInt("pinR", cfg.pinR, 0, 48), g = argInt("pinG", cfg.pinG, 0, 48), b = argInt("pinB", cfg.pinB, 0, 48);
    int wp = argInt("pinW", cfg.pinW, -1, 48);
    if (t == 1 && wp >= 0 && (!pinSafe(wp) || wp == r || wp == g || wp == b)) {
      LOG("Web: NICHT gespeichert – Weiß-Pin %d ungültig oder doppelt", wp);
      server.send(400, "application/json", "{\"ok\":false,\"error\":\"Weiß-Pin ungültig oder doppelt (-1 = keiner)\"}"); return;
    }
    if (wp != cfg.pinW) reLed = true;
    cfg.pinW = wp;
    cfg.rgbMode = argInt("rgbMode", cfg.rgbMode, 0, 1);
    if (t == 1 && (!pinSafe(r) || !pinSafe(g) || !pinSafe(b) || r == g || r == b || g == b)) {
      LOG("Web: NICHT gespeichert – RGB-Pins ungültig oder doppelt (%d/%d/%d)", r, g, b);
      server.send(400, "application/json", "{\"ok\":false,\"error\":\"RGB-Pins ungültig oder doppelt\"}"); return;
    }
    if (t != cfg.stripType || r != cfg.pinR || g != cfg.pinG || b != cfg.pinB) reLed = true;
    cfg.stripType = t; cfg.pinR = r; cfg.pinG = g; cfg.pinB = b;
  }
  if (server.hasArg("pin") && server.arg("pin").length()) {
    int p = argInt("pin", cfg.ledPin, 0, 48);
    if (!pinSafe(p)) { server.send(400, "application/json", "{\"ok\":false,\"error\":\"Dieser Pin ist nicht erlaubt (Flash/PSRAM/USB)\"}"); return; }
    if (p != cfg.ledPin) { cfg.ledPin = p; reLed = true; }
  }
  if (server.hasArg("leds")) { int l = argInt("leds", cfg.ledCount, 1, MAX_LEDS); if (l != cfg.ledCount) { cfg.ledCount = l; reLed = true; } }
  cfg.colorOrder = argInt("order", cfg.colorOrder, 0, 5);
  cfg.brightness = argInt("bri", cfg.brightness, 0, 255);
  cfg.maxCurrent = argInt("maxmA", cfg.maxCurrent, 0, 100000);
  cfg.mAPerChannel = argInt("mAch", cfg.mAPerChannel, 1, 60);
  cfg.smoothing = argInt("smooth", cfg.smoothing, 0, 95);
  cfg.dither = argInt("dither", cfg.dither, 0, 1);
  cfg.ledGamma = argInt("lgam", cfg.ledGamma, 10, 30);
  if (server.hasArg("ble")) { int b = argInt("ble", cfg.ble, 0, 1); if (b != cfg.ble) { cfg.ble = b; reboot = true; } }
  cfg.mode = argInt("mode", cfg.mode, 0, 4);
  cfg.wbR = argInt("wbR", cfg.wbR, 0, 100); cfg.wbG = argInt("wbG", cfg.wbG, 0, 100); cfg.wbB = argInt("wbB", cfg.wbB, 0, 100);
  cfg.idleMode = argInt("idle", cfg.idleMode, 0, 1);
  if (server.hasArg("idleCol")) {
    String c = server.arg("idleCol"); c.replace("#", "");
    cfg.idleColor = strtoul(c.c_str(), nullptr, 16) & 0xFFFFFF;
  }
  cfg.idleBrightness = argInt("idleBri", cfg.idleBrightness, 0, 255);
  if (server.hasArg("allow")) { String a = server.arg("allow"); a.trim(); IPAddress tmp; cfg.allowIp = (a.length() == 0 || tmp.fromString(a)) ? a : cfg.allowIp; applyAllowIp(); }
  if (server.hasArg("tv")) cfg.tvTokens = sanitizeTokens(server.arg("tv"));
  if (server.hasArg("host")) { String h = server.arg("host"); h.trim(); if (h.length() > 0 && h.length() < 32) { if (h != cfg.hostname) reboot = true; cfg.hostname = h; } }
  if (server.hasArg("ssid") && cfg.adminPass.length() == 0) {
    LOG("Web: WLAN NICHT gespeichert – zuerst ein Admin-Passwort (min. 6 Zeichen) festlegen");
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"Bitte zuerst ein Admin-Passwort (min. 6 Zeichen) festlegen\"}");
    return;
  }
  if (server.hasArg("ssid")) { String s = server.arg("ssid"); s.trim(); if (s.length()) { cfg.ssid = s; reboot = true; } }
  if (server.hasArg("pass") && server.hasArg("ssid")) { if (server.arg("pass") != "********") { cfg.pass = server.arg("pass"); reboot = true; } }
  saveSettings();
  {
    String keys;
    for (int i = 0; i < server.args(); i++) { if (keys.length()) keys += ", "; keys += server.argName(i); }
    LOG("Web: Einstellungen gespeichert (%s)%s", keys.c_str(), reboot ? " – Neustart folgt" : "");
  }
  if (reLed) ledReinit = true;
  server.send(200, "application/json", String("{\"ok\":true,\"reboot\":") + (reboot ? "true" : "false") + "}");
  if (reboot) { delay(500); ESP.restart(); }
}

void handleTest() {
  if (!authOk()) return;
  String m = server.arg("m");
  int t = TEST_NONE;
  if (m == "edges") t = TEST_EDGES;
  else if (m == "first") t = TEST_FIRST;
  else if (m == "white") t = TEST_WHITE;
  else if (m == "rainbow") t = TEST_RAINBOW;
  else if (m == "off") t = TEST_OFF;
  testMode = t;
  testUntilMs = t == TEST_NONE ? 0 : millis() + 60000;  // Testbild läuft höchstens 60 s
  LOG("Test: %s", t == TEST_NONE ? "beendet" : m.c_str());
  server.send(200, "application/json", "{\"ok\":true}");
}

// "Update vorbereiten": die TV-App hört auf, Bilder aufzunehmen, bleibt aber am Leben. Wird sie danach
// (z. B. vom TizenBrew Installer) beendet, ist keine Aufnahme mitten im Lauf, und die Video-Ebene des
// Fernsehers bleibt heil (sonst rc=-2 bis zum nächsten echten Neustart). Läuft nach 20 min von selbst ab.
static volatile uint32_t tvPauseUntil = 0;
bool tvPaused() { return tvPauseUntil && (int32_t)(tvPauseUntil - millis()) > 0; }

void handleTvPause() {
  if (!authOk()) return;
  bool on = server.arg("on") == "1";
  tvPauseUntil = on ? (millis() + 20UL * 60 * 1000) | 1 : 0;
  LOG(on ? "TV-App: Aufnahme angehalten (Update vorbereiten, max. 20 min)" : "TV-App: Aufnahme läuft wieder");
  server.send(200, "application/json", "{\"ok\":true}");
}

// Die TV-App fragt hier ihre Einstellungen ab (alle 250 ms). Keine Anmeldung: der Inhalt sind nur
// geprüfte Zahlenwerte, die der Nutzer in dieser Oberfläche gesetzt hat.
void handleTvControl() {
  if (!sourceAllowed(server.client().remoteIP()) && cfg.allowIp.length()) { server.send(403, "text/plain", ""); return; }
  String body = cfg.tvTokens;
  // Plug & Play: die TV-App übernimmt die LED-Anzahl sofort, ohne Neustart (außer sie ist dort fest eingestellt)
  if (cfg.stripType == 0 && tokenInt(cfg.tvTokens, "leds", -1) < 0) body = body.length() ? body + ",leds=" + String(cfg.ledCount) : "leds=" + String(cfg.ledCount);
  // Die TV-App dimmt ab Werk nach 6 s ohne Bildänderung auf 35 % und springt bei jeder kleinen Änderung
  // zurück: ruhige Szenen "atmen". Erst nach 60 s Standbild (Pause, geschlossenes Video) abdunkeln.
  String tk = String(",") + cfg.tvTokens + ",";
  auto add = [&](const char *k, float v) {
    if (tk.indexOf(String(",") + k + "=") >= 0) return;   // von Hand gesetzt: hat Vorrang
    body = body.length() ? body + "," + k + "=" + String(v, 2) : String(k) + "=" + String(v, 2);
  };
  if (cfg.mode < 4) {
    const ModePreset &m = MODES[cfg.mode];
    add("alpha", m.alpha); add("afast", m.afast); add("sat", m.sat); add("ag", 0); add("punch", 0);
  } else {
    add("alpha", 1.0f); add("afast", 1.0f); add("ag", 0); add("punch", 0);   // geglättet wird nur im ESP32
  }
  // Ersatz-Bildquelle (Samsung-Farbmessung, bei DRM-Inhalten): ab Werk 24 Messpunkte nacheinander mit je
  // 40 ms Wartezeit -> jeder Punkt nur ~1x pro Sekunde neu, die LEDs springen dann im Sekundentakt.
  // 10 Punkte mit 17 ms (gut eine Bildwechselzeit bei 60 Hz) sind ~5x schneller; die App verteilt sie auf alle LEDs.
  if (tokenInt(cfg.tvTokens, "pz", -1) < 0) body = body.length() ? body + ",pz=10" : String("pz=10");
  if (tokenInt(cfg.tvTokens, "psleep", -99) == -99) body = body.length() ? body + ",psleep=6" : String("psleep=6");
  if (tokenInt(cfg.tvTokens, "stale", -1) < 0) body = body.length() ? body + ",stale=60000" : String("stale=60000");
  // Bluetooth-Test: TV-App soll die Farben per Bluetooth schicken (Adresse als Zahl, Tokens sind nur Zahlen)
  if (tokenInt(cfg.tvTokens, "ble", -1) < 0) {
    String b = (cfg.ble && bleRunning) ? String("ble=1,blemac=") + String((unsigned long long)bleMacNum) : String("ble=0");
    body = body.length() ? body + "," + b : b;
  }
  if (tvPaused()) body = body.length() ? body + ",pause" : String("pause");
  else if (body.indexOf("pause") < 0) body = body.length() ? body + ",run" : String("run");
  server.send(200, "text/plain", body);
}


// ---- Bluetooth-Test: Farben per Bluetooth LE ----
// Eigener Dienst mit einer beschreibbaren Eigenschaft. Jeder Schreibvorgang ist ein normales WLED-Paket
// (DNRGB: [4, Zeitlimit, StartHi, StartLo, R,G,B ...]), also derselbe Weg wie per WLAN.
#define BLE_SVC_UUID "a3b5f001-7a6d-4b1e-9c2f-616d62690001"
#define BLE_CHR_UUID "a3b5f002-7a6d-4b1e-9c2f-616d62690001"

#if AMBI_BLE
// NimBLE-Arduino meldet sich beim Arduino-Core nicht als BLE-Nutzer an; ohne das gäbe der Core den
// BLE-Speicher des Controllers schon beim Start frei und NimBLE könnte nicht starten. Ohne Bluetooth-Test
// gibt setup() den Speicher selbst frei.
bool bleInUse() { return true; }

class AmbiBleServerCb : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer *s, NimBLEConnInfo &ci) override {
    bleConnected = true; bleConnects++; bleConnHandle = ci.getConnHandle();
    // kurzes Verbindungsintervall (7,5-15 ms) und lange Pakete (DLE 251 Byte): ein Bild mit 490 LEDs sind
    // 3 Schreibvorgänge à ~500 Byte, das braucht sonst mehrere Intervalle und die Farben kommen ruckelig an
    // Zeitlimit 6 s statt 3 s: WLAN und Bluetooth teilen sich die Antenne, bei schwachem WLAN fehlen dem
    // Bluetooth sonst zu lange die Sendezeiten und die Verbindung reißt ab
    s->updateConnParams(ci.getConnHandle(), 6, 12, 0, 600);
    s->setDataLen(ci.getConnHandle(), 251);
    // Größere Pakete selbst aushandeln: der Fernseher fragt zwar nach 517, bleibt aber gemessen bei 23 Byte
    // (20 Byte Nutzlast -> ~90 Schreibvorgänge je Bild, nur 2 Bilder/s). Den MTU-Austausch darf auch der
    // ESP32 anstoßen; das Ergebnis gilt für die ganze Verbindung.
    int rc = ble_gattc_exchange_mtu(ci.getConnHandle(), nullptr, nullptr);
    if (rc != 0) bleMtuNote = rc;
  }
  void onMTUChange(uint16_t mtu, NimBLEConnInfo &) override { bleMtu = mtu; }
  void onDisconnect(NimBLEServer *, NimBLEConnInfo &, int reason) override {
    bleConnected = false; bleDiscReason = reason; bleDiscs++;
    NimBLEDevice::startAdvertising();   // nicht darauf verlassen, dass NimBLE das selbst tut: sonst findet der Fernseher den ESP32 nicht wieder
  }
};
class AmbiBleChrCb : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic *c, NimBLEConnInfo &) override {
    NimBLEAttValue v = c->getValue();
    size_t n = v.size();
    if (n < 2) return;
    bleWrites++; bleBytes += n;
    rtPackets++;
    handleRealtime(v.data(), n, IPAddress(rtSourceIp), true);
  }
};

void bleStart() {
  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_BT);
  bleMacNum = 0;
  for (int i = 0; i < 6; i++) bleMacNum = (bleMacNum << 8) | mac[i];
  snprintf(bleMacStr, sizeof(bleMacStr), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  if (!NimBLEDevice::init("AmbiSync")) { LOG("Bluetooth: Start fehlgeschlagen"); return; }
  // 515 statt 517: die TV-App schreibt Stücke von MTU-3 Byte, und ein Attribut darf höchstens 512 Byte haben
  NimBLEDevice::setMTU(515);
  NimBLEServer *srv = NimBLEDevice::createServer();
  srv->setCallbacks(new AmbiBleServerCb());
  NimBLEService *svc = srv->createService(BLE_SVC_UUID);
  NimBLECharacteristic *chr = svc->createCharacteristic(BLE_CHR_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
  chr->setCallbacks(new AmbiBleChrCb());
  svc->start();
  NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
  adv->addServiceUUID(BLE_SVC_UUID);
  adv->setName("AmbiSync");
  adv->enableScanResponse(true);
  adv->start();
  bleRunning = true;
  LOG("Bluetooth: an (NimBLE), Adresse %s, wartet auf den Fernseher (Speicher frei %u KB)", bleMacStr, (unsigned)(ESP.getFreeHeap() / 1024));
}
#else
void bleStart() { LOG("Bluetooth: in dieser Firmware nicht enthalten (AMBI_BLE=0)"); }
#endif

// ---- WLAN-Suche (synchron, dauert 2–5 s; Ergebnis wird zwischengespeichert) ----
static String scanJson = "[]";

void buildScan(int n) {
  int idx[64]; int m = 0;
  for (int i = 0; i < n && m < 64; i++) {           // doppelte Namen zusammenfassen (stärkstes Signal)
    String ss = WiFi.SSID(i);
    if (ss.length() == 0) continue;
    bool dup = false;
    for (int k = 0; k < m; k++) if (WiFi.SSID(idx[k]) == ss) { dup = true; if (WiFi.RSSI(i) > WiFi.RSSI(idx[k])) idx[k] = i; break; }
    if (!dup) idx[m++] = i;
  }
  for (int x = 0; x < m; x++) for (int y = x + 1; y < m; y++) if (WiFi.RSSI(idx[y]) > WiFi.RSSI(idx[x])) { int t = idx[x]; idx[x] = idx[y]; idx[y] = t; }
  String j = "[";
  LOG("WLAN-Suche: %d Netze gefunden%s", m, m ? ":" : " – ist der Router an? Nur 2,4-GHz-Netze werden angezeigt");
  for (int k = 0; k < m; k++) {
    int i = idx[k];
    bool open = WiFi.encryptionType(i) == WIFI_AUTH_OPEN;
    if (k) j += ",";
    j += "{\"ssid\":\"" + jsonEsc(WiFi.SSID(i)) + "\",\"rssi\":" + String(WiFi.RSSI(i)) + ",\"ch\":" + String(WiFi.channel(i)) +
         ",\"open\":" + (open ? "true" : "false") + "}";
    LOG("   %2d. %-28s %4d dBm  Kanal %2d  %s", k + 1, WiFi.SSID(i).c_str(), (int)WiFi.RSSI(i), (int)WiFi.channel(i), open ? "offen" : "verschlüsselt");
  }
  j += "]";
  scanJson = j;
}

// Sucht WLANs. Läuft der Einrichtungsmodus und versucht der ESP32 parallel das Heim-WLAN,
// wird dieser Versuch für die Suche kurz angehalten (sonst verweigert der Treiber die Suche).
int doScan() {
  uint32_t t0 = millis();
  wifi_mode_t mode = WiFi.getMode();
  LOG("WLAN-Suche startet (Modus %s) ...", mode == WIFI_AP ? "AP" : mode == WIFI_STA ? "STA" : mode == WIFI_AP_STA ? "AP+STA" : "aus");
  if (mode == WIFI_AP || mode == WIFI_OFF) { WiFi.mode(mode == WIFI_AP ? WIFI_AP_STA : WIFI_STA); delay(100); }
  bool paused = false;
  if (WiFi.status() != WL_CONNECTED && cfg.ssid.length()) { WiFi.disconnect(false); delay(100); paused = true; }
  WiFi.scanDelete();
  int n = WiFi.scanNetworks(false, false);
  if (n < 0) {
    LOG("WLAN-Suche: 1. Versuch fehlgeschlagen (Code %d) – zweiter Versuch", n);
    if (WiFi.status() != WL_CONNECTED) WiFi.disconnect(false);
    delay(300);
    n = WiFi.scanNetworks(false, false, true, 200);   // passiv: hört nur zu, klappt auch während der Treiber beschäftigt ist
  }
  if (n < 0) LOG("WLAN-Suche FEHLGESCHLAGEN (Code %d) nach %u ms", n, (unsigned)(millis() - t0));
  else { LOG("WLAN-Suche fertig nach %u ms", (unsigned)(millis() - t0)); buildScan(n); }
  WiFi.scanDelete();
  if (paused) { LOG("WLAN: Heim-WLAN \"%s\" wird weiter versucht", cfg.ssid.c_str()); wifiBegin(cfg.ssid.c_str(), cfg.pass.c_str()); }
  return n;
}

void handleScan() {
  LOG("Web: WLAN-Liste angefragt von %s%s", server.client().remoteIP().toString().c_str(), server.arg("refresh") == "1" ? " (neu suchen)" : "");
  if (!authOk()) { LOG("Web: WLAN-Liste abgelehnt (Host \"%s\", Anmeldung/Header fehlt)", server.hostHeader().c_str()); return; }
  int n = 0;
  if (server.arg("refresh") == "1" || scanJson == "[]") n = doScan();
  server.send(200, "application/json", String("{\"running\":false,\"error\":") + (n < 0 ? String(n) : "0") + ",\"list\":" + scanJson + "}");
}

// Live-Ansicht: was vom Fernseher ankommt ("in") und was an die LEDs geht ("out")
static void hexAppend(String &o, const uint8_t *d, int len) {
  static const char HX[] = "0123456789abcdef";
  for (int i = 0; i < len; i++) { o += HX[d[i] >> 4]; o += HX[d[i] & 15]; }
}
static int tokenInt(const String &tokens, const char *key, int def) {
  String t = "," + tokens + ",";
  String k = String(",") + key + "=";
  int p = t.indexOf(k);
  if (p < 0) return def;
  return t.substring(p + k.length()).toInt();
}
void handleLeds() {
  if (!hostOk()) { server.send(403, "text/plain", ""); return; }
  int n = rmtLeds;
  if (n < 1 || n > MAX_LEDS) n = cfg.ledCount;
  static uint8_t in[MAX_LEDS * 3], out[MAX_LEDS * 3];
  memcpy(in, viewWant, n * 3);
  memcpy(out, frame, n * 3);
  char tvz[12] = "";
  String tvSt, tvUiErr, tvFps, tvBack;
  {
    static char js[1401];
    portENTER_CRITICAL(&tvMux); memcpy(js, tvStatusBuf, sizeof(js)); portEXIT_CRITICAL(&tvMux);
    js[sizeof(js) - 1] = 0;
    String z = jget(js, "zones", nullptr);
    strlcpy(tvz, z.c_str(), sizeof(tvz));
    if (tvStatusMs && (int32_t)(millis() - tvStatusMs) < 6000) {
      const char *ui = strstr(js, "\"ui\":{");
      tvSt = jget(js, "status", nullptr); tvFps = jget(js, "fps", nullptr); tvBack = jget(js, "backend", nullptr);
      if (ui) tvUiErr = jget(js, "err", ui);
    }
  }
  uint32_t now = millis(), lrt = lastRealtimeMs;
  bool rt = lrt != 0 && (realtimeTimeoutMs == 0 || (int32_t)(now - lrt) < (int32_t)rtAllowMs());
  String j; j.reserve(n * 12 + 400);
  j += "{\"n\":" + String(n) + ",\"type\":" + String(cfg.stripType) + ",\"zones\":" + String(atoi(tvz) > 0 ? atoi(tvz) : n);
  j += ",\"map\":" + String(tokenInt(cfg.tvTokens, "map", 0)) + ",\"rev\":" + String(tokenInt(cfg.tvTokens, "rev", 0));
  j += ",\"rt\":" + String(rt ? "true" : "false") + ",\"test\":" + String(testMode != TEST_NONE ? "true" : "false");
  j += ",\"src\":\"" + String(rt ? (const char *)rtProtocol : "-") + "\",\"fps\":" + String((float)rtFps, 1) + ",\"outFps\":" + String((float)outFps, 0);
  j += ",\"bri\":" + String(cfg.brightness) + ",\"mA\":" + String((int)estCurrent) + ",\"lim\":" + String(limiting ? "true" : "false");
  j += ",\"avg\":[" + String(analogRgb[0]) + "," + String(analogRgb[1]) + "," + String(analogRgb[2]) + "]";
  j += ",\"pwm\":[" + String(analogPwm[0]) + "," + String(analogPwm[1]) + "," + String(analogPwm[2]) + "," + String(aPin[3] >= 0 ? (int)analogPwm[3] : -1) + "]";
  j += ",\"pins\":[" + String(cfg.pinR) + "," + String(cfg.pinG) + "," + String(cfg.pinB) + "," + String(cfg.pinW) + "],\"pin\":" + String(cfg.ledPin);
  j += ",\"tv\":" + String(tvSt.length() || tvBack.length() ? "true" : "false");
  j += ",\"tvSt\":\"" + jsonEsc(tvSt) + "\",\"tvUi\":\"" + jsonEsc(tvUiErr) + "\",\"tvBack\":\"" + jsonEsc(tvBack) + "\",\"tvFps\":" + String(tvFps.length() ? tvFps.toFloat() : 0, 1);
  j += ",\"in\":\""; hexAppend(j, in, n * 3);
  j += "\",\"out\":\""; hexAppend(j, out, n * 3);
  j += "\"}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", j);
}

void handleLog() {
  if (!hostOk()) { server.send(403, "text/plain", ""); return; }
  if (cfg.adminPass.length() && !apMode && !server.authenticate("admin", cfg.adminPass.c_str())) { server.requestAuthentication(BASIC_AUTH, "AmbiSync"); return; }
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "text/plain; charset=utf-8", logText());
}

// Letzter Absturz aus dem Core-Dump im Flash (Partition "coredump"). Die Adressen dekodiert man mit
// xtensa-esp32-elf-addr2line und der .elf-Datei mit passendem SHA256. POST /api/crash/clear löscht ihn.
void handleCrash() {
  if (!hostOk()) { server.send(403, "text/plain", ""); return; }
  if (cfg.adminPass.length() && !server.authenticate("admin", cfg.adminPass.c_str())) { server.requestAuthentication(BASIC_AUTH, "AmbiSync"); return; }
  server.sendHeader("Cache-Control", "no-store");
  if (esp_core_dump_image_check() != ESP_OK) { server.send(200, "text/plain", "kein Absturzbericht im Flash"); return; }
  static esp_core_dump_summary_t s;   // ~250 Byte, nicht auf den Stack
  if (esp_core_dump_get_summary(&s) != ESP_OK) { server.send(500, "text/plain", "Absturzbericht nicht lesbar"); return; }
  char b[96];
  String o = "task=" + String(s.exc_task);
#if CONFIG_IDF_TARGET_ARCH_XTENSA
  snprintf(b, sizeof(b), " pc=0x%08x cause=0x%x vaddr=0x%08x", (unsigned)s.exc_pc, (unsigned)s.ex_info.exc_cause, (unsigned)s.ex_info.exc_vaddr); o += b;
  o += " elf="; o += String((const char *)s.app_elf_sha256).substring(0, 16);
  o += "\nbacktrace:";
  for (uint32_t i = 0; i < s.exc_bt_info.depth && i < 16; i++) { snprintf(b, sizeof(b), " 0x%08x", (unsigned)s.exc_bt_info.bt[i]); o += b; }
  if (s.exc_bt_info.corrupted) o += " (unvollständig)";
#else   // RISC-V (z. B. ESP32-C3): kein Backtrace im Gerät, nur Register
  snprintf(b, sizeof(b), " pc=0x%08x mcause=0x%x mtval=0x%08x ra=0x%08x", (unsigned)s.exc_pc, (unsigned)s.ex_info.mcause,
           (unsigned)s.ex_info.mtval, (unsigned)s.ex_info.ra); o += b;
  o += " elf="; o += String((const char *)s.app_elf_sha256).substring(0, 16);
#endif
  static char reason[200];
  if (esp_core_dump_get_panic_reason(reason, sizeof(reason)) == ESP_OK) { reason[sizeof(reason) - 1] = 0; o += "\ngrund: "; o += reason; }
  o += "\n";
  server.send(200, "text/plain; charset=utf-8", o);
}

void handleCrashClear() {
  if (!authOk()) return;
  esp_core_dump_image_erase();
  LOG("Absturzbericht gelöscht");
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleUpdateDone() {
  if (!authOk()) return;
  // Ohne Admin-Passwort könnte jeder im WLAN eine fremde Firmware aufspielen.
  if (cfg.adminPass.length() == 0) { server.send(403, "text/plain", "Update gesperrt: zuerst ein Admin-Passwort (min. 6 Zeichen) festlegen"); return; }
  bool ok = Update.isFinished() && !Update.hasError();
  server.send(200, "text/plain", ok ? String("OK – Neustart") : String("Fehler beim Update: ") + Update.errorString());
  delay(500);
  if (ok) ESP.restart();
}

void handleUpdateUpload() {
  if (!hostOk() || server.header("X-AmbiSync") != "1") return;
  if (cfg.adminPass.length() == 0 || !server.authenticate("admin", cfg.adminPass.c_str())) return;
  HTTPUpload &up = server.upload();
  static size_t nextLog = 0;
  if (up.status == UPLOAD_FILE_START) {
    testMode = TEST_OFF;
    if (Update.isRunning()) { Update.abort(); LOG("Firmware-Update: alter, abgebrochener Vorgang verworfen"); }
    LOG("Firmware-Update: Upload beginnt (%s), Speicher frei %u KB", up.filename.c_str(), (unsigned)(ESP.getFreeHeap() / 1024));
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) LOG("Firmware-Update: FEHLER beim Start: %s", Update.errorString());
    nextLog = 256 * 1024;
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (Update.isRunning() && Update.write(up.buf, up.currentSize) != up.currentSize)
      LOG("Firmware-Update: FEHLER beim Schreiben bei %u Bytes: %s", (unsigned)up.totalSize, Update.errorString());
    if (up.totalSize >= nextLog) { LOG("Firmware-Update: %u KB empfangen", (unsigned)(up.totalSize / 1024)); nextLog += 256 * 1024; }
  } else if (up.status == UPLOAD_FILE_END) {
    if (!Update.end(true)) LOG("Firmware-Update: FEHLER am Ende (%u Bytes): %s", (unsigned)up.totalSize, Update.errorString());
    else LOG("Firmware-Update: %u Bytes empfangen, OK", (unsigned)up.totalSize);
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    LOG("Firmware-Update abgebrochen (Verbindung weg) bei %u Bytes", (unsigned)up.totalSize);
    Update.abort();
  }
}

void setupWeb() {
  static const char *hdrs[] = {"X-AmbiSync"};
  server.collectHeaders(hdrs, 1);
  server.on("/", HTTP_GET, []() {
    if (!hostOk()) { server.sendHeader("Location", String("http://") + (apMode ? WiFi.softAPIP() : WiFi.localIP()).toString() + "/", true); server.send(302, "text/plain", ""); return; }
    server.sendHeader("Content-Encoding", "gzip");
    server.sendHeader("Cache-Control", "no-cache");
    server.send_P(200, "text/html; charset=utf-8", (const char *)INDEX_HTML_GZ, INDEX_HTML_GZ_LEN);
  });
  server.on("/api/status", HTTP_GET, []() { if (hostOk()) handleStatus(); else server.send(403, "text/plain", ""); });
  server.on("/api/config", HTTP_GET, handleGetConfig);
  server.on("/api/config", HTTP_POST, handleSetConfig);
  server.on("/api/test", HTTP_POST, handleTest);
  server.on("/api/scan", HTTP_GET, handleScan);
  server.on("/api/log", HTTP_GET, handleLog);
  server.on("/api/crash", HTTP_GET, handleCrash);
  server.on("/api/crash/clear", HTTP_POST, handleCrashClear);
  server.on("/api/leds", HTTP_GET, handleLeds);
  server.on("/api/reboot", HTTP_POST, []() { if (!authOk()) return; server.send(200, "application/json", "{\"ok\":true}"); delay(300); ESP.restart(); });
  server.on("/tv/control", HTTP_GET, handleTvControl);
  server.on("/api/tvpause", HTTP_POST, handleTvPause);
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);
  server.onNotFound([]() {
    if (apMode) {  // Captive Portal: alles auf die Einrichtungsseite umleiten
      server.sendHeader("Location", "http://192.168.4.1/", true);
      server.send(302, "text/plain", "");
    } else server.send(404, "text/plain", "Nicht gefunden");
  });
  server.begin();
}

// ------------------------------------------------------------------ WLAN
static uint32_t apSinceMs = 0;

void startAp() {
  apMode = true;
  apSinceMs = millis();
  // Zuerst im reinen STA-Modus suchen (klappt immer), dann AP + STA starten
  WiFi.mode(WIFI_STA);
  WiFi.disconnect(false);
  delay(100);
  doScan();
  WiFi.mode(WIFI_AP_STA);
  if (cfg.ssid.length()) {
    // WLAN ist eingerichtet, aber (noch) nicht erreichbar, z. B. Router startet nach Stromausfall:
    // Einrichtungs-WLAN öffnen UND weiter das Heim-WLAN versuchen.
    wifiBegin(cfg.ssid.c_str(), cfg.pass.c_str());
    WiFi.setAutoReconnect(true);
  }
  WiFi.softAP(AP_SSID, AP_PASS);
  dns.start(53, "*", WiFi.softAPIP());
  LOG("=== EINRICHTUNGSMODUS ===");
  LOG("1. Mit dem WLAN \"%s\" verbinden (Passwort: %s)", AP_SSID, AP_PASS);
  LOG("2. http://%s öffnen, Heim-WLAN aus der Liste wählen, Passwort eingeben", WiFi.softAPIP().toString().c_str());
  LOG("   oder hier im Monitor:  wifi \"WLAN-Name\" Passwort   (Befehl 'hilfe' zeigt alle Befehle)");
  if (cfg.ssid.length()) LOG("Heim-WLAN \"%s\" ist gespeichert und wird im Hintergrund weiter versucht", cfg.ssid.c_str());
  // erste LED rot = "bitte einrichten". Nicht bei Bluetooth mit gespeichertem WLAN: dann sollen die Farben
  // vom Fernseher per Bluetooth weiterlaufen, auch wenn der Router gerade nicht erreichbar ist.
  if (!(cfg.ble && cfg.ssid.length())) { testMode = TEST_FIRST; testUntilMs = 0; }
  else LOG("Bluetooth ist an: Farben vom Fernseher laufen ohne WLAN weiter");
}

bool tryWifi(const String &ssid, const String &pass) {
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(cfg.hostname.c_str());
  // kein Stromsparen: sonst ruckelt der UDP-Empfang. Mit Bluetooth MUSS es an sein (sonst stürzt der Funk-Treiber ab).
  WiFi.setSleep(cfg.ble && AMBI_BLE ? true : false);
  // alle Kanäle absuchen und den Zugangspunkt mit dem besten Signal nehmen (wichtig bei FritzBox-Mesh
  // und Repeatern: sonst bleibt der ESP32 am ersten gefundenen, oft weit entfernten hängen)
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  WiFi.setTxPower(WIFI_POWER_19_5dBm);   // volle Sendeleistung schon beim Verbinden (Hardware-Maximum)
  wifiBegin(ssid.c_str(), pass.c_str());
  LOG("WLAN: verbinde mit \"%s\" (max. 20 s) ...", ssid.c_str());
  uint32_t t0 = millis();
  int last = -1;
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
    int st = WiFi.status();
    if (st != last) { LOG("WLAN: Status: %s", wlStatusName(st)); last = st; }
    delay(250);
  }
  if (WiFi.status() != WL_CONNECTED) {
    LOG("WLAN: KEINE Verbindung nach 20 s (%s) -> Einrichtungsmodus", wlStatusName(WiFi.status()));
    LOG("      Häufige Ursachen: falsches Passwort, 5-GHz-Netz (ESP32 kann nur 2,4 GHz), Router zu weit weg");
    return false;
  }
  WiFi.setAutoReconnect(true);
  WiFi.setTxPower(WIFI_POWER_19_5dBm);   // nach dem Verbinden noch einmal (manche Treiberstände setzen sie zurück)
  LOG("WLAN: verbunden – IP %s, Signal %d dBm, Kanal %d, Zugangspunkt %s, Sendeleistung %.1f dBm", WiFi.localIP().toString().c_str(), (int)WiFi.RSSI(), (int)WiFi.channel(), WiFi.BSSIDstr().c_str(), (int)WiFi.getTxPower() / 4.0f);
  if (WiFi.RSSI() < -70) LOG("WLAN: Signal schwach. Tipp: ESP32 nicht hinter das Metall des Fernsehers und nicht direkt an den LED-Streifen legen, Antenne (Ende mit der Zickzack-Leiterbahn) frei lassen.");
  LOG("Weboberfläche: http://%s  oder  http://%s.local", WiFi.localIP().toString().c_str(), cfg.hostname.c_str());
  return true;
}

bool connectWifi() {
  String bs = WIFI_SSID_BUILTIN, bp = WIFI_PASS_BUILTIN;
  if (cfg.ssid.length()) {
    if (tryWifi(cfg.ssid, cfg.pass)) return true;
    if (bs.length() == 0 || bs == cfg.ssid) return false;
    WiFi.disconnect(false); delay(200);
  }
  if (bs.length() == 0) { LOG("WLAN: kein Heim-WLAN gespeichert und keins im Code eingebaut"); return false; }
  LOG("WLAN: nutze das im Code eingebaute WLAN \"%s\"", bs.c_str());
  if (cfg.ssid.length() == 0) { cfg.ssid = bs; cfg.pass = bp; }   // damit der Einrichtungsmodus es im Hintergrund weiter versucht
  if (!tryWifi(bs, bp)) return false;
  cfg.ssid = bs; cfg.pass = bp;   // nur im Speicher; über die Webseite gespeichertes WLAN hat Vorrang
  return true;
}

// ------------------------------------------------------------------ Protokoll & Befehle
void onWifiEvent(arduino_event_id_t ev, arduino_event_info_t info) {
  static uint32_t lastDiscLog = 0; static int lastReason = -1;
  switch (ev) {
    case ARDUINO_EVENT_WIFI_STA_CONNECTED: LOG("WLAN: mit dem Router verbunden, warte auf IP-Adresse ..."); break;
    case ARDUINO_EVENT_WIFI_STA_GOT_IP: LOG("WLAN: IP-Adresse %s erhalten", IPAddress(info.got_ip.ip_info.ip.addr).toString().c_str()); break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
      int r = info.wifi_sta_disconnected.reason;
      if (r == lastReason && millis() - lastDiscLog < 3000) break;   // gleiche Meldung nicht fluten
      lastDiscLog = millis(); lastReason = r;
      const char *hint = "";
      if (r == 15 || r == 204 || r == 202 || r == 2) hint = " -> Passwort falsch?";
      else if (r == 201) hint = " -> Netz nicht gefunden (Name falsch oder 5 GHz – ESP32 kann nur 2,4 GHz)";
      else if (r == 34 || r == 200) hint = " -> Router hat nicht geantwortet (Funkstörung/Abstand) – verbinde neu";
      else if (r == 203) hint = " -> Verbindung abgelehnt (Router-Filter?)";
      LOG("WLAN: getrennt, Grund %d (%s)%s", r, WiFi.disconnectReasonName((wifi_err_reason_t)r), hint);
      break;
    }
    case ARDUINO_EVENT_WIFI_STA_LOST_IP: LOG("WLAN: IP-Adresse verloren"); break;
    case ARDUINO_EVENT_WIFI_AP_STACONNECTED: LOG("Einrichtung: ein Gerät hat sich mit \"%s\" verbunden", AP_SSID); break;
    case ARDUINO_EVENT_WIFI_AP_STADISCONNECTED: LOG("Einrichtung: Gerät getrennt"); break;
    default: break;
  }
}

void printStatus() {
  uint32_t now = millis();
  if (cfg.ble)
    LOG("BLUETOOTH | %s | Fernseher %s | %u Pakete (%u KB), %u Verbindungen | MTU %u%s | Adresse %s",
        bleRunning ? "an" : "FEHLER beim Start", bleConnected ? "VERBUNDEN" : "nicht verbunden",
        (unsigned)bleWrites, (unsigned)(bleBytes / 1024), (unsigned)bleConnects, (unsigned)bleMtu,
        bleMtuNote ? (" (MTU-Anfrage Fehler " + String(bleMtuNote) + ")").c_str() : "", bleMacStr);
  LOG("BLINK | %u Bilder vom TV, Szenenwechsel %u, Ausreißer %u, davon übernommen %u | Sprünge>=8 am Ausgang %u | Leerlauf-Takte %u | Strombegrenzung %u | Quellenwechsel %u, jetzt %s",
      (unsigned)dgFrames, (unsigned)dgCut, (unsigned)dgOut, (unsigned)dgSnap, (unsigned)dgBig, (unsigned)dgIdle, (unsigned)dgLim, (unsigned)dgSrc, (const char *)rtProtocol);
  dgSrc = dgCut = dgOut = dgSnap = dgBig = dgIdle = dgLim = dgFrames = 0;
#if AMBI_BLE
  if (cfg.ble && bleDiscs) LOG("   Bluetooth getrennt: %d mal, zuletzt Grund 0x%X", (int)bleDiscs, (unsigned)bleDiscReason);
  if (cfg.ble && bleRunning && !bleConnected && !NimBLEDevice::getAdvertising()->isAdvertising()) {
    LOG("   Bluetooth: Werbung war aus, starte neu");
    NimBLEDevice::startAdvertising();
  }
#endif
  uint32_t lrt = lastRealtimeMs;
  bool rt = lrt != 0 && (realtimeTimeoutMs == 0 || (int32_t)(now - lrt) < (int32_t)rtAllowMs());
  uint32_t tvMs = tvStatusMs;
  char ledDesc[96];
  if (cfg.stripType == 1)
    snprintf(ledDesc, sizeof(ledDesc), "RGB-Streifen R%d/G%d/B%d%s, Farbe %d,%d,%d", cfg.pinR, cfg.pinG, cfg.pinB, analogOn ? "" : " (FEHLER)",
             analogRgb[0], analogRgb[1], analogRgb[2]);
  else
    snprintf(ledDesc, sizeof(ledDesc), "%d WS2812B an GPIO %d%s", cfg.ledCount, cfg.ledPin, rmtPin >= 0 ? "" : " (FEHLER)");
  LOG("STATUS | WLAN: %s | LEDs: %s, %.0f Bilder/s | Farben: %s | TV: %s | Strom ~%.2f A%s | Speicher %u KB",
      apMode ? "Einrichtungsmodus" : (WiFi.status() == WL_CONNECTED ? (WiFi.localIP().toString() + " " + String(WiFi.RSSI()) + " dBm").c_str() : wlStatusName(WiFi.status())),
      ledDesc, (float)outFps,
      rt ? (String(rtProtocol) + " " + String((float)rtFps, 1) + "/s von " + IPAddress(rtSourceIp).toString()).c_str() : "keine",
      tvMs ? ((int32_t)(now - tvMs) < 6000 ? ("verbunden (" + IPAddress(tvIpNum).toString() + ")").c_str() : ("still seit " + String((now - tvMs) / 1000) + " s").c_str()) : "noch nie gemeldet",
      estCurrent / 1000.0f, limiting ? " (begrenzt)" : "", (unsigned)(ESP.getFreeHeap() / 1024));
}

void printHelp() {
  outRaw("");
  outRaw("------------------------------ AmbiSync Befehle ------------------------------");
  outRaw("  hilfe                       diese Übersicht");
  outRaw("  status                      Statuszeile sofort ausgeben");
  outRaw("  scan                        WLAN-Netze suchen und auflisten");
  outRaw("  wifi \"Name\" Passwort        Heim-WLAN setzen und neu starten (Anführungszeichen bei Leerzeichen)");
  outRaw("  admin Passwort              Admin-Passwort der Weboberfläche setzen (min. 6 Zeichen)");
  outRaw("  leds Anzahl                 Anzahl LEDs (1-300)");
  outRaw("  pin GPIO                    Daten-Pin der LEDs (WS2812B)");
  outRaw("  typ rgb | typ ws2812        normaler RGB-Streifen (R,G,B,+) oder WS2812B");
  outRaw("  rgbpins R G B [W]           Pins für den RGB-Streifen, z. B. rgbpins 25 26 27 (W optional, z. B. 33)");
  outRaw("  farbe rot|gruen|blau|weiss  Streifen 10 s in einer Farbe (Kabel prüfen)");
  outRaw("  test kanten|weiss|regenbogen|erste|aus|ende");
  outRaw("  neustart                    ESP32 neu starten");
  outRaw("  werkreset                   ALLE Einstellungen löschen (WLAN, Passwort, LEDs)");
  outRaw("------------------------------------------------------------------------------");
  outRaw("");
}

// zerlegt  wifi "Mein WLAN" geheim123   bzw.  wifi MeinWLAN geheim123
static bool parseTwo(const String &rest, String &a, String &b) {
  String r = rest; r.trim();
  if (r.startsWith("\"")) {
    int q = r.indexOf('"', 1); if (q < 0) return false;
    a = r.substring(1, q); b = r.substring(q + 1); b.trim();
  } else {
    int sp = r.indexOf(' ');
    if (sp < 0) { a = r; b = ""; } else { a = r.substring(0, sp); b = r.substring(sp + 1); b.trim(); }
  }
  return a.length() > 0;
}

void handleSerial() {
  static String line;
  while (true) {
    int ci = Serial.available() ? Serial.read() : -1;
#ifdef AMB_USB_MIRROR
    if (ci < 0 && usbLog.available()) ci = usbLog.read();
#endif
    if (ci < 0) break;
    char c = (char)ci;
    if (c == '\r') continue;
    if (c != '\n') { if (line.length() < 200) line += c; continue; }
    String cmd = line; line = ""; cmd.trim();
    if (cmd.length() == 0) continue;
    int sp = cmd.indexOf(' ');
    String w = (sp < 0 ? cmd : cmd.substring(0, sp)); w.toLowerCase();
    String rest = sp < 0 ? "" : cmd.substring(sp + 1);
    LOG("> %s", w == "wifi" || w == "admin" ? (w + " ...").c_str() : cmd.c_str());   // Passwörter nicht wiederholen
    if (w == "hilfe" || w == "help" || w == "?") printHelp();
    else if (w == "status") { printStatus(); logTvDetails(true); }
    else if (w == "scan") doScan();
    else if (w == "wifi") {
      String ssid, pass;
      if (!parseTwo(rest, ssid, pass)) { LOG("Bitte so:  wifi \"WLAN-Name\" Passwort"); continue; }
      cfg.ssid = ssid; cfg.pass = pass; saveSettings();
      LOG("WLAN \"%s\" gespeichert (Passwort %d Zeichen) – Neustart ...", ssid.c_str(), pass.length());
      if (cfg.adminPass.length() == 0) LOG("Hinweis: noch kein Admin-Passwort – mit 'admin <passwort>' setzen");
      delay(300); ESP.restart();
    }
    else if (w == "admin") {
      rest.trim();
      if (rest.length() < 6) { LOG("Passwort zu kurz (min. 6 Zeichen)"); continue; }
      cfg.adminPass = rest; saveSettings(); LOG("Admin-Passwort gesetzt (Benutzer: admin)");
    }
    else if (w == "leds") { int n = rest.toInt(); if (n < 1 || n > MAX_LEDS) LOG("1 bis %d", MAX_LEDS); else { cfg.ledCount = n; saveSettings(); ledReinit = true; LOG("LED-Anzahl: %d", n); } }
    else if (w == "typ" || w == "type") {
      rest.trim(); rest.toLowerCase();
      if (rest == "rgb") { cfg.stripType = 1; saveSettings(); ledReinit = true; LOG("Streifen-Typ: normaler RGB-Streifen (R, G, B, +)"); }
      else if (rest == "ws2812" || rest == "ws2812b") { cfg.stripType = 0; saveSettings(); ledReinit = true; LOG("Streifen-Typ: WS2812B"); }
      else LOG("Bitte so:  typ rgb   oder   typ ws2812");
    }
    else if (w == "rgbpins") {
      int r = -1, g = -1, b = -1, wp = -1;
      sscanf(rest.c_str(), "%d %d %d %d", &r, &g, &b, &wp);
      if (!pinSafe(r) || !pinSafe(g) || !pinSafe(b) || r == g || r == b || g == b ||
          (wp >= 0 && (!pinSafe(wp) || wp == r || wp == g || wp == b))) LOG("Bitte so:  rgbpins 25 26 27   oder mit Weiß:  rgbpins 25 26 27 33");
      else {
        cfg.pinR = r; cfg.pinG = g; cfg.pinB = b; cfg.pinW = wp; saveSettings(); ledReinit = true;
        LOG("RGB-Pins: Rot %d, Grün %d, Blau %d%s", r, g, b, wp >= 0 ? (", Weiß " + String(wp)).c_str() : "");
      }
    }
    else if (w == "farbe") {   // Kabel prüfen: farbe rot|gruen|blau|weiss|aus
      rest.trim(); rest.toLowerCase();
      int t = rest == "rot" ? 0 : rest == "gruen" || rest == "grün" ? 1 : rest == "blau" ? 2 : rest == "weiss" || rest == "weiß" ? 3 : 4;
      testMode = TEST_NONE;
      uint8_t c3[3] = {0, 0, 0};
      if (t < 3) c3[t] = 255; else if (t == 3) c3[0] = c3[1] = c3[2] = 255;
      portENTER_CRITICAL(&frameMux);
      for (int i = 0; i < MAX_LEDS; i++) memcpy(&target[i * 3], c3, 3);
      portEXIT_CRITICAL(&frameMux);
      lastRealtimeMs = millis(); realtimeTimeoutMs = 10000; rtProtocol = "Test";
      LOG("Farbe %s für 10 s", rest.c_str());
    }
    else if (w == "pin") { int p = rest.toInt(); if (!pinSafe(p)) LOG("GPIO %d ist nicht erlaubt (Flash/PSRAM/USB)", p); else { cfg.ledPin = p; saveSettings(); ledReinit = true; LOG("LED-Pin: GPIO %d", p); } }
    else if (w == "test") {
      rest.trim(); rest.toLowerCase();
      int t = rest == "kanten" ? TEST_EDGES : rest == "weiss" ? TEST_WHITE : rest == "regenbogen" ? TEST_RAINBOW :
              rest == "erste" ? TEST_FIRST : rest == "aus" ? TEST_OFF : TEST_NONE;
      testMode = t; testUntilMs = t == TEST_NONE ? 0 : millis() + 60000;
      LOG("Test: %s", t == TEST_NONE ? "beendet" : rest.c_str());
    }
    else if (w == "neustart" || w == "reboot") { LOG("Neustart ..."); delay(200); ESP.restart(); }
    else if (w == "werkreset") {
      prefs.begin("ambisync", false); prefs.clear(); prefs.end();
      LOG("Alle Einstellungen gelöscht – Neustart in den Einrichtungsmodus ..."); delay(300); ESP.restart();
    }
    else LOG("Unbekannter Befehl – 'hilfe' zeigt alle Befehle");
  }
}

// einfacher Leser für das kleine Statuspaket des Fernsehers (nur Text/Zahl zu einem Schlüssel)
static String jget(const char *js, const char *key, const char *from) {
  const char *p = from ? from : js;
  String k = String("\"") + key + "\":";
  p = strstr(p, k.c_str());
  if (!p) return "";
  p += k.length();
  String o;
  if (*p == '"') { p++; while (*p && *p != '"') { if (*p == '\\' && p[1]) p++; o += *p++; if (o.length() > 100) break; } }
  else { while (*p && *p != ',' && *p != '}') o += *p++; }
  return o;
}

void logTvDetails(bool force) {
  static char js[1401];
  static String lastKey;
  static uint32_t lastMs = 0;
  if (tvStatusMs == 0) return;
  portENTER_CRITICAL(&tvMux);
  memcpy(js, tvStatusBuf, sizeof(js));
  portEXIT_CRITICAL(&tvMux);
  js[sizeof(js) - 1] = 0;
  const char *ui = strstr(js, "\"ui\":{");
  String power = jget(js, "power", nullptr), backend = jget(js, "backend", nullptr), st = jget(js, "status", nullptr);
  String uRun = ui ? jget(js, "running", ui) : "", uErr = ui ? jget(js, "err", ui) : "", uMode = ui ? jget(js, "mode", ui) : "";
  String key = power + "|" + backend + "|" + st + "|" + uRun + "|" + uErr + "|" + uMode;
  if (!force && key == lastKey && millis() - lastMs < 30000) return;
  lastKey = key; lastMs = millis();
  LOG("Fernseher-App %s: Strom=%s | Bildquelle=%s | %s Bilder/s, %s Bilder gesamt | gesendet %s, Fehler %s",
      jget(js, "ver", nullptr).c_str(), power.c_str(), backend.length() ? backend.c_str() : "-", jget(js, "fps", nullptr).c_str(),
      jget(js, "frames", nullptr).c_str(), jget(js, "sendOk", nullptr).c_str(), jget(js, "sendFail", nullptr).c_str());
  if (st.length()) LOG("   Meldung der App: %s", st.c_str());
  if (backend.startsWith("ppi")) {
    const char *pp = strstr(js, "\"ppi\":{");
    if (pp) LOG("   Ersatz-Bildquelle: %s Messpunkte, %s Slots, Wartezeit %s ms, ein Umlauf %s ms",
                jget(js, "pz", pp).c_str(), jget(js, "slots", pp).c_str(), jget(js, "settle", pp).c_str(), jget(js, "ringMs", pp).c_str());
  }
  String bt = jget(js, "bt", nullptr);
  if (bt.length()) {
    bool le = bt.indexOf("le=1") >= 0, gc = bt.indexOf("gattc=1") >= 0;
    LOG("   Bluetooth am Fernseher: %s -> %s", bt.c_str(),
        le && gc ? "Bluetooth LE für Apps vorhanden (Verbindung TV->ESP32 per Bluetooth wäre möglich)"
                 : "kein Bluetooth LE für Apps (Verbindung per Bluetooth geht auf diesem Fernseher nicht)");
  }
  if (st.indexOf("rc=-2") >= 0)
    LOG("   >>> Bildaufnahme im Fernseher hängt (rc=-2). Lösung: Fernseher 60 s vom Strom trennen (Stecker ziehen) oder Power-Taste der Fernbedienung 5 s halten. Die App danach nicht antippen. Vor App-Updates in der Weboberfläche \"Update vorbereiten\" drücken.");
  else if (st.indexOf("rc=-4") >= 0)
    LOG("   >>> Geschützter Inhalt (DRM, z. B. Netflix): Die App nutzt dann die gröbere Samsung-Farbmessung.");
  if (ui) LOG("   Menü-Erkennung: Modus %s, läuft %s, Transparenz %s, %s Aufnahmen (%sx%s), Fehler %s, Menü-Anteil %s%s%s",
              uMode.c_str(), uRun == "true" ? "ja" : "nein", jget(js, "alphaSeen", ui) == "true" ? "erkannt" : "nein",
              jget(js, "frames", ui).c_str(), jget(js, "w", ui).c_str(), jget(js, "h", ui).c_str(), jget(js, "fails", ui).c_str(),
              jget(js, "coverage", ui).c_str(), uErr.length() ? " | " : "", uErr.c_str());
}

// Ereignisse aus den UDP-Empfängern (laufen in anderen Tasks) hier sauber ins Protokoll schreiben
void logEvents() {
  static bool rtWas = false; static uint32_t srcWas = 0, rejWas = 0, discWas = 0;
  static int tvWas = 0;   // 0 nie, 1 verbunden, 2 still
  static uint32_t lastRej = 0;
  uint32_t now = millis(), lrt = lastRealtimeMs;
  bool rt = lrt != 0 && (realtimeTimeoutMs == 0 || (int32_t)(now - lrt) < (int32_t)rtAllowMs());
  if (rt && (!rtWas || rtSourceIp != srcWas)) LOG("Farben: Empfang gestartet – %s von %s", (const char *)rtProtocol, IPAddress(rtSourceIp).toString().c_str());
  if (!rt && rtWas) LOG("Farben: Empfang beendet (Zeitüberschreitung) -> %s", cfg.idleMode ? "Leerlauf-Farbe" : "LEDs aus");
  rtWas = rt; srcWas = rtSourceIp;
  uint32_t tvMs = tvStatusMs;
  int tv = tvMs == 0 ? 0 : ((int32_t)(now - tvMs) < 6000 ? 1 : 2);
  if (tv == 1 && tvWas != 1) { LOG("Fernseher: AmbiSync-App meldet sich von %s", IPAddress(tvIpNum).toString().c_str()); logTvDetails(true); }
  else if (tv == 1) logTvDetails(false);
  if (tv == 2 && tvWas == 1) LOG("Fernseher: keine Meldung mehr seit 6 s (TV aus/Standby oder App beendet)");
  tvWas = tv;
  uint32_t d = discCount;
  if (d != discWas) { LOG("Fernseher: Suche nach dem ESP32 von %s – beantwortet (%d LEDs)", IPAddress((uint32_t)discIp).toString().c_str(), cfg.ledCount); discWas = d; }
  uint32_t rj = rtRejected;
  if (rj != rejWas && now - lastRej > 10000) { LOG("Farben: %u Pakete von fremden IPs abgelehnt (Filter: %s)", (unsigned)(rj - rejWas), cfg.allowIp.c_str()); rejWas = rj; lastRej = now; }
}

// ------------------------------------------------------------------ Start
void setup() {
  logInit();                  // vor dem ersten LOG()
  Serial.begin(115200);
#ifdef AMB_USB_MIRROR
  usbLog.setTxTimeoutMs(0);   // nicht blockieren, wenn kein PC angeschlossen ist
  usbLog.begin();
#endif
  delay(1500);                // Zeit, damit der serielle Monitor nach dem Neustart wieder verbunden ist
  outRaw("");
  outRaw("==============================================================");
  outRaw("  AmbiSync " FW_VERSION " – Ambilight-Empfänger für den Fernseher");
  outRaw("  Befehle: 'hilfe' eingeben (Monitor auf 115200 Baud, Zeilenende: Neue Zeile)");
  outRaw("==============================================================");
  LOG("Chip: %s Rev %d, %d Kerne, %u MHz, Flash %u MB, PSRAM %s, MAC %s", ESP.getChipModel(), ESP.getChipRevision(),
      ESP.getChipCores(), (unsigned)ESP.getCpuFreqMHz(), (unsigned)(ESP.getFlashChipSize() / 1048576), psramFound() ? "ja" : "nein",
      WiFi.macAddress().c_str());
  static const char *RR[] = {"unbekannt", "Einschalten", "extern", "Software-Neustart", "Absturz", "Watchdog (Interrupt)",
                             "Watchdog (Task)", "Watchdog", "Tiefschlaf", "Spannungseinbruch (Netzteil zu schwach?)", "SDIO"};
  int rr = (int)esp_reset_reason();
  LOG("==== Neustart – Start-Grund: %s (Abstürze hintereinander: %u) ====", rr >= 0 && rr <= 10 ? RR[rr] : "?", (unsigned)crashCount);
  if (esp_core_dump_image_check() == ESP_OK) LOG("Absturzbericht im Flash vorhanden: /api/crash");
  loadSettings();
  if (crashCount >= 2) {
    safeMode = true;
    LOG("ABGESICHERTER MODUS: %u Abstürze hintereinander – Bluetooth und LED-Ausgabe bleiben diesmal aus, WLAN/Web/Update laufen (Einstellungen unverändert)", (unsigned)crashCount);
  }
  LOG("Einstellungen: WLAN \"%s\", Name %s.local, Admin-Passwort %s, Streifen %s, Filter-IP %s",
      cfg.ssid.length() ? cfg.ssid.c_str() : "(keins)", cfg.hostname.c_str(), cfg.adminPass.length() ? "gesetzt" : "NICHT gesetzt",
      cfg.stripType == 1 ? (String("RGB R") + cfg.pinR + "/G" + cfg.pinG + "/B" + cfg.pinB).c_str() : (String(cfg.ledCount) + " WS2812B an GPIO " + cfg.ledPin).c_str(), cfg.allowIp.length() ? cfg.allowIp.c_str() : "(alle)");
  // Bluetooth-Speicher: ohne Bluetooth-Test nur den Controller-Speicher freigeben - genau das, was der
  // Arduino-Core selbst tut, wenn Bluetooth nicht gebraucht wird. NICHT btMemRelease(): das gibt auch den
  // Host-Speicher frei, und mit Bluetooth (Controller läuft im BTDM-Modus) den Classic-Teil, den der
  // Controller trotzdem benutzt. Beides hat in 1.5.3 den Heap zerstört (Absturz in wifi_init -> tlsf_malloc).
#if AMBI_BLE
  if (!cfg.ble) esp_bt_controller_mem_release(ESP_BT_MODE_BTDM);
#endif
  LOG("Arbeitsspeicher frei: %u KB", (unsigned)(ESP.getFreeHeap() / 1024));
  WiFi.onEvent(onWifiEvent);
  memset(target, 0, sizeof(target));

  springPos = (float *)calloc(MAX_LEDS * 3, sizeof(float));
  springVel = (float *)calloc(MAX_LEDS * 3, sizeof(float));
  lastOutF = (float *)calloc(MAX_LEDS * 3, sizeof(float));
  ditherAcc = (float *)calloc(MAX_LEDS * 3, sizeof(float));
  if (!springPos || !springVel || !lastOutF || !ditherAcc) { LOG("FEHLER: zu wenig Speicher"); delay(2000); ESP.restart(); }
  xTaskCreatePinnedToCore(renderTask, "render", 8192, nullptr, 3, nullptr, 1);

  if (!connectWifi()) startAp();
  else {
    if (MDNS.begin(cfg.hostname.c_str())) LOG("mDNS: %s.local aktiv", cfg.hostname.c_str());
    else LOG("mDNS: konnte %s.local nicht starten – IP-Adresse benutzen", cfg.hostname.c_str());
    MDNS.addService("http", "tcp", 80);
    MDNS.addService("wled", "tcp", 80);   // damit Tools wie HyperHDR ihn finden
  }

  udpRt.listen(PORT_REALTIME);
  udpRt.onPacket(onRealtime);
  udpDdp.listen(PORT_DDP);
  udpDdp.onPacket(onDdp);
  udpTv.listen(PORT_TVSTATUS);
  udpTv.onPacket(onTvStatus);
  if (!apMode) { udpDisc.listen(PORT_DISCOVERY); udpDisc.onPacket(onDiscovery); }
  LOG("UDP: Farben auf Port %d (WLED) und %d (DDP), TV-Status %d, Suche %d%s", PORT_REALTIME, PORT_DDP, PORT_TVSTATUS,
      PORT_DISCOVERY, apMode ? " (aus im Einrichtungsmodus)" : "");

  setupWeb();
  LOG("Web: Server läuft auf Port 80");
  // Bluetooth erst nach dem Webserver: hängt oder stürzt es, bleiben Protokoll und Update per WLAN erreichbar.
  // Zu wenig Speicher: Bluetooth hängt beim Start oder stürzt ab (mit Bluedroid gesehen: assert in hci_hal_env_init).
  if (cfg.ble && !safeMode && ESP.getFreeHeap() < 50000) {
    LOG("Bluetooth NICHT gestartet: nur %u KB frei (mindestens 50 KB nötig). Farben laufen per WLAN.", (unsigned)(ESP.getFreeHeap() / 1024));
  } else if (cfg.ble && !safeMode) {
    LOG("Bluetooth startet: frei %u B, größter Block %u B", (unsigned)ESP.getFreeHeap(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    bleStart();
    LOG("Bluetooth gestartet: frei %u B, größter Block %u B", (unsigned)ESP.getFreeHeap(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  }
  if (!apMode) LOG("Bereit. Warte auf den Fernseher ... (Statuszeile alle 10 s, 'hilfe' für Befehle)");
  if (!apMode && cfg.adminPass.length() == 0) LOG("WARNUNG: kein Admin-Passwort gesetzt – im Monitor: admin <passwort>");
}

// Plug & Play: der ESP32 meldet sich selbst im Netz. Die TV-App muss ihn dann nicht erst suchen und
// findet ihn auch, wenn der Router ihre Such-Broadcasts nicht weiterleitet. Solange kein Fernseher
// verbunden ist alle 2 s, danach nur noch alle 30 s.
void sendBeacon() {
  static uint32_t last = 0;
  if (apMode || WiFi.status() != WL_CONNECTED) return;
  uint32_t now = millis();
  bool tvActive = tvStatusMs && (now - tvStatusMs) < 6000;
  if (now - last < (tvActive ? 30000UL : 2000UL)) return;
  last = now;
  char msg[96];
  int n = snprintf(msg, sizeof(msg), "AMBISYNC 1 leds=%d port=%d fw=%s", cfg.ledCount, PORT_REALTIME, FW_VERSION);
  udpDisc.broadcastTo((uint8_t *)msg, n, PORT_BEACON);
  // zusätzlich an die Broadcast-Adresse des eigenen Netzes (manche Router leiten 255.255.255.255 nicht ins LAN)
  IPAddress ip = WiFi.localIP(), mask = WiFi.subnetMask();
  IPAddress bc((uint32_t)ip | ~(uint32_t)mask);
  udpDisc.writeTo((uint8_t *)msg, n, bc, PORT_BEACON);
}

void loop() {
  if (crashCount && millis() > 60000) crashCount = 0;   // 1 min stabil: Absturzzähler zurücksetzen
  handleSerial();
  logEvents();
  static uint32_t lastStatus = 0, lastApHint = 0;
  if (millis() - lastStatus > 10000) { lastStatus = millis(); printStatus(); }
  if (apMode && millis() - lastApHint > 30000) {
    lastApHint = millis();
    LOG("Einrichtung: WLAN \"%s\" (Passwort %s) -> http://192.168.4.1   oder hier: wifi \"Name\" Passwort", AP_SSID, AP_PASS);
  }
  if (apMode) {
    dns.processNextRequest();
    if (cfg.ssid.length()) {
      if (WiFi.status() == WL_CONNECTED) { LOG("Heim-WLAN wieder da – Neustart in den Normalbetrieb"); delay(200); ESP.restart(); }
      if (millis() - apSinceMs > 10UL * 60 * 1000 && !bleConnected) { LOG("10 min im Einrichtungsmodus – Neustart, Heim-WLAN neu versuchen"); delay(200); ESP.restart(); }
    }
  }
#if AMBI_BLE
  // 1.6.16: halb offene Verbindung erkennen. Bricht der Fernseher seine Seite ab, ohne sauber zu trennen, hält
  // sich der ESP32 weiter für verbunden, wirbt nicht und der Fernseher findet ihn nie wieder (gemessen: 250 s
  // "verbunden" ohne ein Paket, LEDs in Leerlauf-Farbe). 4 s ohne Daten -> selbst trennen, Werbung startet neu.
  {
    static uint32_t lastW = 0, lastWAt = 0, lastConns = 0;
    uint32_t now = millis();
    if (bleWrites != lastW) bleLastDataAt = now;
    if (!bleConnected || bleWrites != lastW || bleConnects != lastConns || tvPaused()) { lastW = bleWrites; lastConns = bleConnects; lastWAt = now; }
    else if (now - lastWAt > 4000) {
      LOG("Bluetooth: verbunden, aber seit 4 s keine Daten - trenne, damit sich der Fernseher neu verbinden kann");
      NimBLEServer *srv = NimBLEDevice::getServer();
      if (srv && bleConnHandle != 0xFFFF) srv->disconnect(bleConnHandle);
      lastWAt = now;
    }
  }
#endif
  server.handleClient();
  sendBeacon();
  // WLAN weg? Nach 60 s ohne Verbindung neu starten (Einstellungen bleiben erhalten).
  // Zusätzlich selbst neu verbinden: Der Core verbindet nach manchen Fehlern (z. B. Grund 34) nicht zuverlässig neu.
  // 1.6.18: Solange der Fernseher per Bluetooth Farben liefert, nicht dauernd neu ins WLAN: jeder Versuch (bei
  // schwachem Signal alle paar Sekunden, mit Suche über alle Kanäle) belegt die gemeinsame Antenne und lässt die
  // Bluetooth-Pakete stoßweise ankommen (gemessen: bis 0,65 s alte Bilder). Dann nur alle 30 s, abwechselnd
  // direkt am zuletzt benutzten Zugangspunkt und mit Suche. Ohne Bluetooth-Daten wie bisher alle 10 s.
  static uint32_t lostSince = 0, lastKick = 0;
  static uint8_t apBssid[6]; static int apChan = 0;
  bool bleFeeding = bleConnected && millis() - bleLastDataAt < 3000;
  static bool autoRc = true;
  if (autoRc == bleFeeding) {
    autoRc = !bleFeeding; WiFi.setAutoReconnect(autoRc);
    // 1.6.24: MAX_MODEM beim Abspielen zurueckgenommen. Es gab Bluetooth minimal mehr Durchsatz, bremste
    // aber die WLAN-Steuerabfrage der TV-App (alle 250 ms) und Status/OTA aus (bei -75 dBm kaum erreichbar).
    // Gemessene End-zu-End-Verzoegerung war ~0 ms, der Durchsatz also nicht das Problem. Immer MIN_MODEM.
    if (cfg.ble && AMBI_BLE) WiFi.setSleep(WIFI_PS_MIN_MODEM);
    // 1.6.25: Koexistenz-Vorrang. Bei schwachem WLAN (-76 dBm) stiehlt das WLAN-Wiederholen dem Bluetooth
    // Antennenzeit -> Farben ruckeln (rtfps 5-27). PREFER_BT gibt Bluetooth beim Abspielen RF-Vorrang; WLAN
    // (nur Status/Steuerung/OTA) tritt zurueck. Ohne Bluetooth-Daten wieder BALANCE, damit WLAN reaktiv ist.
    if (cfg.ble && AMBI_BLE) esp_coex_preference_set(bleFeeding ? ESP_COEX_PREFER_BT : ESP_COEX_PREFER_BALANCE);
  }
  if (WiFi.status() == WL_CONNECTED) wifiFailBegins = 0;   // 1.6.27: Anmeldung klappt -> wieder WPA2 zuerst
  if (!apMode && WiFi.status() != WL_CONNECTED) {
    uint32_t now = millis();
    if (!lostSince) { lostSince = now; lastKick = now; LOG("WLAN: Verbindung weg (%s)%s", wlStatusName(WiFi.status()), bleFeeding ? " – Bluetooth läuft, neuer Versuch erst in 30 s" : ""); }
    if (now - lastKick > (bleFeeding ? 30000u : 10000u)) {
      lastKick = now;
      LOG("WLAN: seit %u s weg – verbinde selbst neu mit \"%s\" ...", (unsigned)((now - lostSince) / 1000), cfg.ssid.c_str());
      WiFi.disconnect(false);
      delay(50);
      WiFi.setTxPower(WIFI_POWER_19_5dBm);
      // 1.6.20: jedes 2. Mal ohne festen Zugangspunkt (mit Suche): nur am gemerkten Zugangspunkt blieb der ESP32
      // über 8 min aus dem WLAN, wenn der Router dort ablehnte (NOT_AUTHED / AUTH_EXPIRE)
      static uint8_t kicks = 0;
      if (bleFeeding && apChan && (++kicks & 1)) wifiBegin(cfg.ssid.c_str(), cfg.pass.c_str(), apChan, apBssid);
      else wifiBegin(cfg.ssid.c_str(), cfg.pass.c_str());
    }
    // nicht neu starten, solange der Fernseher per Bluetooth verbunden ist (das würde die Farben unterbrechen)
    if (now - lostSince > 120000 && !bleConnected) { LOG("WLAN seit 2 min weg – Neustart"); delay(200); ESP.restart(); }
  } else if (WiFi.status() == WL_CONNECTED && (lostSince || !apChan)) {
    // 1.6.29: BSSID() ist kurz nach dem Verbinden manchmal NULL -> memcpy(NULL) stuerzte ab (loopTask, vaddr 0x0)
    const uint8_t *bs = WiFi.BSSID();
    if (bs) { memcpy(apBssid, bs, 6); apChan = WiFi.channel(); }   // Zugangspunkt für schnelles Neuverbinden merken
  }
  if (lostSince && WiFi.status() == WL_CONNECTED) {
    WiFi.setTxPower(WIFI_POWER_19_5dBm);
    LOG("WLAN: wieder da nach %u s – IP %s, Signal %d dBm", (unsigned)((millis() - lostSince) / 1000), WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
    if (cfg.ble && AMBI_BLE && bleFeeding) esp_coex_preference_set(ESP_COEX_PREFER_BT);   // Reconnect setzt die Koexistenz zurueck
    lostSince = 0;
  }
  delay(2);
}
