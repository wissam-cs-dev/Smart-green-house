// SmartHome ESP8266 <-> Firebase bridge  (v2, faster response)
// Talks to the Mega over the serial link (115200 baud) and to Firebase over HTTPS.
//
// Mega -> ESP:  DATA:T=25.4;R=0;L=512;S=300;D=C;RF=C;F=0
//     T  = temperature (C)      R  = rain (1 = raining, 0 = dry)
//     L  = light level          S  = soil moisture
//     D  = door (O = open, C = closed)
//     RF = roof (O = open, C = closed)
//     F  = fan (1 = on, 0 = off)
//     P  = water pump (1 = on, 0 = off)
//
// ESP -> Mega:  CMD:DOOR:OPEN   CMD:DOOR:CLOSE
//               CMD:ROOF:OPEN   CMD:ROOF:CLOSE
//               CMD:FAN:ON      CMD:FAN:OFF
//               CMD:PUMP:ON     CMD:PUMP:OFF
//
// Diagnostic commands from the Mega / Serial Monitor:
//   PING   -> PONG
//   VER?   -> FIREBASE_SKETCH_V2
//   WIFI?  -> WIFI_CONNECTED:<ip>,rssi=<dBm>  or  WIFI_DISCONNECTED:<code>:<name>,reason=<n>
//   SCAN?  -> lists visible 2.4 GHz networks and whether your SSID is among them
//   NET?   -> DNS / TCP test towards Firebase
//
// SPEED TIP: in the Arduino IDE set Tools > CPU Frequency > 160 MHz
// (faster TLS handshakes).
//
// IMPORTANT: the serial port is the link to the Mega. Set DEBUG and
// DEBUG_POLL to 0 once everything works so extra text doesn't confuse the Mega.

#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecure.h>

#define DEBUG       0   // 1 = print UPLOAD/SSL lines, 0 = silent
#define DEBUG_POLL  0   // 1 = print every poll result (noisy, only for troubleshooting)

// ---------- Fill these in ----------
const char* ssid     = "";      // case-sensitive
const char* password = "";

// To connect Firebase: create a project with a Realtime Database, paste its URL
// in DB_URL (no "/" at the end) and, if the rules require sign-in, its database
// secret in DB_SECRET. Never upload your real secret to GitHub.
const char* DB_URL = "";
// Leave empty while the database is in test mode. Later, paste the database secret here.
const char* DB_SECRET = "";
// -----------------------------------

const unsigned long UPLOAD_MS     = 3000;   // sensor upload interval (longer = fewer blocked polls)
const unsigned long POLL_MS       = 300;    // command check interval (keep-alive makes this cheap)
const unsigned long WIFI_RETRY_MS = 20000;  // restart the WiFi connection attempt every 20 s

WiFiClientSecure client;
HTTPClient http;   // one shared object, so the connection can be reused

WiFiEventHandler onDisc;
int lastDiscReason = -1;

String latestData = "";
bool haveData = false;
unsigned long lastUpload = 0;
unsigned long lastPoll = 0;
unsigned long lastWifiAttempt = 0;
int lastHttpCode = 0;

// ---------- WiFi helpers ----------

const char* wifiStatusName(int s) {
  switch (s) {
    case WL_IDLE_STATUS:     return "IDLE";
    case WL_NO_SSID_AVAIL:   return "NO_SSID_AVAIL";
    case WL_SCAN_COMPLETED:  return "SCAN_COMPLETED";
    case WL_CONNECTED:       return "CONNECTED";
    case WL_CONNECT_FAILED:  return "CONNECT_FAILED";
    case WL_CONNECTION_LOST: return "CONNECTION_LOST";
    case WL_WRONG_PASSWORD:  return "WRONG_PASSWORD";
    case WL_DISCONNECTED:    return "DISCONNECTED";
    default:                 return "UNKNOWN";
  }
}

void startWifi() {
  WiFi.disconnect();
  delay(100);
  WiFi.mode(WIFI_STA);
  WiFi.config(IPAddress(172,20,10,10), IPAddress(172,20,10,1),
            IPAddress(255,255,255,240), IPAddress(8,8,8,8));
  WiFi.begin(ssid, password);
  lastWifiAttempt = millis();
}

void maintainWifi() {
  if (WiFi.status() == WL_CONNECTED) {
    lastWifiAttempt = millis();   // after a drop, give auto-reconnect 20 s before restarting
    return;
  }
  if (millis() - lastWifiAttempt >= WIFI_RETRY_MS) {
    startWifi();
  }
}

void printScan() {
  int n = WiFi.scanNetworks();
  Serial.println("SCAN:count=" + String(n));
  bool found = false;
  for (int i = 0; i < n; i++) {
    if (WiFi.SSID(i) == String(ssid)) {
      found = true;
      Serial.println("SCAN_TARGET:FOUND,ch=" + String(WiFi.channel(i)) +
                     ",rssi=" + String(WiFi.RSSI(i)));
    }
    if (i < 10) {
      Serial.println("SCAN_NET:" + WiFi.SSID(i) + ",ch=" + String(WiFi.channel(i)) +
                     ",rssi=" + String(WiFi.RSSI(i)));
    }
  }
  if (!found) Serial.println("SCAN_TARGET:NOT_FOUND");
  WiFi.scanDelete();
  Serial.println("SCAN_DONE");
}

// ---------- Firebase helpers ----------

// silent = true adds print=silent, so Firebase doesn't echo the written data back
// (smaller, faster responses for PATCH requests).
String buildUrl(const String& path, bool silent) {
  String u = String(DB_URL) + path + ".json";
  char sep = '?';
  if (strlen(DB_SECRET) > 0) {
    u += "?auth=";
    u += DB_SECRET;
    sep = '&';
  }
  if (silent) {
    u += sep;
    u += "print=silent";
  }
  return u;
}

int doRequest(const char* method, const String& body) {
  if (strcmp(method, "GET") == 0) return http.GET();
  return http.sendRequest(method, body);
}

// Returns true on HTTP 2xx. If response is not null, it receives the reply body.
bool firebaseRequest(const char* method, const String& path, const String& body, String* response) {
  bool silent = (strcmp(method, "GET") != 0);
  String url = buildUrl(path, silent);

  http.setReuse(true);   // keep the secure connection open between requests
  if (!http.begin(client, url)) return false;
  http.setTimeout(15000);  // first TLS handshake on the ESP8266 can be slow
  http.addHeader("Content-Type", "application/json");

  int code = doRequest(method, body);
  if (code < 0) {   // stale connection: reconnect and try once more
    http.end();
    client.stop();
    if (!http.begin(client, url)) return false;
    http.setTimeout(15000);
    http.addHeader("Content-Type", "application/json");
    code = doRequest(method, body);
  }

  lastHttpCode = code;
  if (response != nullptr && code > 0) {
    *response = http.getString();
  }
  http.end();
  return code >= 200 && code < 300;
}

// ---------- Parsing helpers ----------

// Reads a value from "T=25.4;R=0;..." by key.
String fieldValue(const String& payload, const String& key) {
  String s = ";" + payload + ";";
  String needle = ";" + key + "=";
  int i = s.indexOf(needle);
  if (i < 0) return "";
  i += needle.length();
  int j = s.indexOf(';', i);
  if (j < 0) return "";
  return s.substring(i, j);
}

// Reads a string value from simple JSON like {"door":"open","fan":""}
String jsonString(const String& json, const String& key) {
  String needle = "\"" + key + "\":\"";
  int i = json.indexOf(needle);
  if (i < 0) return "";
  i += needle.length();
  int j = json.indexOf('"', i);
  if (j < 0) return "";
  return json.substring(i, j);
}

// ---------- Upload sensor data ----------

void uploadData() {
  String payload = latestData;

  String t  = String(fieldValue(payload, "T").toFloat(), 1);
  String r  = (fieldValue(payload, "R") == "1") ? "true" : "false";
  String l  = String(fieldValue(payload, "L").toInt());
  String s  = String(fieldValue(payload, "S").toInt());
  String d  = (fieldValue(payload, "D")  == "O") ? "open" : "closed";
  String rf = (fieldValue(payload, "RF") == "O") ? "open" : "closed";
  String f  = (fieldValue(payload, "F")  == "1") ? "on" : "off";

  String p  = (fieldValue(payload, "P")  == "1") ? "on" : "off";

  String body = "{";
  body += "\"sensors/temperature\":" + t + ",";
  body += "\"sensors/rain\":" + r + ",";
  body += "\"sensors/light\":" + l + ",";
  body += "\"sensors/soil\":" + s + ",";
  body += "\"status/door\":\"" + d + "\",";
  body += "\"status/roof\":\"" + rf + "\",";
  body += "\"status/fan\":\"" + f + "\",";
  body += "\"status/pump\":\"" + p + "\",";
  body += "\"status/lastSeen\":{\".sv\":\"timestamp\"}";
  body += "}";

  // PATCH on the root updates all those paths in one request.
  if (firebaseRequest("PATCH", "/", body, nullptr)) {
    haveData = false;
  }
#if DEBUG
  Serial.println("UPLOAD:" + String(lastHttpCode));
  if (lastHttpCode < 0) {
    char err[80];
    int e = client.getLastSSLError(err, sizeof(err));
    Serial.println("SSL:" + String(e) + ":" + String(err));
  }
#endif
}

// ---------- Commands from the website ----------

// Returns true if a valid command was forwarded.
bool forwardCommand(const char* name, const String& value, const char* a, const char* b) {
  // value must be one of two allowed words (e.g. "open"/"close"); anything else is ignored.
  if (value == a || value == b) {
    String v = value;
    v.toUpperCase();
    String n = name;
    n.toUpperCase();
    Serial.println("CMD:" + n + ":" + v);   // tell the Mega FIRST, before any slow network call
    lastUpload = 0;                         // upload the Mega's next report straight away

    // Clear the command so it is only executed once.
    String clearBody = String("{\"") + name + "\":\"\"}";
    firebaseRequest("PATCH", "/commands", clearBody, nullptr);
    return true;
  }
  return false;
}

void pollCommands() {
  String json;
  bool ok = firebaseRequest("GET", "/commands", "", &json);
#if DEBUG_POLL
  Serial.println("POLL:" + String(lastHttpCode) + ":" + json);
#endif
  if (!ok) return;
  if (json.length() < 3 || json == "null") return;

  forwardCommand("door", jsonString(json, "door"), "open", "close");
  forwardCommand("roof", jsonString(json, "roof"), "open", "close");
  forwardCommand("fan",  jsonString(json, "fan"),  "on",   "off");
  forwardCommand("pump", jsonString(json, "pump"), "on",   "off");
}

// ---------- Setup / loop ----------

void setup() {
  Serial.begin(115200);
  Serial.setTimeout(50);
  delay(1000);

  WiFi.persistent(false);                // don't wear out flash / reuse stale saved credentials
  WiFi.setSleepMode(WIFI_NONE_SLEEP);    // no WiFi power saving = lower latency
  WiFi.setAutoReconnect(true);

  onDisc = WiFi.onStationModeDisconnected([](const WiFiEventStationModeDisconnected& e) {
    if (e.reason != 8) lastDiscReason = e.reason;   // 8 = our own WiFi.disconnect()
  });

  startWifi();                           // connects in the background; loop() keeps answering the Mega

  client.setInsecure();                  // skips certificate check (fine for a home project)
}

void loop() {
  // 1) Messages from the Mega
  if (Serial.available()) {
    String message = Serial.readStringUntil('\n');
    message.trim();

    if (message == "PING") {
      Serial.println("PONG");
    }
    else if (message == "SCAN?") {
      printScan();
    }
    else if (message == "NET?") {
      IPAddress ipF, ipG;
      Serial.println("NET:ip=" + WiFi.localIP().toString() +
                     ",gw=" + WiFi.gatewayIP().toString() +
                     ",dns=" + WiFi.dnsIP().toString());
      int okF = WiFi.hostByName(String(DB_URL).substring(8).c_str(), ipF);
      Serial.println("DNS_FIREBASE:" + String(okF) + ":" + ipF.toString());
      int okG = WiFi.hostByName("google.com", ipG);
      Serial.println("DNS_GOOGLE:" + String(okG) + ":" + ipG.toString());
      if (okF == 1) {
        WiFiClient plain;
        plain.setTimeout(4000);
        bool tcp = plain.connect(ipF, 443);
        Serial.println("TCP443_FIREBASE:" + String(tcp ? "OK" : "FAIL"));
        plain.stop();
      }
      Serial.println("NET_DONE");
    }
    else if (message == "VER?") {
      Serial.println("FIREBASE_SKETCH_V2");
    }
    else if (message == "WIFI?") {
      int st = WiFi.status();
      if (st == WL_CONNECTED) {
        Serial.println("WIFI_CONNECTED:" + WiFi.localIP().toString() +
                       ",rssi=" + String(WiFi.RSSI()));
      } else {
        Serial.println("WIFI_DISCONNECTED:" + String(st) + ":" + String(wifiStatusName(st)) +
                       ",reason=" + String(lastDiscReason));
      }
    }
    else if (message.startsWith("DATA:")) {
      latestData = message.substring(5);
      haveData = true;
    }
  }

  // Keep trying to (re)connect if we're offline
  maintainWifi();
  if (WiFi.status() != WL_CONNECTED) return;

  unsigned long now = millis();

  // 2) Check for commands first (commands are more time-critical than sensor data)
  if (now - lastPoll >= POLL_MS) {
    lastPoll = now;
    pollCommands();
    now = millis();
  }

  // 3) Upload sensor data
  if (haveData && now - lastUpload >= UPLOAD_MS) {
    lastUpload = now;
    uploadData();
  }
}
