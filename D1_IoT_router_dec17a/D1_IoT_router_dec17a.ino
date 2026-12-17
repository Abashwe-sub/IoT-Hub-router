// Wemos D1 / D1 mini (ESP8266) IoT router + dashboard
// Needs: ESP8266 board package 3.1.x
// Tools > lwIP Variant > "v2 Higher Bandwidth"

#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <lwip/napt.h>
extern "C" {
#include <user_interface.h>
}

// ---- EDIT THESE ----
const char* PHONE_SSID = "Bluetooth";
const char* PHONE_PASS = "Alex1234";
const char* HUB_SSID   = "IoT-Hub";
const char* HUB_PASS   = "Ama-Design.102";   // at least 8 characters
// --------------------

IPAddress hubIP(192, 168, 50, 1);
IPAddress mask(255, 255, 255, 0);
ESP8266WebServer web(80);

struct Reading { String name, value, ip; unsigned long seen; };
const int MAX_READINGS = 16;
Reading readings[MAX_READINGS];

unsigned long lastTry = 0;
bool trying = false;

String clean(String s) {            // keep project text safe in HTML
  s = s.substring(0, 32);
  s.replace("&", "&amp;");
  s.replace("<", "&lt;");
  s.replace(">", "&gt;");
  return s;
}

// Projects call: http://192.168.50.1/report?name=garden&value=23.4
void handleReport() {
  String name = clean(web.arg("name"));
  if (name.isEmpty()) { web.send(400, "text/plain", "missing name"); return; }

  int slot = -1, oldest = 0;
  for (int i = 0; i < MAX_READINGS; i++) {
    if (readings[i].name == name) { slot = i; break; }
    if (slot < 0 && readings[i].name.isEmpty()) slot = i;
    if (readings[i].seen < readings[oldest].seen) oldest = i;
  }
  if (slot < 0) slot = oldest;

  readings[slot] = { name, clean(web.arg("value")),
                     web.client().remoteIP().toString(), millis() };
  web.send(200, "text/plain", "ok");
}

void handleRoot() {
  String p = F("<!doctype html><meta name=viewport content='width=device-width'>"
    "<meta http-equiv=refresh content=5><title>IoT Hub</title>"
    "<style>:root{color-scheme:light dark}body{font-family:system-ui;margin:16px}"
    "table{width:100%;border-collapse:collapse;margin-bottom:24px}"
    "td,th{text-align:left;padding:6px 4px;border-bottom:1px solid #8886}</style>"
    "<h2>IoT Hub</h2><p>Internet link: ");

  if (WiFi.status() == WL_CONNECTED)
    p += "connected to phone (" + String(WiFi.RSSI()) + " dBm)";
  else
    p += F("offline. Turn on your phone hotspot.");

  p += F("</p><h3>Projects</h3><table><tr><th>Name<th>Value<th>IP<th>Last seen");
  for (int i = 0; i < MAX_READINGS; i++) {
    Reading& r = readings[i];
    if (r.name.isEmpty()) continue;
    p += "<tr><td>" + r.name + "<td>" + r.value + "<td>" + r.ip +
         "<td>" + String((millis() - r.seen) / 1000) + " s ago";
  }

  p += F("</table><h3>Connected devices</h3><table><tr><th>IP<th>MAC");
  struct station_info* s = wifi_softap_get_station_info();
  while (s) {
    char mac[18];
    snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
             s->bssid[0], s->bssid[1], s->bssid[2],
             s->bssid[3], s->bssid[4], s->bssid[5]);
    p += "<tr><td>" + IPAddress(s->ip.addr).toString() + "<td>" + mac;
    s = STAILQ_NEXT(s, next);
  }
  wifi_softap_free_station_info();
  p += F("</table>");

  web.send(200, "text/html", p);
}

// Retry the phone every 30 s. Constant scanning would disrupt the hub WiFi.
void keepUplink() {
  if (WiFi.status() == WL_CONNECTED) { trying = false; return; }
  unsigned long now = millis();
  if (trying && now - lastTry > 12000) {
    WiFi.disconnect(false);
    trying = false;
  } else if (!trying && now - lastTry > 30000) {
    WiFi.begin(PHONE_SSID, PHONE_PASS);
    trying = true;
    lastTry = now;
  }
}

void setup() {
  Serial.begin(115200);
  WiFi.persistent(false);
  WiFi.mode(WIFI_AP_STA);
  WiFi.setAutoReconnect(false);

  // Hub network for your projects
  WiFi.softAPConfig(hubIP, hubIP, mask);
  WiFi.softAPDhcpServer().setDns(IPAddress(1, 1, 1, 1));
  WiFi.softAP(HUB_SSID, HUB_PASS, 1, false, 8);

  // Share the phone's internet (NAT)
  err_t err = ip_napt_init(512, 16);
  if (err == ERR_OK) err = ip_napt_enable_no(SOFTAP_IF, 1);
  Serial.println(err == ERR_OK ? "\nNAT on" : "\nNAT failed");

  web.on("/", handleRoot);
  web.on("/report", handleReport);
  web.begin();

  WiFi.begin(PHONE_SSID, PHONE_PASS);
  trying = true;
  lastTry = millis();

  Serial.println("Dashboard: http://192.168.50.1");
}

void loop() {
  web.handleClient();
  keepUplink();
}