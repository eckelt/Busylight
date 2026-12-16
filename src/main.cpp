// BusyLight: zeigt den MuteDeck-Status (Call, Mikro) über eine LED an.
//
// Konfiguration liegt in LittleFS unter /config.txt (siehe data/config.example.txt).
// Der Mac wird per mDNS über seinen Namen gefunden, nicht über eine feste IP.
//
// RGB-LED (PWM, gemeinsame Kathode):
//   aus    kein Call, oder MuteDeck nicht erreichbar (Grund steht im seriellen Log)
//   rot    Call, Mikro offen
//   blau   Call, Mikro stumm, Kamera an
//   grün   Call, Mikro stumm, Kamera aus

#include <Arduino.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <WiFi.h>

struct Config {
  String ssid;
  String password;
  String host;  // Pflicht, aus config.txt
  uint16_t port = 3491;
  String fallbackIp;
  int pinR = 5, pinG = 4, pinB = 3;     // D3, D2, D1 am XIAO ESP32-C3
  uint8_t red = 150, green = 50, blue = 30;  // Helligkeit 0-255
  bool ledActiveLow = false;
  uint32_t pollMs = 1500;
};

enum class LightState { Unknown, Idle, Live, MutedCam, MutedNoCam };

static Config cfg;
static LightState state = LightState::Unknown;
static IPAddress macIp;
static uint32_t lastPoll = 0;
static uint32_t lastWifiAttempt = 0;
static uint8_t failedPolls = 0;

// ---------- Konfiguration ----------

static bool loadConfig() {
  if (!LittleFS.begin(false)) {
    Serial.println("FEHLER: LittleFS nicht lesbar. Wurde 'pio run -t uploadfs' ausgeführt?");
    return false;
  }
  File f = LittleFS.open("/config.txt", "r");
  if (!f) {
    Serial.println("FEHLER: /config.txt fehlt im Flash.");
    return false;
  }
  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.isEmpty() || line.startsWith("#")) continue;
    int eq = line.indexOf('=');
    if (eq < 0) continue;
    String key = line.substring(0, eq);
    String val = line.substring(eq + 1);
    key.trim();
    val.trim();
    if (key == "ssid") cfg.ssid = val;
    else if (key == "password") cfg.password = val;
    else if (key == "host") cfg.host = val;
    else if (key == "port") cfg.port = val.toInt();
    else if (key == "fallback_ip") cfg.fallbackIp = val;
    else if (key == "pin_red") cfg.pinR = val.toInt();
    else if (key == "pin_green") cfg.pinG = val.toInt();
    else if (key == "pin_blue") cfg.pinB = val.toInt();
    else if (key == "red") cfg.red = val.toInt();
    else if (key == "green") cfg.green = val.toInt();
    else if (key == "blue") cfg.blue = val.toInt();
    else if (key == "led_active_low") cfg.ledActiveLow = val.toInt() != 0;
    else if (key == "poll_ms") cfg.pollMs = val.toInt();
    else Serial.printf("Unbekannter Schlüssel in config.txt: %s\n", key.c_str());
  }
  f.close();
  cfg.host.replace(".local", "");
  if (cfg.host.isEmpty()) Serial.println("FEHLER: 'host' fehlt in config.txt.");
  Serial.printf("Konfiguration: SSID='%s', Passwort %u Zeichen, Host='%s.local:%u', LED R/G/B GPIO%d/%d/%d\n",
                cfg.ssid.c_str(), cfg.password.length(), cfg.host.c_str(), cfg.port, cfg.pinR, cfg.pinG,
                cfg.pinB);
  if (cfg.ssid.isEmpty()) Serial.println("FEHLER: 'ssid' fehlt in config.txt.");
  return !cfg.ssid.isEmpty() && !cfg.host.isEmpty();
}

// ---------- LED ----------

static void setPin(int pin, uint8_t v) { analogWrite(pin, cfg.ledActiveLow ? 255 - v : v); }

static void setColor(uint8_t r, uint8_t g, uint8_t b) {
  setPin(cfg.pinR, r);
  setPin(cfg.pinG, g);
  setPin(cfg.pinB, b);
}

static void showState(LightState s) {
  switch (s) {
    case LightState::Live: setColor(cfg.red, 0, 0); break;
    case LightState::MutedCam: setColor(0, 0, cfg.blue); break;
    case LightState::MutedNoCam: setColor(0, cfg.green, 0); break;
    default: setColor(0, 0, 0); break;
  }
}

static void setState(LightState s) {
  if (s != state) showState(s);
  state = s;
}

// ---------- WLAN ----------

static const char* authName(wifi_auth_mode_t m) {
  switch (m) {
    case WIFI_AUTH_OPEN: return "offen";
    case WIFI_AUTH_WEP: return "WEP";
    case WIFI_AUTH_WPA_PSK: return "WPA";
    case WIFI_AUTH_WPA2_PSK: return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK: return "WPA/WPA2";
    case WIFI_AUTH_WPA3_PSK: return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2/WPA3";
    default: return "anderes";
  }
}

static void scanNetworks() {
  Serial.println("Suche WLANs...");
  int n = WiFi.scanNetworks();
  bool found = false;
  for (int i = 0; i < n; i++) {
    bool match = WiFi.SSID(i) == cfg.ssid;
    found |= match;
    Serial.printf("  %s %-24s %4d dBm  Kanal %2d  %s\n", match ? "->" : "  ", WiFi.SSID(i).c_str(),
                  WiFi.RSSI(i), WiFi.channel(i), authName(WiFi.encryptionType(i)));
  }
  if (!found) Serial.printf("WARNUNG: '%s' nicht gefunden (nur 2,4 GHz sichtbar).\n", cfg.ssid.c_str());
  WiFi.scanDelete();
}

static void onWifiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
  switch (event) {
    case ARDUINO_EVENT_WIFI_STA_CONNECTED: Serial.println("WLAN: mit Access Point verbunden"); break;
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      Serial.printf("WLAN: IP %s, Signal %d dBm\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
      break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      // Gründe: 15 = 4-Way-Handshake-Timeout (meist falsches Passwort), 201 = SSID nicht gefunden,
      // 202 = Authentifizierung fehlgeschlagen, 2/4 = vom Router abgelehnt/abgelaufen.
      Serial.printf("WLAN: getrennt, Grund %u\n", info.wifi_sta_disconnected.reason);
      break;
    default: break;
  }
}

static void connectWifi() {
  Serial.printf("Verbinde mit '%s'...\n", cfg.ssid.c_str());
  WiFi.begin(cfg.ssid.c_str(), cfg.password.c_str());
  lastWifiAttempt = millis();
}

// ---------- MuteDeck ----------

static bool resolveMac() {
  IPAddress ip = MDNS.queryHost(cfg.host.c_str(), 2000);
  if (ip != IPAddress((uint32_t)0)) {
    if (ip != macIp) Serial.printf("mDNS: %s.local = %s\n", cfg.host.c_str(), ip.toString().c_str());
    macIp = ip;
    return true;
  }
  Serial.printf("mDNS: %s.local nicht gefunden\n", cfg.host.c_str());
  if (!cfg.fallbackIp.isEmpty() && macIp.fromString(cfg.fallbackIp)) {
    Serial.printf("Nutze fallback_ip %s\n", cfg.fallbackIp.c_str());
    return true;
  }
  return false;
}

// Liefert den Wert zu "key" aus der flachen MuteDeck-JSON-Antwort, z. B. "active".
static String jsonValue(const String& body, const char* key) {
  String needle = String("\"") + key + "\"";
  int k = body.indexOf(needle);
  if (k < 0) return "";
  int colon = body.indexOf(':', k + needle.length());
  int q1 = body.indexOf('"', colon + 1);
  int q2 = body.indexOf('"', q1 + 1);
  if (colon < 0 || q1 < 0 || q2 < 0) return "";
  return body.substring(q1 + 1, q2);
}

static bool pollMuteDeck() {
  if (cfg.host.isEmpty()) return false;
  if (macIp == IPAddress((uint32_t)0) && !resolveMac()) return false;

  HTTPClient http;
  http.setConnectTimeout(1500);
  http.setTimeout(1500);
  http.begin(macIp.toString(), cfg.port, "/v1/status");
  int code = http.GET();
  if (code != 200) {
    Serial.printf("MuteDeck %s:%u antwortet nicht (HTTP %d)\n", macIp.toString().c_str(), cfg.port, code);
    http.end();
    macIp = IPAddress((uint32_t)0);  // beim nächsten Mal neu per mDNS auflösen
    return false;
  }
  String body = http.getString();
  http.end();

  String call = jsonValue(body, "call");
  String mute = jsonValue(body, "mute");
  String video = jsonValue(body, "video");
  LightState next = LightState::Idle;
  if (call == "active") {
    if (mute != "active") next = LightState::Live;
    else next = (video == "active") ? LightState::MutedCam : LightState::MutedNoCam;
  }

  if (next != state) {
    Serial.printf("Status: call=%s mute=%s video=%s -> %s\n", call.c_str(), mute.c_str(), video.c_str(),
                  next == LightState::Live       ? "rot"
                  : next == LightState::MutedCam ? "blau"
                  : next == LightState::MutedNoCam ? "grün"
                                                   : "aus");
  }
  setState(next);
  return true;
}

// ---------- Arduino ----------

void setup() {
  Serial.begin(115200);
  delay(1500);  // USB-CDC Zeit geben, damit der Start im Monitor sichtbar ist
  Serial.println("\nBusyLight startet");

  if (!loadConfig()) {
    Serial.println("Ohne gültige Konfiguration geht es nicht weiter.");
  }
  // Kurzer Farbtest beim Start: rot, grün, blau
  setColor(cfg.red, 0, 0); delay(300);
  setColor(0, cfg.green, 0); delay(300);
  setColor(0, 0, cfg.blue); delay(300);
  setColor(0, 0, 0);

  WiFi.onEvent(onWifiEvent);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname("busylight");
  scanNetworks();
  if (!cfg.ssid.isEmpty()) connectWifi();
  MDNS.begin("busylight");
}

void loop() {
  uint32_t now = millis();

  if (WiFi.status() != WL_CONNECTED) {
    setState(LightState::Unknown);
    if (!cfg.ssid.isEmpty() && now - lastWifiAttempt > 20000) {
      Serial.printf("WLAN weiterhin nicht verbunden (Status %d), neuer Versuch\n", WiFi.status());
      WiFi.disconnect();
      scanNetworks();
      connectWifi();
    }
    delay(10);
    return;
  }

  if (now - lastPoll >= cfg.pollMs) {
    lastPoll = now;
    if (pollMuteDeck()) {
      failedPolls = 0;
    } else if (++failedPolls >= 3) {
      setState(LightState::Unknown);
    }
  }
  delay(10);
}
