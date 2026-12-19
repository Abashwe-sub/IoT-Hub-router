// Wemos D1 / D1 mini (ESP8266) IoT router + dashboard + settings page
// Needs: ESP8266 board package 3.1.x
// Tools > lwIP Variant > "v2 Higher Bandwidth"

#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <EEPROM.h>
#include <lwip/napt.h>
extern "C" {
#include <user_interface.h>
extern void (*phy_capture)(int netif_idx, const char* data, size_t len, int out, int success);
}

// ---- STARTING VALUES (the settings page can change them later) ----
// Editing any of these and uploading again resets the saved settings.
const char* PHONE_SSID = "Lumia";
const char* PHONE_PASS = "ghost123";
const char* HUB_SSID   = "IoT-Hub";
const char* HUB_PASS   = "Ama-Design.102";      // at least 8 characters
// ----------------------------------------------------------------

// ---------- Data types (kept above all functions) ----------
struct Config {
  uint32_t magic, defHash;
  char staSsid[33], staPass[65];
  char apSsid[33], apPass[65];
  uint8_t apOpen, locked, staEnabled;
  uint8_t apIp[4];
};
struct Reading { String name, value, ip; unsigned long seen; };
struct Device { uint8_t mac[6]; uint32_t sent, got; bool used, announced; char name[24]; };

// ---------- Log (also shown on the settings page) ----------
char logBuf[2048];
size_t logLen = 0;

void logLine(const String& text) {
  char stamp[16];
  snprintf(stamp, sizeof(stamp), "[%lus] ", millis() / 1000);
  String line = String(stamp) + text + "\n";
  Serial.print(line);
  if (line.length() >= sizeof(logBuf)) return;
  while (logLen + line.length() >= sizeof(logBuf)) {     // drop the oldest line
    char* nl = (char*)memchr(logBuf, '\n', logLen);
    size_t cut = nl ? (size_t)(nl - logBuf + 1) : logLen;
    memmove(logBuf, logBuf + cut, logLen - cut);
    logLen -= cut;
  }
  memcpy(logBuf + logLen, line.c_str(), line.length());
  logLen += line.length();
  logBuf[logLen] = 0;
}

// ---------- Saved settings ----------
const uint32_t MAGIC = 0xD1A0B003;
Config cfg;

uint32_t defaultsHash() {
  uint32_t h = 5381;
  const char* parts[] = { PHONE_SSID, PHONE_PASS, HUB_SSID, HUB_PASS };
  for (const char* s : parts)
    for (; *s; s++) h = h * 33 + (uint8_t)*s;
  return h;
}

void saveConfig() {
  EEPROM.put(0, cfg);
  EEPROM.commit();
}

void loadConfig() {
  EEPROM.begin(sizeof(Config));
  EEPROM.get(0, cfg);
  if (cfg.magic != MAGIC || cfg.defHash != defaultsHash()) {
    memset(&cfg, 0, sizeof(cfg));
    cfg.magic = MAGIC;
    cfg.defHash = defaultsHash();
    strlcpy(cfg.staSsid, PHONE_SSID, sizeof(cfg.staSsid));
    strlcpy(cfg.staPass, PHONE_PASS, sizeof(cfg.staPass));
    strlcpy(cfg.apSsid, HUB_SSID, sizeof(cfg.apSsid));
    strlcpy(cfg.apPass, HUB_PASS, sizeof(cfg.apPass));
    cfg.staEnabled = 1;
    cfg.apIp[0] = 192; cfg.apIp[1] = 168; cfg.apIp[2] = 50; cfg.apIp[3] = 1;
    saveConfig();
  }
  cfg.staSsid[32] = cfg.staPass[64] = cfg.apSsid[32] = cfg.apPass[64] = 0;
}

IPAddress hubIP;
IPAddress mask(255, 255, 255, 0);
ESP8266WebServer web(80);
unsigned long restartAt = 0;

// ---------- Projects ----------
const int MAX_READINGS = 16;
Reading readings[MAX_READINGS];

// ---------- Connected devices ----------
const int MAX_DEVICES = 16;
Device devices[MAX_DEVICES];

Device* findDevice(const uint8_t* mac, bool add) {
  for (Device& d : devices)
    if (d.used && memcmp(d.mac, mac, 6) == 0) return &d;
  if (!add) return nullptr;
  for (Device& d : devices)
    if (!d.used) { memcpy(d.mac, mac, 6); d.used = true; return &d; }
  return nullptr;
}

// A device announces its name when it asks for an IP address (DHCP)
bool readHostname(const uint8_t* f, size_t len, Device* d) {
  if (len < 14 + 20 + 8 + 240 || f[12] != 0x08 || f[13] != 0x00 || f[23] != 17) return false;
  size_t udp = 14 + (f[14] & 0x0F) * 4;
  if (udp + 8 + 240 > len || f[udp + 2] != 0 || f[udp + 3] != 67) return false;
  size_t i = udp + 8 + 240;
  while (i + 1 < len && f[i] != 255) {
    if (f[i] == 0) { i++; continue; }
    uint8_t code = f[i], n = f[i + 1];
    if (i + 2 + n > len) return true;
    if (code == 12) {
      size_t m = n < sizeof(d->name) - 1 ? n : sizeof(d->name) - 1;
      for (size_t k = 0; k < m; k++) {
        char c = f[i + 2 + k];
        d->name[k] = (c >= 32 && c < 127) ? c : '?';
      }
      d->name[m] = 0;
      return true;
    }
    i += 2 + n;
  }
  return true;
}

// Sees every frame; counts traffic for devices that are really connected
void countTraffic(int netif_idx, const char* data, size_t len, int out, int success) {
  if (netif_idx != SOFTAP_IF || len < 14) return;
  const uint8_t* mac = (const uint8_t*)data + (out ? 0 : 6);
  if (mac[0] & 1) return;                       // skip broadcast/multicast
  Device* d = findDevice(mac, false);
  if (out) {
    if (d && success) d->got += len;
  } else {
    Device tmp = {};
    if (readHostname((const uint8_t*)data, len, d ? d : &tmp) && !d) {
      d = findDevice(mac, true);                // a genuine DHCP request
      if (d) memcpy(d->name, tmp.name, sizeof(d->name));
    }
    if (d) d->sent += len;
  }
}

String macText(const uint8_t* m);

// Keep the list in step with who is really connected
void syncDevices() {
  bool seen[MAX_DEVICES] = {};
  struct station_info* s = wifi_softap_get_station_info();
  for (; s; s = STAILQ_NEXT(s, next)) {
    Device* d = findDevice(s->bssid, true);
    if (!d) continue;
    seen[d - devices] = true;
    if (!d->announced) {
      d->announced = true;
      logLine("Device joined: " + macText(d->mac) + " " + IPAddress(s->ip.addr).toString());
    }
  }
  wifi_softap_free_station_info();
  for (int i = 0; i < MAX_DEVICES; i++)
    if (devices[i].used && !seen[i]) {
      String who = devices[i].name[0] ? String(devices[i].name) : macText(devices[i].mac);
      logLine("Device left: " + who);
      memset(&devices[i], 0, sizeof(Device));
    }
}

// ---------- Helpers ----------
String macText(const uint8_t* m) {
  char t[18];
  snprintf(t, sizeof(t), "%02X:%02X:%02X:%02X:%02X:%02X",
           m[0], m[1], m[2], m[3], m[4], m[5]);
  return String(t);
}

String esc(String s) {                  // safe to put inside HTML
  s.replace("&", "&amp;");
  s.replace("<", "&lt;");
  s.replace(">", "&gt;");
  s.replace("\"", "&quot;");
  s.replace("'", "&#39;");
  return s;
}

String clean(String s) { return esc(s.substring(0, 32)); }

String pageHead(const char* title, bool refresh, int tab) {
  String p = F("<!doctype html><meta charset=utf-8>"
               "<meta name=viewport content='width=device-width,initial-scale=1'>");
  if (refresh) p += F("<meta http-equiv=refresh content=5>");
  p += "<title>" + String(title) + "</title>";
  p += F("<style>:root{color-scheme:light dark}"
         "body{font-family:system-ui;margin:16px;max-width:640px}"
         "table{width:100%;border-collapse:collapse;margin-bottom:24px}"
         "td,th{text-align:left;padding:6px 4px;border-bottom:1px solid #8886}"
         "label{display:block;margin:10px 0}"
         "input,select{width:100%;padding:8px;box-sizing:border-box;font-size:1em}"
         "button{padding:8px 16px;font-size:1em}"
         "form{margin-bottom:8px}"
         "nav{display:flex;gap:4px;border-bottom:1px solid #8886;margin:-16px -16px 16px;padding:0 16px}"
         "nav a{padding:12px 16px;text-decoration:none;color:inherit}"
         "nav a.on{font-weight:600;border-bottom:3px solid #4a90d9}"
         ".net{display:block;width:100%;text-align:left;margin:4px 0}"
         "</style><nav><a href='/'");
  if (tab == 1) p += F(" class=on");
  p += F(">Home</a><a href='/settings'");
  if (tab == 2) p += F(" class=on");
  p += F(">Settings</a></nav>");
  return p;
}

void message(int code, const String& text) {
  String p = pageHead("IoT Hub", false, 2);
  p += "<p>" + text + "</p><p><a href='/settings'>Back to settings</a></p>";
  web.send(code, "text/html", p);
}

// ---------- Hub (hotspot) and phone link ----------
void startHub() {
  WiFi.enableAP(true);
  WiFi.softAPConfig(hubIP, hubIP, mask);
  WiFi.softAPDhcpServer().setDns(IPAddress(1, 1, 1, 1));
  WiFi.softAP(cfg.apSsid, cfg.apOpen ? nullptr : cfg.apPass, 1, false, 8);
  ip_napt_enable_no(SOFTAP_IF, 1);
}

unsigned long lastTry = 0;
unsigned long scanUntil = 0;     // no connection attempts while scanning
bool trying = false;

// Retry the phone with long waits. Constant scanning would disrupt the hub WiFi.
void keepUplink() {
  static bool wasUp = false;
  bool up = WiFi.status() == WL_CONNECTED;
  if (up != wasUp) {
    wasUp = up;
    logLine(up ? "Phone connected: " + WiFi.localIP().toString()
               : String("Phone link lost"));
  }
  if (!cfg.staEnabled) {                        // switched off from the settings page
    if (up) WiFi.disconnect(false);
    trying = false;
    return;
  }
  if (up) { trying = false; return; }
  if (!cfg.staSsid[0] || millis() < scanUntil) return;

  unsigned long now = millis();
  if (trying && now - lastTry > 40000) {        // joining can take 10-20 s
    logLine("Phone attempt failed, status " + String(WiFi.status()));
    WiFi.disconnect(false);
    trying = false;
    lastTry = now;
  } else if (!trying && now - lastTry > 10000) {
    logLine("Trying phone hotspot...");
    WiFi.begin(cfg.staSsid, cfg.staPass);
    trying = true;
    lastTry = now;
  }
}

// ---------- Dashboard ----------
// Projects call: http://<hub ip>/report?name=garden&value=23.4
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
  String p = pageHead("IoT Hub", true, 1);
  p += F("<h2>IoT Hub</h2><p>");

  if (WiFi.status() == WL_CONNECTED)
    p += F("&#x1F7E2; Online");
  else
    p += F("&#x1F534; Offline");

  p += F("</p><h3>Projects</h3><table><tr><th>Name<th>Value<th>IP<th>Last seen");
  for (int i = 0; i < MAX_READINGS; i++) {
    Reading& r = readings[i];
    if (r.name.isEmpty()) continue;
    p += "<tr><td>" + r.name + "<td>" + r.value + "<td>" + r.ip +
         "<td>" + String((millis() - r.seen) / 1000) + " s ago";
  }

  p += F("</table><h3>Devices</h3><table><tr><th>Device<th>IP<th>Sent<th>Received");
  struct station_info* list = wifi_softap_get_station_info();
  for (Device& d : devices) {
    if (!d.used) continue;
    String ip = "not connected";
    for (struct station_info* s = list; s; s = STAILQ_NEXT(s, next))
      if (memcmp(s->bssid, d.mac, 6) == 0) ip = IPAddress(s->ip.addr).toString();
    String name = d.name[0] ? clean(String(d.name)) : String("Unknown");
    p += "<tr><td>" + name + "<br><small>" + macText(d.mac) + "</small><td>" + ip +
         "<td>" + String(d.sent / 1024) + " KB<td>" + String(d.got / 1024) + " KB";
  }
  wifi_softap_free_station_info();
  p += F("</table>");

  web.send(200, "text/html", p);
}

// ---------- Settings page ----------
const char SETTINGS_JS[] PROGMEM = R"rawliteral(<script>
const $=id=>document.getElementById(id);
async function refresh(){
  try{
    const t=(await(await fetch('/settings/data')).text()).split('\n');
    const i=t[0].indexOf('|'),s=i<0?t[0]:t[0].slice(0,i),n=i<0?'':t[0].slice(i+1);
    $('st').textContent=s==='online'?'\u{1F7E2} Online ('+n+')':s==='disabled'?'\u26AA Disabled':'\u{1F534} Offline';
    $('cnt').textContent=t[1];$('topsent').textContent=t[2];$('toprecv').textContent=t[3];
  }catch(e){}
}
async function scan(){
  const m=$('scanmsg'),list=$('nets');
  m.textContent='Scanning (the page may pause)...';list.innerHTML='';
  try{await fetch('/settings/scan?start=1')}catch(e){}
  for(let i=0;i<14;i++){
    await new Promise(r=>setTimeout(r,1500));
    let t;try{t=await(await fetch('/settings/scan')).text()}catch(e){continue}
    if(!t.startsWith('done'))continue;
    const best={};
    t.split('\n').slice(1).filter(Boolean).forEach(l=>{
      const p=l.split('\t'),r=+p[0],lock=p[1]!=='0',n=p.slice(2).join('\t');
      if(n&&(!best[n]||r>best[n].r))best[n]={r,lock};
    });
    const names=Object.keys(best).sort((a,b)=>best[b].r-best[a].r);
    names.forEach(n=>{
      const b=document.createElement('button');b.type='button';b.className='net';
      b.textContent=(best[n].lock?'\u{1F512} ':'')+n+'  ('+best[n].r+' dBm)';
      b.onclick=()=>{$('ssid').value=n;$('pass').focus()};
      list.appendChild(b);
    });
    m.textContent=names.length?names.length+' found, tap one to select':'No networks found';
    return;
  }
  m.textContent='No result, try again';
}
setInterval(async()=>{try{const r=await fetch('/settings/log');const e=$('log');
  e.textContent=await r.text();e.scrollTop=e.scrollHeight}catch(x){}},2000);
refresh();
</script>)rawliteral";

String fmtBytes(uint32_t b) {
  if (b < 1024) return String(b) + " B";
  if (b < 1048576) return String(b / 1024.0, 1) + " KB";
  return String(b / 1048576.0, 1) + " MB";
}

String deviceLabel(const Device* d) {
  return d->name[0] ? String(d->name) : macText(d->mac);
}

// Plain-text status for the Refresh button
void handleData() {
  String st;
  if (!cfg.staEnabled) st = "disabled";
  else if (WiFi.status() == WL_CONNECTED) {
    String n = WiFi.SSID();
    n.replace("\n", " ");
    st = "online|" + n;
  } else st = "offline";

  const Device *topSent = nullptr, *topGot = nullptr;
  for (const Device& d : devices) {
    if (!d.used) continue;
    if (!topSent || d.sent > topSent->sent) topSent = &d;
    if (!topGot || d.got > topGot->got) topGot = &d;
  }
  String a = (topSent && topSent->sent) ? deviceLabel(topSent) + " (" + fmtBytes(topSent->sent) + ")" : String("-");
  String b = (topGot && topGot->got) ? deviceLabel(topGot) + " (" + fmtBytes(topGot->got) + ")" : String("-");

  web.send(200, "text/plain",
           st + "\n" + String(wifi_softap_get_station_num()) + "\n" + a + "\n" + b + "\n");
}

void handleSettings() {
  String p = pageHead("IoT Hub settings", false, 2);
  p += F("<h2>Settings</h2><h3>Phone hotspot</h3><p>Status: <span id=st>...</span></p><p>");

  if (!cfg.locked)
    p += F("<button type=button onclick=scan()>Search</button> ");
  p += F("<button type=button onclick=refresh()>Refresh</button> ");
  if (!cfg.locked) {
    p += F("<form method=post style='display:inline' action=/settings/");
    p += cfg.staEnabled ? F("staoff><button>Turn off") : F("staon><button>Turn on");
    p += F("</button></form>");
  }
  p += F(" <span id=scanmsg></span></p><div id=nets></div>");

  if (!cfg.locked) {
    p += F("<form method=post action=/settings/sta>"
           "<label>SSID<input id=ssid name=ssid maxlength=32 required value=\"");
    p += esc(cfg.staSsid);
    p += F("\"></label><label>Password"
           "<input id=pass type=password name=pass maxlength=64 "
           "placeholder='blank = keep (same network) or open network'></label>"
           "<button>Connect</button></form>");
  }

  p += F("<h3>Activity</h3><table>"
         "<tr><td>Connected devices<td id=cnt>-"
         "<tr><td>Sent the most data<td id=topsent>-"
         "<tr><td>Received the most data<td id=toprecv>-</table>");

  if (cfg.locked) {
    p += F("<h3>&#x1F512; Locked</h3><p>Settings can't be changed until you unlock.</p>"
           "<form method=post action=/settings/unlock><button>Unlock</button></form>");
  } else {
    p += F("<h3>Router hotspot</h3><form method=post action=/settings/ap>"
           "<label>SSID<input name=ssid maxlength=32 required value=\"");
    p += esc(cfg.apSsid);
    p += F("\"></label><label>Password"
           "<input type=password name=pass maxlength=63 placeholder='leave blank to keep'></label>"
           "<label>Security<select name=sec><option value=wpa2");
    if (!cfg.apOpen) p += F(" selected");
    p += F(">WPA2<option value=open");
    if (cfg.apOpen) p += F(" selected");
    p += F(">Open (no password)</select></label><label>Subnet (router IP)"
           "<input name=ip required value=\"");
    p += IPAddress(cfg.apIp[0], cfg.apIp[1], cfg.apIp[2], cfg.apIp[3]).toString();
    p += F("\"></label><button>Set</button>"
           "<p><small>Password: 8 to 63 characters. Saving restarts the router, "
           "and a new subnet means a new dashboard address.</small></p></form>"
           "<h3>Lock settings</h3><form method=post action=/settings/lock>"
           "<button>Lock</button></form>");
  }

  p += F("<h3>Device management</h3><form method=post action=/settings/restart>"
         "<button>Restart</button></form>"
         "<h3>Log</h3><pre id=log style='max-height:300px;overflow:auto;"
         "white-space:pre-wrap;font-size:.8em'>");
  p += esc(String(logBuf));
  p += F("</pre>");
  p += FPSTR(SETTINGS_JS);
  web.send(200, "text/html", p);
}

void handleLog() {
  web.send(200, "text/plain", logBuf);
}

void restartSoon() { logLine("Restarting..."); restartAt = millis() + 1500; }

void handleStaSave() {
  if (cfg.locked) return message(403, "Locked.");

  String ssid = web.arg("ssid"), pass = web.arg("pass");
  if (ssid.length() < 1 || ssid.length() > 32)
    return message(400, "SSID must be 1 to 32 characters.");
  if (pass.length() && (pass.length() < 8 || pass.length() > 64))
    return message(400, "Password must be 8 to 64 characters.");

  bool sameNetwork = ssid == String(cfg.staSsid);
  strlcpy(cfg.staSsid, ssid.c_str(), sizeof(cfg.staSsid));
  if (pass.length() || !sameNetwork)            // new network + blank = open network
    strlcpy(cfg.staPass, pass.c_str(), sizeof(cfg.staPass));
  cfg.staEnabled = 1;
  saveConfig();

  WiFi.disconnect(false);                       // reconnect right away, no restart
  trying = false;
  scanUntil = 0;
  lastTry = millis() - 10001;
  logLine("Connecting to " + ssid);
  message(200, "Saved. Connecting to " + esc(ssid) + " now. Your connection to " +
               "IoT-Hub may blink while the channel changes. Check the status on the settings page.");
}

void handleStaPower(bool on) {
  if (cfg.locked) return message(403, "Locked.");
  cfg.staEnabled = on;
  saveConfig();
  if (!on) { WiFi.disconnect(false); trying = false; }
  else { trying = false; scanUntil = 0; lastTry = millis() - 10001; }
  logLine(on ? "Phone hotspot enabled" : "Phone hotspot disabled");
  web.sendHeader("Location", "/settings");
  web.send(303);
}

// Start a scan (?start=1) or fetch its result
void handleScan() {
  if (cfg.locked) { web.send(403, "text/plain", "locked"); return; }

  if (web.hasArg("start")) {
    WiFi.disconnect(false);                     // a scan can't run mid-connection
    trying = false;
    scanUntil = millis() + 20000;
    WiFi.scanDelete();
    WiFi.scanNetworks(true, false);
    logLine("Scanning for networks...");
    web.send(200, "text/plain", "scanning");
    return;
  }

  int n = WiFi.scanComplete();
  if (n < 0) { web.send(200, "text/plain", n == -1 ? "scanning" : "idle"); return; }

  String out = "done\n";
  for (int i = 0; i < n; i++) {
    String name = WiFi.SSID(i);
    if (name.indexOf('\n') >= 0 || name.indexOf('\t') >= 0) continue;
    out += String(WiFi.RSSI(i)) + "\t" +
           (WiFi.encryptionType(i) == ENC_TYPE_NONE ? "0" : "1") + "\t" + name + "\n";
  }
  WiFi.scanDelete();
  scanUntil = 0;
  lastTry = millis() - 10001;
  logLine("Scan found " + String(n) + " networks");
  web.send(200, "text/plain", out);
}

void handleApSave() {
  if (cfg.locked) return message(403, "Locked.");

  String ssid = web.arg("ssid"), pass = web.arg("pass");
  bool open = web.arg("sec") == "open";
  if (ssid.length() < 1 || ssid.length() > 32)
    return message(400, "SSID must be 1 to 32 characters.");

  String finalPass = pass.length() ? pass : String(cfg.apPass);
  if (!open && (finalPass.length() < 8 || finalPass.length() > 63))
    return message(400, "WPA2 needs a password of 8 to 63 characters.");

  IPAddress ip;
  if (!ip.fromString(web.arg("ip")) || ip[3] == 0 || ip[3] == 255)
    return message(400, "That isn't a valid router IP, e.g. 192.168.50.1");
  bool isPrivate = ip[0] == 10 || (ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31) ||
                   (ip[0] == 192 && ip[1] == 168);
  if (!isPrivate)
    return message(400, "Use a private address: 10.x.x.x, 172.16-31.x.x or 192.168.x.x.");
  if (WiFi.status() == WL_CONNECTED &&
      ((uint32_t)ip & 0x00FFFFFF) == ((uint32_t)WiFi.localIP() & 0x00FFFFFF))
    return message(400, "That subnet is the same as your phone's. Choose a different one.");

  strlcpy(cfg.apSsid, ssid.c_str(), sizeof(cfg.apSsid));
  strlcpy(cfg.apPass, finalPass.c_str(), sizeof(cfg.apPass));
  cfg.apOpen = open;
  for (int i = 0; i < 4; i++) cfg.apIp[i] = ip[i];
  saveConfig();
  logLine("Hub hotspot settings saved");
  message(200, "Saved. Restarting. Reconnect to " + esc(ssid) +
               " and open http://" + ip.toString());
  restartSoon();
}

void handleLock() {
  cfg.locked = 1;
  saveConfig();
  logLine("Admin locked");
  web.sendHeader("Location", "/settings");
  web.send(303);
}

void handleUnlock() {
  cfg.locked = 0;
  saveConfig();
  logLine("Admin unlocked");
  web.sendHeader("Location", "/settings");
  web.send(303);
}

void handleRestart() {
  message(200, "Restarting. Reconnect in about 20 seconds.");
  restartSoon();
}

// ---------- Main ----------
void setup() {
  Serial.begin(115200);
  loadConfig();
  hubIP = IPAddress(cfg.apIp[0], cfg.apIp[1], cfg.apIp[2], cfg.apIp[3]);

  WiFi.persistent(false);
  WiFi.mode(WIFI_AP_STA);
  WiFi.setAutoReconnect(false);

  // Share the phone's internet (NAT)
  err_t err = ip_napt_init(512, 16);
  logLine(err == ERR_OK ? "NAT ready" : "NAT failed");
  startHub();

  web.on("/", handleRoot);
  web.on("/report", handleReport);
  web.on("/settings", handleSettings);
  web.on("/settings/log", handleLog);
  web.on("/settings/data", handleData);
  web.on("/settings/sta", HTTP_POST, handleStaSave);
  web.on("/settings/staoff", HTTP_POST, []() { handleStaPower(false); });
  web.on("/settings/staon", HTTP_POST, []() { handleStaPower(true); });
  web.on("/settings/scan", handleScan);
  web.on("/settings/ap", HTTP_POST, handleApSave);
  web.on("/settings/lock", HTTP_POST, handleLock);
  web.on("/settings/unlock", HTTP_POST, handleUnlock);
  web.on("/settings/restart", HTTP_POST, handleRestart);

  phy_capture = countTraffic;
  web.begin();

  if (cfg.staEnabled && cfg.staSsid[0]) {
    WiFi.begin(cfg.staSsid, cfg.staPass);
    trying = true;
    lastTry = millis();
  }

  logLine("Dashboard: http://" + hubIP.toString());
}

void loop() {
  web.handleClient();
  keepUplink();
  if (restartAt && (long)(millis() - restartAt) >= 0) ESP.restart();
  static unsigned long lastSync = 0;
  if (millis() - lastSync > 500) { lastSync = millis(); syncDevices(); }
}