#include <ESP8266WiFi.h>
#include <WiFiUdp.h>
#include <DNSServer.h>
#include <ESP8266WebServer.h>
#include <WiFiManager.h>
#include <U8g2lib.h>
#include <Wire.h>
#include <LittleFS.h>
#include <ArduinoJson.h>

#define PCF8574_ADDR 0x20
#define CC320_PORT   30313

struct ChannelConfig {
  int  mode;          // MD
  int  trigger;       // IP (0=IP0, 1-8=IP1-IP8, 9-16=OP1-OP8)
  int  gate;          // GT (0=yok, 1-8=IP1-IP8, 9-16=OP1-OP8)
  int  flags;         // Sayisal bayrak degeri
  char delay_str[16]; // DL (ornek: "100.00ms")
  char width_str[16]; // PL (ornek: "10.00ms")
};

ChannelConfig channels[8];
char cc320_serial[16]  = "---";
char cc320_hw[16]      = "---"; // Donanim versiyonu (orn: HW001)
char cc320_sw[16]      = "---"; // Yazilim versiyonu (orn: V026)
int  encoderMode       = 0;   // RE0=Kapali, RE1=TekFaz, RE2=Quadrature
char triggerPeriodStr[16] = "---";  // Dahili tetik periyodu (ST ilk satiri)
// Kontrol menusundeki cihaz listesi (Ekle / Sil ile yonetilir, LittleFS'te saklanir)
#define MAX_DEVICES 12
#define DEV_ATICI   0
#define DEV_ISIK    1
#define DEV_KAMERA  2
#define DEV_SENSOR  3
const char* devTypeNames[4] = {"ATICI", "ISIK", "KAMERA", "SENSOR"};

struct Device {
  uint8_t type;  // DEV_ATICI / DEV_ISIK / DEV_KAMERA / DEV_SENSOR
  uint8_t num;   // Ayni turden kacinci (1 = isimsiz, 2 = "ATICI 2" ...)
  int     ch;    // Cikislarda OP indeksi (0..7), sensorde IP numarasi (1..8)
};

Device devices[MAX_DEVICES];
int    deviceCount = 0;

char cc320_ip[16]      = "192.168.1.100";
char ip_history[3][16] = {"", "", ""};

WiFiClient    cc320Client;
unsigned long lastHeartbeat    = 0;
unsigned long heartbeatSentAt  = 0;
bool          waitingHeartbeat = false;
bool          cc320Connected   = false;

// Sag ust durum gostergesi (WiFi dBm + [G] kutusu)
unsigned long lastRssiCheck   = 0;
int           cachedRssi      = -100;
bool          cachedWifiOK    = false;
int           lastDrawnRssi   = 999;
bool          lastDrawnWifiOK = false;
bool          lastDrawnCC320  = false;

U8G2_SH1106_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);

//  Config: LittleFS + JSON 
void addToHistory(const char* ip) {
  for (int i = 0; i < 3; i++) {
    if (strcmp(ip_history[i], ip) == 0) return;
  }
  strlcpy(ip_history[2], ip_history[1], 16);
  strlcpy(ip_history[1], ip_history[0], 16);
  strlcpy(ip_history[0], ip, 16);
}

void setDefaultDevices(int aticiCh, int isikCh, int kameraCh, int sensorIp) {
  deviceCount = 0;
  devices[deviceCount++] = { DEV_ATICI,  1, aticiCh  };
  devices[deviceCount++] = { DEV_ISIK,   1, isikCh   };
  devices[deviceCount++] = { DEV_KAMERA, 1, kameraCh };
  devices[deviceCount++] = { DEV_SENSOR, 1, sensorIp };
}

void saveConfig() {
  DynamicJsonDocument doc(1536);
  doc["cc320_ip"] = cc320_ip;
  JsonArray hist = doc.createNestedArray("history");
  for (int i = 0; i < 3; i++) {
    if (strlen(ip_history[i]) > 0) hist.add(ip_history[i]);
  }
  JsonArray devs = doc.createNestedArray("devices");
  for (int i = 0; i < deviceCount; i++) {
    JsonArray d = devs.createNestedArray();
    d.add(devices[i].type);
    d.add(devices[i].num);
    d.add(devices[i].ch);
  }
  File f = LittleFS.open("/config.json", "w");
  if (f) {
    serializeJson(doc, f);
    f.close();
    Serial.println("Config kaydedildi.");
  }
}

void loadConfig() {
  setDefaultDevices(0, 1, 2, 1);
  if (!LittleFS.exists("/config.json")) return;
  File f = LittleFS.open("/config.json", "r");
  if (!f) return;
  DynamicJsonDocument doc(1536);
  if (!deserializeJson(doc, f)) {
    strlcpy(cc320_ip, doc["cc320_ip"] | "192.168.1.100", sizeof(cc320_ip));

    JsonArray hist = doc["history"].as<JsonArray>();
    int idx = 0;
    for (JsonVariant v : hist) {
      if (idx >= 3) break;
      strlcpy(ip_history[idx++], v.as<const char*>(), 16);
    }
                        
    if (doc.containsKey("devices")) {
      deviceCount = 0;
      for (JsonArray d : doc["devices"].as<JsonArray>()) {
        if (deviceCount >= MAX_DEVICES) break;
        int type = d[0] | 0;
        int num  = d[1] | 1;
        int ch   = d[2] | 0;
        if (type < 0 || type > 3) continue;
        if (type == DEV_SENSOR) { if (ch < 1 || ch > 8) ch = 1; }
        else                    { if (ch < 0 || ch > 7) ch = 0; }
        devices[deviceCount++] = { (uint8_t)type, (uint8_t)num, ch };
      }
    } else {
      // Eski surum ayarlarindan tasima (atici_ch, isik_ch, kamera_ch, sensor_ip)
      int a = doc["atici_ch"]  | 0;
      int i = doc["isik_ch"]   | 1;
      int k = doc["kamera_ch"] | 2;
      int s = doc["sensor_ip"] | 1;
      setDefaultDevices((a >= 0 && a < 8) ? a : 0,
                        (i >= 0 && i < 8) ? i : 1,
                        (k >= 0 && k < 8) ? k : 2,
                        (s >= 1 && s <= 8) ? s : 1);
    }
  }
  f.close();
}

//  Cihaz Listesi Yardimcilari
String deviceName(int idx) {
  String s = devTypeNames[devices[idx].type];
  if (devices[idx].num > 1) s += " " + String(devices[idx].num);
  return s;
}

String deviceRowText(int idx) {
  String s = deviceName(idx);
  if (devices[idx].type == DEV_SENSOR) s += " (IP" + String(devices[idx].ch) + ")";
  else                                 s += " (OP" + String(devices[idx].ch + 1) + ")";
  return s;
}

// Ayni turde kullanilmayan en kucuk numara (silinen bosluklari doldurur)
int nextDeviceNum(int type) {
  for (int n = 1; n <= MAX_DEVICES; n++) {
    bool used = false;
    for (int i = 0; i < deviceCount; i++) {
      if (devices[i].type == type && devices[i].num == n) { used = true; break; }
    }
    if (!used) return n;
  }
  return 1;
}

// Yeni cihaz icin bos kanal oner (cikislar OP, sensorler IP)
int suggestChannel(int type) {
  bool isSensor = (type == DEV_SENSOR);
  int first = isSensor ? 1 : 0;
  int last  = isSensor ? 8 : 7;
  for (int c = first; c <= last; c++) {
    bool used = false;
    for (int i = 0; i < deviceCount; i++) {
      bool otherSensor = (devices[i].type == DEV_SENSOR);
      if (otherSensor == isSensor && devices[i].ch == c) { used = true; break; }
    }
    if (!used) return c;
  }
  return first;
}

//  Keypad (Debounce & Sekmesiz) 
const char keymap[4][4] = {
  {'1','2','3','A'},
  {'4','5','6','B'},
  {'7','8','9','C'},
  {'*','0','#','D'}
};

char scanKeypadRaw() {
  for (int row = 0; row < 4; row++) {
    uint8_t out = 0xFF & ~(1 << row);
    Wire.beginTransmission(PCF8574_ADDR);
    Wire.write(out);
    Wire.endTransmission();
    delayMicroseconds(200);

    Wire.requestFrom(PCF8574_ADDR, 1);
    if (Wire.available()) {
      uint8_t val = Wire.read();
      for (int col = 0; col < 4; col++) {
        if (!(val & (1 << (col + 4)))) {
          Wire.beginTransmission(PCF8574_ADDR);
          Wire.write(0xFF);
          Wire.endTransmission();
          return keymap[row][col];
        }
      }
    }
  }
  Wire.beginTransmission(PCF8574_ADDR);
  Wire.write(0xFF);
  Wire.endTransmission();
  return 0;
}

// Kenar Tetiklemeli (Edge-triggered)
char readKey() {
  static char lastKey = 0;
  static unsigned long lastDebounce = 0;
  char cur = scanKeypadRaw();

  if (cur != lastKey) {
    if (millis() - lastDebounce > 35) {
      lastKey = cur;
      lastDebounce = millis();
      if (cur != 0) {
        return cur;
      }
    }
  }
  return 0;
}

//  OLED Yardimcilari 
void drawStatus(const char* line1, const char* line2, bool showBack = false) {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_ncenB08_tr);
  u8g2.drawFrame(0, 0, 128, 64);
  u8g2.drawStr(10, 20, line1);
  u8g2.drawStr(10, 38, line2);
  if (showBack) {
    u8g2.setFont(u8g2_font_4x6_tr);
    u8g2.drawStr(2, 62, "*:Geri");
  }
  u8g2.sendBuffer();
}

//  Bekleyen Heartbeat Yanitini Temizle (aktif komut gondermeden once)
void clearPendingHeartbeat() {
  if (waitingHeartbeat) {
    unsigned long s = millis();
    while (millis() - s < 120 && !cc320Client.available()) delay(2);
    while (cc320Client.available()) cc320Client.read();
    waitingHeartbeat = false;
  }
  lastHeartbeat = millis();
}

//  Heartbeat (Bloklamayan, Yanit Takipli)
void heartbeat() {
  if (WiFi.status() != WL_CONNECTED) {
    cc320Connected   = false;
    waitingHeartbeat = false;
    if (cc320Client.connected()) cc320Client.stop();
    return;
  }

  if (cc320Connected && !cc320Client.connected()) {
    cc320Connected   = false;
    waitingHeartbeat = false;
    Serial.println("[Heartbeat] TCP soketi kapandi!");
    return;
  }

  if (waitingHeartbeat) {
    if (cc320Client.available() > 0) {
      while (cc320Client.available()) cc320Client.read();
      waitingHeartbeat = false;
      cc320Connected   = true;
      lastHeartbeat    = millis();
    } else if (millis() - heartbeatSentAt > 2000) {
      cc320Connected   = false;
      waitingHeartbeat = false;
      cc320Client.stop();
      Serial.println("[Heartbeat] CC320 yanit vermedi - baglanti koptu!");
    }
    return;
  }

  if (cc320Connected && millis() - lastHeartbeat > 5000) {
    while (cc320Client.available()) cc320Client.read();
    cc320Client.print("VR\r");
    heartbeatSentAt  = millis();
    lastHeartbeat    = millis();
    waitingHeartbeat = true;
    Serial.println("Heartbeat: VR gonderildi");
  }
}

//  Sag Ust Durum Gostergesi (4x6 font: WiFi dBm + [G] kutusu)
void refreshStatusCache(bool force) {
  bool wifiNow = (WiFi.status() == WL_CONNECTED);
  cachedWifiOK = wifiNow;
  if (wifiNow && (force || lastRssiCheck == 0 || millis() - lastRssiCheck >= 1000)) {
    cachedRssi    = WiFi.RSSI();
    lastRssiCheck = millis();
  }
}

void drawStatusIcons() {
  // Sadece sag ust bolgeyi (x=100..127, y=0..10) RAM tamponunda temizle
  u8g2.setDrawColor(0);
  u8g2.drawBox(100, 0, 28, 11);
  u8g2.setDrawColor(1);

  u8g2.setFont(u8g2_font_4x6_tr);

  // 1) WiFi dBm (orn: -62) veya kopuksa ustu cizili ---
  if (cachedWifiOK) {
    String rssiStr = String(cachedRssi);
    int rx = 118 - (int)rssiStr.length() * 4;
    if (rx < 100) rx = 100;
    u8g2.drawStr(rx, 8, rssiStr.c_str());
  } else {
    u8g2.drawStr(105, 8, "---");
    u8g2.drawLine(104, 9, 117, 1);
  }

  // 2) Gardasoft tek [G] kutusu (bagli = dolu, kopuk = bos cerceve)
  if (cc320Connected) {
    u8g2.drawBox(120, 1, 8, 9);
    u8g2.setDrawColor(0);
    u8g2.drawStr(122, 8, "G");
    u8g2.setDrawColor(1);
  } else {
    u8g2.drawFrame(120, 1, 8, 9);
    u8g2.drawStr(122, 8, "G");
  }

  lastDrawnWifiOK = cachedWifiOK;
  lastDrawnRssi   = cachedRssi;
  lastDrawnCC320  = cc320Connected;
}

void drawHeader(const char* title, int lineY) {
  u8g2.setFont(u8g2_font_7x13B_tr);
  int textY = (lineY <= 12) ? 10 : (lineY - 2);
  String tStr = String(title);
  if (tStr.length() > 13) tStr = tStr.substring(0, 13);
  u8g2.drawStr(2, textY, tStr.c_str());
  refreshStatusCache(false);
  drawStatusIcons();
  u8g2.drawHLine(0, lineY, 128);
}

void drawHeader(const char* title) {
  drawHeader(title, 13);
}

// Sadece sag ust durum alanini (tile x=12..15, y=0..1 => 96..127, 0..15) kismi guncelle
void updateStatusCorner() {
  heartbeat();
  refreshStatusCache(false);

  bool changed = (cachedWifiOK != lastDrawnWifiOK) ||
                 (cc320Connected != lastDrawnCC320) ||
                 (cachedWifiOK && cachedRssi != lastDrawnRssi);

  if (changed) {
    drawStatusIcons();
    u8g2.updateDisplayArea(12, 0, 4, 2);
  }
}

void waitForBack() {
  while (scanKeypadRaw() != 0) {
    heartbeat();
    delay(10);
  }
  while (true) {
    heartbeat();
    char k = readKey();
    if (k == '*') return;
    delay(15);
  }
}

//  CC320 TCP Yanit Okuyucu 
String readCC320Response(unsigned long timeoutMs = 1500) {
  String response = "";
  unsigned long start = millis();
  while (millis() - start < timeoutMs) {
    while (cc320Client.available()) {
      char c = cc320Client.read();
      response += c;
      if (c == '>') return response;
    }
    if (response.length() > 0) {
      delay(30);
      if (!cc320Client.available()) {
        return response;
      }
    }
    delay(2);
  }
  return response;
}

//  CC320'ye Komut Gonderme ve EEPROM'a Kaydetme 
bool sendCC320Command(const String& cmd) {
  if (WiFi.status() != WL_CONNECTED || !cc320Client.connected()) {
    cc320Connected = false;
    return false;
  }
  clearPendingHeartbeat();
  while (cc320Client.available()) cc320Client.read();

  cc320Client.print(cmd + "\r");
  String resp = readCC320Response(1500);
  Serial.print("[KOMUT] "); Serial.print(cmd); Serial.print(" -> [YANIT] "); Serial.println(resp);

  if (resp.length() == 0 && !cc320Client.connected()) {
    cc320Connected = false;
    return false;
  }
  if (resp.length() > 0) {
    lastHeartbeat  = millis();
    cc320Connected = true;
  }
  if (resp.indexOf("Err") != -1) {
    Serial.println("HATA: Komut CC320 tarafindan reddedildi!");
    return false;
  }
  return true;
}

void saveToCC320EEPROM() {
  sendCC320Command("AW");
  Serial.println(">> AW komutu gonderildi: Ayarlar CC320 EEPROM'una kalici kaydedildi.");
}

void parseVersionInfo(const String& text) {
  // Ornek: "VRCC320(HW001) V026" veya "(HW001) V026, serial number 215413"
  int hwIdx = text.indexOf("HW");
  if (hwIdx != -1) {
    int end = hwIdx + 2;
    while (end < (int)text.length() && (isDigit(text[end]) || text[end] == '.')) end++;
    if (end > hwIdx + 2) {
      strlcpy(cc320_hw, text.substring(hwIdx, end).c_str(), sizeof(cc320_hw));
    }
  }
  int searchStart = 0;
  if (text.startsWith("VR")) searchStart = 2;
  for (int i = searchStart; i < (int)text.length() - 1; i++) {
    if ((text[i] == 'V' || text[i] == 'v') && isDigit(text[i + 1])) {
      int end = i + 1;
      while (end < (int)text.length() && (isDigit(text[end]) || text[end] == '.')) end++;
      String sw = "V" + text.substring(i + 1, end);
      strlcpy(cc320_sw, sw.c_str(), sizeof(cc320_sw));
      break;
    }
  }
}

void fetchSerialNumber(const char* ip) {
  strlcpy(cc320_serial, "---", sizeof(cc320_serial));

  WiFiClient http;
  http.setTimeout(1200);
  if (http.connect(ip, 80)) {
    http.print("GET / HTTP/1.0\r\nHost: ");
    http.print(ip);
    http.print("\r\nConnection: close\r\n\r\n");

    unsigned long start = millis();
    String buffer = "";
    while (http.connected() && millis() - start < 1800) {
      while (http.available()) {
        char c = http.read();
        buffer += c;
        if (buffer.length() > 500) {
          buffer = buffer.substring(buffer.length() - 200);
        }
        int idx = buffer.indexOf("serial number");
        if (idx != -1 && buffer.length() >= idx + 22) {
          int digitStart = idx + 13;
          while (digitStart < buffer.length() && !isDigit(buffer[digitStart])) digitStart++;
          int digitEnd = digitStart;
          while (digitEnd < buffer.length() && isDigit(buffer[digitEnd])) digitEnd++;
          if (digitEnd > digitStart) {
            String sn = buffer.substring(digitStart, digitEnd);
            sn.trim();
            strlcpy(cc320_serial, sn.c_str(), sizeof(cc320_serial));
            if (strcmp(cc320_hw, "---") == 0 || strcmp(cc320_sw, "---") == 0) {
              parseVersionInfo(buffer);
            }
            Serial.print("Seri Numarasi (HTTP): "); Serial.println(cc320_serial);
            http.stop();
            return;
          }
        }
      }
    }
    http.stop();
  }

  WiFiUDP udp;
  udp.begin(30310);
  udp.beginPacket(ip, 30311);
  udp.write("Gardasoft Search");
  udp.endPacket();

  unsigned long startUdp = millis();
  while (millis() - startUdp < 1200) {
    int packetSize = udp.parsePacket();
    if (packetSize > 0) {
      char packetBuffer[128];
      int len = udp.read(packetBuffer, sizeof(packetBuffer) - 1);
      if (len > 0) {
        packetBuffer[len] = '\0';
        String reply = String(packetBuffer);
        int p1 = reply.indexOf(',');
        if (p1 != -1) {
          int p2 = reply.indexOf(',', p1 + 1);
          if (p2 != -1) {
            int p3 = reply.indexOf(',', p2 + 1);
            if (p3 != -1) {
              String sn = reply.substring(p2 + 1, p3);
              sn.trim();
              strlcpy(cc320_serial, sn.c_str(), sizeof(cc320_serial));
              Serial.print("Seri Numarasi (UDP): "); Serial.println(cc320_serial);
              udp.stop();
              return;
            }
          }
        }
      }
    }
    delay(10);
  }
  udp.stop();
}

//  Parametre Ayiklayici 
String extractParam(const String& line, const String& key) {
  int idx = line.indexOf(key);
  if (idx == -1) return "";
  idx += key.length();
  while (idx < line.length() && (line[idx] == ' ' || line[idx] == '=')) idx++;
  int end = line.indexOf(',', idx);
  if (end == -1) end = line.indexOf('\r', idx);
  if (end == -1) end = line.indexOf('\n', idx);
  if (end == -1) end = line.indexOf('>', idx);
  if (end == -1) end = line.length();
  String val = line.substring(idx, end);
  val.trim();
  return val;
}

int parseFlags(const String& line) {
  // Sadece bayrak bolumunde ara: son virgul ile '>' arasindaki kisim
  // Ornek: "OP1: MD=2, IP=1, GT=0, DL=10.00ms, PL=5.00ms, IOGEFR>"
  int fl = 0;
  int lastComma = line.lastIndexOf(',');
  int gtPos     = line.indexOf('>');
  if (lastComma == -1) return fl; // Gecersiz yanit

  String flagSection;
  if (gtPos != -1 && gtPos > lastComma) {
    flagSection = line.substring(lastComma + 1, gtPos);
  } else {
    flagSection = line.substring(lastComma + 1);
  }
  flagSection.trim();
  Serial.print("[FLAGS] Bayrak bolumu: '"); Serial.print(flagSection); Serial.println("'");

  if (flagSection.indexOf('I') != -1) fl += 1;
  if (flagSection.indexOf('O') != -1) fl += 2;
  if (flagSection.indexOf('G') != -1) fl += 4;
  if (flagSection.indexOf('E') != -1) fl += 8;
  if (flagSection.indexOf('F') != -1) fl += 16;
  if (flagSection.indexOf('R') != -1) fl += 32;
  if (flagSection.indexOf('P') != -1) fl += 64;
  return fl;
}

//  Gosterim Yardimcilari
// "100.00ms" / "8.000ms" -> "100ms" / "8ms", "0.100s" -> "0.1s"
String shortVal(const char* s) {
  String v = String(s);
  int u = 0;
  while (u < (int)v.length() && (isDigit(v[u]) || v[u] == '.')) u++;
  String num  = v.substring(0, u);
  String unit = v.substring(u);
  if (num.indexOf('.') != -1) {
    while (num.endsWith("0")) num.remove(num.length() - 1);
    if (num.endsWith(".")) num.remove(num.length() - 1);
  }
  return num + unit;
}

// "1.000s" / "40.000ms" -> ms cinsinden sade metin ("1000", "40")
String periodToMsText(const char* s) {
  String v = String(s);
  int u = 0;
  while (u < (int)v.length() && (isDigit(v[u]) || v[u] == '.')) u++;
  if (u == 0) return "";
  float n = v.substring(0, u).toFloat();
  String unit = v.substring(u);
  unit.trim();
  unit.toLowerCase();
  if (unit == "s") n *= 1000.0;
  else if (unit == "us") n /= 1000.0;
  String out = String(n, 3);
  while (out.endsWith("0")) out.remove(out.length() - 1);
  if (out.endsWith(".")) out.remove(out.length() - 1);
  return out;
}

// Kanal moduna gore Gecikme (DL) veya Puls (PL) encoder bazli mi?
// MD=2 Pulse TT (ms/ms), MD=3 Pulse TE (ms/p), MD=4 Pulse ET (p/ms), MD=5 Pulse EE (p/p)
bool isDelayEncoder(int mode) {
  return (mode == 4 || mode == 5 || mode == 7 || mode == 11 || mode == 12 || mode == 13);
}

bool isPulseEncoder(int mode) {
  return (mode == 3 || mode == 5 || mode == 12);
}

// Sadece tam sayi kismini al (encoder palsleri icin: "500p" / "500.000" -> "500")
String plainIntText(const char* s) {
  String v = String(s);
  String out = "";
  for (unsigned int i = 0; i < v.length(); i++) {
    if (isDigit(v[i])) out += v[i];
    else if (out.length() > 0) break;
  }
  return out;
}

// Ekranda gosterim: encoder ise "500p", zaman ise "8ms"
String formatValDisplay(const char* rawVal, bool isEnc) {
  if (isEnc) {
    String n = plainIntText(rawVal);
    if (n.length() == 0) n = "0";
    return n + "p";
  }
  return shortVal(rawVal);
}

// RT komutuna gonderilecek parametre: encoder ise birimsiz sayi ("500"), zaman ise birimli ("2.000ms")
String formatParamForRT(const char* rawVal, bool isEnc) {
  if (isEnc) {
    String n = plainIntText(rawVal);
    if (n.length() == 0) n = "0";
    return n;
  }
  String v = String(rawVal);
  v.trim();
  if (v.length() == 0) return "0ms";
  String low = v;
  low.toLowerCase();
  if (low.endsWith("ms") || low.endsWith("us") || low.endsWith("s")) {
    return v;
  }
  String n = plainIntText(rawVal);
  if (n.length() == 0) n = "0";
  return n + "ms";
}

//  Mod ve Tetik Ismi Yardimcilari 
const char* getModeName(int mode) {
  switch (mode) {
    case 0:  return "Kapali";
    case 1:  return "Acik";
    case 2:  return "Pulse TT";
    case 3:  return "Pulse TE";
    case 4:  return "Pulse ET";
    case 5:  return "Pulse EE";
    case 6:  return "Div Trig";
    case 7:  return "Div Enc";
    case 8:  return "Burst T";
    case 10: return "Buffer T";
    case 11: return "Buffer E";
    case 12: return "Burst E";
    case 13: return "Counter";
    case 14: return "MinPulse";
    case 15: return "MaxPulse";
    case 16: return "D-Latch";
    case 17: return "RS-Latch";
    default: return "Diger";
  }
}

// Tetik Kaynagi Donusumu (0=IP0, 1-8=IP1-IP8, 9-16 -> OP1-OP8 [-8 Kurali])
const char* getShortPulseModeName(int mode) {
  switch (mode) {
    case 2: return "Zaman(TT)";
    case 3: return "ms+Enc(TE)";
    case 4: return "Enc+ms(ET)";
    case 5: return "Enc+Enc(EE)";
    default: return getModeName(mode);
  }
}

String getTriggerName(int ip) {
  if (ip == 0) return "IP0 (Dahili)";
  if (ip >= 1 && ip <= 8) return "IP" + String(ip);
  if (ip >= 9 && ip <= 16) return "OP" + String(ip - 8); // 9-8 = OP1, 12-8 = OP4
  if (ip >= 17 && ip <= 24) return "OP" + String(ip - 8) + " (Sanal)";
  return "-";
}

//  Tek Bir Kanali Guncel Olarak Tekrar Oku (STc) 
void refreshChannel(int ch) {
  clearPendingHeartbeat();
  while (cc320Client.available()) cc320Client.read();
  cc320Client.print("ST" + String(ch) + "\r");
  String chResp = readCC320Response(1500);

  int idx = ch - 1;
  channels[idx].mode    = extractParam(chResp, "MD").toInt();
  channels[idx].trigger = extractParam(chResp, "IP").toInt();
  channels[idx].gate    = extractParam(chResp, "GT").toInt();
  channels[idx].flags   = parseFlags(chResp);

  String dl = extractParam(chResp, "DL");
  if (dl.length() > 0) strlcpy(channels[idx].delay_str, dl.c_str(), sizeof(channels[idx].delay_str));
  else strlcpy(channels[idx].delay_str, "0ms", sizeof(channels[idx].delay_str));

  String pl = extractParam(chResp, "PL");
  if (pl.length() > 0) strlcpy(channels[idx].width_str, pl.c_str(), sizeof(channels[idx].width_str));
  else strlcpy(channels[idx].width_str, "0ms", sizeof(channels[idx].width_str));
}

//  Genel Ayarlar: ST ilk satiri ("No encoder, trigger period = 1.000s")
void readGeneralSettings() {
  // Encoder modunu ST komutundan belirle (RE tek basina Err4 verir)
  clearPendingHeartbeat();
  while (cc320Client.available()) cc320Client.read();
  cc320Client.print("ST\r");
  String stAll = readCC320Response(1000);

  if (stAll.indexOf("1-wire") != -1 || stAll.indexOf("1 wire") != -1 || stAll.indexOf("RE1") != -1) {
    encoderMode = 1;
  } else if (stAll.indexOf("2-wire") != -1 || stAll.indexOf("quad") != -1 || stAll.indexOf("RE2") != -1) {
    encoderMode = 2;
  } else {
    encoderMode = 0;
  }

  // Dahili tetik periyodu
  strlcpy(triggerPeriodStr, "---", sizeof(triggerPeriodStr));
  int pIdx = stAll.indexOf("period");
  if (pIdx != -1) {
    int eq = stAll.indexOf('=', pIdx);
    if (eq != -1) {
      int endCR = stAll.indexOf('\r', eq);
      int endLF = stAll.indexOf('\n', eq);
      int end = endCR;
      if (end == -1 || (endLF != -1 && endLF < end)) end = endLF;
      if (end == -1) end = stAll.indexOf('>', eq);
      if (end == -1) end = stAll.length();
      String p = stAll.substring(eq + 1, end);
      p.trim();
      if (p.length() > 0) strlcpy(triggerPeriodStr, p.c_str(), sizeof(triggerPeriodStr));
    }
  }
  Serial.printf("[ST Genel Ayarlar]: RE%d | Tetik periyodu: %s\n", encoderMode, triggerPeriodStr);
  Serial.println("==========================================\n");
}

//  Versiyon ve 8 Kanal Bilgisini TEK TEK Cekme 
bool fetchCC320Data() {
  Serial.println("\n==========================================");
  Serial.println("  GARDASOFT CC320 VERILERI CEKILIYOR...");
  Serial.println("==========================================");
  drawStatus("Veriler Aliniyor", "Lutfen Bekleyin...");

  strlcpy(cc320_hw, "---", sizeof(cc320_hw));
  strlcpy(cc320_sw, "---", sizeof(cc320_sw));

  while (cc320Client.available()) cc320Client.read();
  cc320Client.print("VR\r");
  String vrResp = readCC320Response(1500);
  vrResp.replace(">", "");
  vrResp.replace("\r", "");
  vrResp.replace("\n", "");
  vrResp.trim();
  Serial.print("[VR] Ham Yanit       : "); Serial.println(vrResp);
  if (vrResp.length() > 0) {
    parseVersionInfo(vrResp);
  }

  fetchSerialNumber(cc320_ip);

  // Hem VR hem HTTP'den SW bulunamadiysa ve VR sadece sayi donduyse (orn: "026")
  if (strcmp(cc320_sw, "---") == 0 && vrResp.length() > 0) {
    String clean = vrResp;
    if (clean.startsWith("VR")) clean = clean.substring(2);
    clean.trim();
    if (clean.length() > 0 && isDigit(clean[0])) {
      String sw = "V" + clean;
      strlcpy(cc320_sw, sw.c_str(), sizeof(cc320_sw));
    }
  }

  Serial.print("[HW] Donanim Surumu  : "); Serial.println(cc320_hw);
  Serial.print("[SW] Yazilim Surumu  : "); Serial.println(cc320_sw);
  Serial.print("[SN] Seri Numarasi   : "); Serial.println(cc320_serial);
  Serial.println("------------------------------------------");

  for (int ch = 1; ch <= 8; ch++) {
    char statusBuf[24];
    snprintf(statusBuf, sizeof(statusBuf), "Kanal %d/8 Okunuyor", ch);
    drawStatus("Veriler Aliniyor", statusBuf);

    refreshChannel(ch);
    int idx = ch - 1;

    Serial.printf("[ST%d] Kanal %d | Mod: %d (%s) | Tetik: %s (IP=%d) | DL: %s | PL: %s\n",
                  ch, ch, channels[idx].mode, getModeName(channels[idx].mode),
                  getTriggerName(channels[idx].trigger).c_str(), channels[idx].trigger,
                  channels[idx].delay_str, channels[idx].width_str);
  }

  Serial.println("==========================================\n");

  readGeneralSettings();

  return true;
}

//  Sayisal Deger Giris Ekrani (Gecikme / Darbe Icin) 
String numericEntryScreen(const char* title, const String& initialVal, const char* unit, bool allowDot) {
  String val = "";
  for (unsigned int i = 0; i < initialVal.length(); i++) {
    char c = initialVal[i];
    if (isDigit(c) || (allowDot && c == '.')) val += c;
  }

  bool needRedraw = true;
  while (true) {
    if (needRedraw) {
      u8g2.clearBuffer();
      drawHeader(title, 15);

      u8g2.setFont(u8g2_font_9x18B_tf);
      String dsp = val + " " + String(unit) + "_";
      u8g2.drawStr(6, 38, dsp.c_str());

      u8g2.setFont(u8g2_font_4x6_tr);
      if (allowDot) u8g2.drawStr(2, 54, "0-9:Rakam  A:Nokta");
      else          u8g2.drawStr(2, 54, "0-9:Pals Sayisi");
      u8g2.drawStr(2, 63, "*:Sil/Iptal  #:Kaydet");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == 0) { delay(15); continue; }

    if (k >= '0' && k <= '9') {
      if (val.length() < 8) { val += k; needRedraw = true; }
    } else if (k == 'A' && allowDot) {
      if (val.length() > 0 && val.indexOf('.') == -1) { val += '.'; needRedraw = true; }
    } else if (k == '*') {
      if (val.length() > 0) { val = val.substring(0, val.length() - 1); needRedraw = true; }
      else return ""; // Iptal
    } else if (k == '#') {
      if (val.length() > 0) return val;
    }
  }
}

String numericEntryScreen(const char* title, const String& initialVal) {
  return numericEntryScreen(title, initialVal, "ms", true);
}

// ─── Encoder Sayac Canli Ekrani (VL komutu) ─────────────────────
// HTTP Port 80 uzerinden web komutu atip yanit alma (Web arayuzunun yaptigi sey)
String getWebCommandOutput(const char* ip, const String& cmd) {
  WiFiClient http;
  http.setTimeout(400);
  if (!http.connect(ip, 80)) return "";

  http.print("GET /general.htm?cmd=" + cmd + "&submit3=Send HTTP/1.0\r\nHost: " + String(ip) + "\r\nConnection: close\r\n\r\n");

  unsigned long start = millis();
  String buffer = "";
  while (http.connected() && millis() - start < 600) {
    while (http.available()) {
      char c = http.read();
      buffer += c;
    }
  }
  http.stop();

  // "Previous output:" sonrasindaki kismi yakala
  int pOut = buffer.indexOf("Previous output:");
  if (pOut != -1) {
    int startVal = pOut + 16;
    int endVal = buffer.indexOf("<", startVal);
    if (endVal == -1) endVal = buffer.indexOf("\n", startVal);
    String res = buffer.substring(startVal, endVal);
    res.replace("&gt;", "");
    res.replace(">", "");
    res.trim();
    return res;
  }
  return "";
}

void encoderCounterScreen() {
  String lastDisplay = "---";
  int failCount = 0;

  while (true) {
    String resp = "";

    // 1. Once TCP uzerinden EN dene
    clearPendingHeartbeat();
    while (cc320Client.available()) cc320Client.read();
    cc320Client.print("EN\r");
    resp = readCC320Response(150);

    // 2. Eger TCP bos donerse, HTTP Port 80 web arayuzunden oku
    if (resp.length() == 0 || resp.indexOf("Err") != -1) {
      resp = getWebCommandOutput(cc320_ip, "en");
    }

    resp.replace(">", "");
    resp.replace("\r", "");
    resp.replace("\n", "");
    resp.trim();

    int vlIdx = resp.indexOf("VL");
    if (vlIdx != -1) resp = resp.substring(vlIdx + 2);
    resp.trim();

    Serial.print("[Sayac Okuma]: "); Serial.println(resp);

    if (resp.length() > 0 && resp.indexOf("Err") == -1) {
      lastDisplay = resp;
      failCount = 0;
      cc320Connected = true;
    } else {
      failCount++;
      if (failCount >= 3 || WiFi.status() != WL_CONNECTED) {
        cc320Connected = false;
      }
    }

    u8g2.clearBuffer();
    drawHeader("ENCODER SAYAC");

    u8g2.setFont(u8g2_font_7x13B_tr);
    String show = lastDisplay;
    if (show.length() > 14) {
      show = show.substring(show.length() - 14);
    }
    u8g2.drawStr(4, 38, show.c_str());

    u8g2.setFont(u8g2_font_4x6_tr);
    const char* reNames[] = {"RE0:Kapali", "RE1:TekFaz", "RE2:Quad"};
    u8g2.drawStr(4, 52, reNames[encoderMode]);
    u8g2.drawStr(2, 63, "Cevirin!  *:Geri");
    u8g2.sendBuffer();

    unsigned long tWait = millis();
    while (millis() - tWait < 100) {
      heartbeat();
      char k = readKey();
      if (k == '*') return;
      delay(10);
    }
  }
}

void changeEncoderScreen() {
  const char* reLabels[] = {"RE0: Kapali", "RE1: Tek Faz (QEA)", "RE2: Quad (QEA+QEB)"};
  int sel = encoderMode;
  bool needRedraw = true;

  while (true) {
    if (needRedraw) {
      u8g2.clearBuffer();
      drawHeader("ENCODER MODU");
      u8g2.setFont(u8g2_font_6x10_tr);
      for (int i = 0; i < 3; i++) {
        int y = 25 + (i * 13);
        if (i == sel) {
          u8g2.drawBox(0, y - 10, 128, 12);
          u8g2.setDrawColor(0);
          u8g2.drawStr(4, y, reLabels[i]);
          u8g2.setDrawColor(1);
        } else {
          u8g2.drawStr(4, y, reLabels[i]);
        }
      }
      u8g2.setFont(u8g2_font_4x6_tr);
      u8g2.drawStr(2, 63, "2:^ 8:v #:Kyd A:Sayac *:Ipt");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == '2') {
      sel = (sel - 1 + 3) % 3;
      needRedraw = true;
    } else if (k == '8') {
      sel = (sel + 1) % 3;
      needRedraw = true;
    } else if (k == '*') {
      return;
    } else if (k == 'A') {
      encoderCounterScreen();
      needRedraw = true;
    } else if (k == '#') {
      String reCmd = "RE" + String(sel);
      drawStatus("Encoder Ayarlaniyor", reCmd.c_str());
      if (sendCC320Command(reCmd)) {
        encoderMode = sel;
        saveToCC320EEPROM();
        drawStatus("Encoder Kaydedildi!", reLabels[sel], true);
        delay(1000);
      } else {
        drawStatus("Hata!", "Encoder yazilamadi", true);
        delay(1200);
      }
      return;
    }
    delay(15);
  }
}

// Ileri bildirimler (Genel Ayarlar icinden Cihaz Ekle / Sil cagrilari icin)
int  addDeviceScreen();
void deleteDeviceScreen();
void openDevice(int idx);

//  Genel Ayarlar Ekrani (Encoder + Tetik Periyodu + Cihaz Ekle/Sil)
void generalSettingsScreen() {
  const char* reShort[3] = {"Kapali", "TekFaz", "Quad"};
  const int total = 5;
  int sel = 0;
  int top = 0;
  bool needRedraw = true;

  while (true) {
    if (needRedraw) {
      if (sel < top) top = sel;
      if (sel >= top + 3) top = sel - 2;
      if (top < 0) top = 0;

      int reIdx = (encoderMode >= 0 && encoderMode <= 2) ? encoderMode : 0;
      String rows[5];
      rows[0] = String("Encoder: ") + reShort[reIdx];
      rows[1] = String("Tetik Per: ") + shortVal(triggerPeriodStr);
      rows[2] = "Encoder Sayac";
      rows[3] = "+ Cihaz Ekle";
      rows[4] = "- Cihaz Sil";

      u8g2.clearBuffer();
      drawHeader("GENEL AYARLAR");

      u8g2.setFont(u8g2_font_6x10_tr);
      for (int i = 0; i < 3; i++) {
        int idx = top + i;
        if (idx >= total) break;
        int y = 25 + (i * 13);
        if (idx == sel) {
          u8g2.drawBox(0, y - 10, 128, 12);
          u8g2.setDrawColor(0);
          u8g2.drawStr(4, y, rows[idx].c_str());
          u8g2.setDrawColor(1);
        } else {
          u8g2.drawStr(4, y, rows[idx].c_str());
        }
      }

      u8g2.setFont(u8g2_font_4x6_tr);
      u8g2.drawStr(2, 63, "2:^ 8:v #:Sec *:Geri");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == '2') {
      sel = (sel - 1 + total) % total;
      needRedraw = true;
    } else if (k == '8') {
      sel = (sel + 1) % total;
      needRedraw = true;
    } else if (k == '*') {
      return;
    } else if (k == '#') {
      if (sel == 0) {
        changeEncoderScreen();
      } else if (sel == 1) {
        String newP = numericEntryScreen("TETIK PERIYOT", periodToMsText(triggerPeriodStr));
        if (newP.length() > 0) {
          String cmd = "RB1,0";
          if (newP.toFloat() != 0) cmd = "RB1," + newP + "ms";
          drawStatus("Kaydediliyor...", cmd.c_str());
          if (sendCC320Command(cmd)) {
            saveToCC320EEPROM();
            readGeneralSettings();
            drawStatus("Periyot Guncellendi", triggerPeriodStr);
            delay(900);
          } else {
            drawStatus("Hata!", "Periyot yazilamadi");
            delay(1200);
          }
        }
      } else if (sel == 2) {
        encoderCounterScreen();
      } else if (sel == 3) {
        int newIdx = addDeviceScreen();
        if (newIdx >= 0) {
          openDevice(newIdx); // Eklenen cihazin kanalini hemen ayarla
        }
      } else if (sel == 4) {
        deleteDeviceScreen();
      }
      needRedraw = true;
    }
    delay(15);
  }
}

//  Cikis Cihazi (Atici / Isik / Kamera) Icin OP Kanal Secimi (OP1 - OP8)
void selectOpChannelScreen(const char* devName, int& chIdx) {
  int sel = chIdx;
  int top = 0;
  bool needRedraw = true;

  while (true) {
    if (needRedraw) {
      if (sel < top) top = sel;
      if (sel >= top + 3) top = sel - 2;

      u8g2.clearBuffer();
      String header = "OP KANAL SEC";
      drawHeader(header.c_str());

      u8g2.setFont(u8g2_font_6x10_tr);
      for (int i = 0; i < 3; i++) {
        int idx = top + i;
        if (idx >= 8) break;

        int y = 25 + (i * 13);
        String dlDisp = formatValDisplay(channels[idx].delay_str, isDelayEncoder(channels[idx].mode));
        String plDisp = formatValDisplay(channels[idx].width_str, isPulseEncoder(channels[idx].mode));
        String row = "OP" + String(idx + 1) + ": " + dlDisp + "/" + plDisp;

        if (idx == sel) {
          u8g2.drawBox(0, y - 10, 128, 12);
          u8g2.setDrawColor(0);
          u8g2.drawStr(4, y, row.c_str());
          u8g2.setDrawColor(1);
        } else {
          u8g2.drawStr(4, y, row.c_str());
        }
      }

      u8g2.setFont(u8g2_font_4x6_tr);
      u8g2.drawStr(2, 63, "2:^ 8:v #:Sec *:Iptal");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == '2') {
      sel = (sel - 1 + 8) % 8;
      needRedraw = true;
    } else if (k == '8') {
      sel = (sel + 1) % 8;
      needRedraw = true;
    } else if (k == '*') {
      return;
    } else if (k == '#') {
      chIdx = sel;
      saveConfig();
      refreshChannel(chIdx + 1);
      return;
    }
    delay(15);
  }
}

//  Kanal Zaman / Encoder Modu Secim Ekrani (MD=2, 4, 5, 3)
void changePulseModeScreen(int chIdx) {
  const int modeVals[4] = { 2, 4, 5, 3 };
  const char* modeLabels[4] = {
    "Zaman (TT: ms/ms)",
    "Enc+ms (ET: p/ms)",
    "Enc+Enc (EE: p/p)",
    "ms+Enc (TE: ms/p)"
  };

  int sel = 0;
  for (int i = 0; i < 4; i++) {
    if (modeVals[i] == channels[chIdx].mode) { sel = i; break; }
  }
  int top = 0;
  bool needRedraw = true;

  while (true) {
    if (needRedraw) {
      if (sel < top) top = sel;
      if (sel >= top + 3) top = sel - 2;

      u8g2.clearBuffer();
      String header = "MOD SEC (OP" + String(chIdx + 1) + ")";
      drawHeader(header.c_str());

      u8g2.setFont(u8g2_font_6x10_tr);
      for (int i = 0; i < 3; i++) {
        int idx = top + i;
        if (idx >= 4) break;
        int y = 25 + (i * 13);
        if (idx == sel) {
          u8g2.drawBox(0, y - 10, 128, 12);
          u8g2.setDrawColor(0);
          u8g2.drawStr(4, y, modeLabels[idx]);
          u8g2.setDrawColor(1);
        } else {
          u8g2.drawStr(4, y, modeLabels[idx]);
        }
      }

      u8g2.setFont(u8g2_font_4x6_tr);
      u8g2.drawStr(2, 63, "2:^ 8:v #:Kaydet *:Iptal");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == '2') {
      sel = (sel - 1 + 4) % 4;
      needRedraw = true;
    } else if (k == '8') {
      sel = (sel + 1) % 4;
      needRedraw = true;
    } else if (k == '*') {
      return;
    } else if (k == '#') {
      int newMode = modeVals[sel];
      if (newMode != 2 && encoderMode == 0) {
        drawStatus("Once Genel Ayardan", "Encoder Acin!", true);
        delay(1500);
        needRedraw = true;
        continue;
      }
      int chNum = chIdx + 1;
      drawStatus("Mod Kaydediliyor", modeLabels[sel]);
      String rsCmd = "RS" + String(chNum) + "," +
                     String(newMode) + "," +
                     String(channels[chIdx].trigger) + "," +
                     String(channels[chIdx].gate) + "," +
                     String(channels[chIdx].flags);
      if (sendCC320Command(rsCmd)) {
        saveToCC320EEPROM();
        refreshChannel(chNum);
        drawStatus("Mod Guncellendi!", getShortPulseModeName(channels[chIdx].mode));
        delay(800);
      } else {
        drawStatus("Hata!", "Mod yazilamadi");
        delay(1200);
      }
      return;
    }
    delay(15);
  }
}

//  Ortak Cikis Cihazi Ekrani: ATICI / ISIK / KAMERA
void outputDeviceScreen(const char* devName, int& chIdx) {
  const int total = 5; // 0: Kanal, 1: Gecikme, 2: Puls, 3: Mod, 4: Test Et
  int sel = 0;
  int top = 0;
  bool needRedraw = true;

  while (true) {
    int mode = channels[chIdx].mode;
    bool dlEnc = isDelayEncoder(mode);
    bool plEnc = isPulseEncoder(mode);

    if (needRedraw) {
      if (sel < top) top = sel;
      if (sel >= top + 3) top = sel - 2;

      String rows[5];
      rows[0] = "Kanal: OP" + String(chIdx + 1);
      rows[1] = "Gecikme: " + formatValDisplay(channels[chIdx].delay_str, dlEnc);
      rows[2] = "Puls: " + formatValDisplay(channels[chIdx].width_str, plEnc);
      rows[3] = String("Mod: ") + getShortPulseModeName(mode);
      rows[4] = "Test Et";

      u8g2.clearBuffer();
      String header = String(devName) + " OP" + String(chIdx + 1);
      drawHeader(header.c_str());

      u8g2.setFont(u8g2_font_6x10_tr);
      for (int i = 0; i < 3; i++) {
        int idx = top + i;
        if (idx >= total) break;

        int y = 25 + (i * 13);
        if (idx == sel) {
          u8g2.drawBox(0, y - 10, 128, 12);
          u8g2.setDrawColor(0);
          u8g2.drawStr(4, y, rows[idx].c_str());
          u8g2.setDrawColor(1);
        } else {
          u8g2.drawStr(4, y, rows[idx].c_str());
        }
      }

      u8g2.setFont(u8g2_font_4x6_tr);
      u8g2.drawStr(2, 63, "2:^ 8:v #:Sec 0:Test *:Geri");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == '2') {
      sel = (sel - 1 + total) % total;
      needRedraw = true;
    } else if (k == '8') {
      sel = (sel + 1) % total;
      needRedraw = true;
    } else if (k == '*') {
      return;
    } else if (k == '0' || (k == '#' && sel == 4)) {
      int chNum = chIdx + 1;
      int trig = channels[chIdx].trigger;
      drawStatus("TEST TETIGI!", ("OP" + String(chNum) + " Tetik...").c_str());

      if (trig <= 8) {
        sendCC320Command("MP" + String(trig));
      } else {
        sendCC320Command("RV" + String(chNum) + ",1");
        delay(20);
        sendCC320Command("RV" + String(chNum) + ",0");
      }
      drawStatus("TEST TETIGI!", "Gonderildi! [OK]");
      delay(700);
      needRedraw = true;
    } else if (k == '#') {
      int chNum = chIdx + 1;
      if (sel == 0) {
        selectOpChannelScreen(devName, chIdx);
      } else if (sel == 1) {
        String newDL;
        if (dlEnc) {
          newDL = numericEntryScreen("GECIKME (p):", plainIntText(channels[chIdx].delay_str), "p", false);
        } else {
          newDL = numericEntryScreen("GECIKME (ms):", periodToMsText(channels[chIdx].delay_str), "ms", true);
        }
        if (newDL.length() > 0) {
          String dlArg = dlEnc ? newDL : (newDL + "ms");
          String plArg = formatParamForRT(channels[chIdx].width_str, plEnc);
          drawStatus("Kaydediliyor...", (dlEnc ? (newDL + " pals") : (newDL + "ms")).c_str());
          String rtCmd = "RT" + String(chNum) + "," + plArg + "," + dlArg;
          if (sendCC320Command(rtCmd)) {
            saveToCC320EEPROM();
            refreshChannel(chNum);
            drawStatus("Gecikme Guncellendi!", formatValDisplay(channels[chIdx].delay_str, dlEnc).c_str());
            delay(800);
          } else {
            drawStatus("Hata!", "Gecikme yazilamadi");
            delay(1200);
          }
        }
      } else if (sel == 2) {
        String newPL;
        if (plEnc) {
          newPL = numericEntryScreen("PULS (pals):", plainIntText(channels[chIdx].width_str), "p", false);
        } else {
          newPL = numericEntryScreen("PULS (ms):", periodToMsText(channels[chIdx].width_str), "ms", true);
        }
        if (newPL.length() > 0) {
          String plArg = plEnc ? newPL : (newPL + "ms");
          String dlArg = formatParamForRT(channels[chIdx].delay_str, dlEnc);
          drawStatus("Kaydediliyor...", (plEnc ? (newPL + " pals") : (newPL + "ms")).c_str());
          String rtCmd = "RT" + String(chNum) + "," + plArg + "," + dlArg;
          if (sendCC320Command(rtCmd)) {
            saveToCC320EEPROM();
            refreshChannel(chNum);
            drawStatus("Puls Guncellendi!", formatValDisplay(channels[chIdx].width_str, plEnc).c_str());
            delay(800);
          } else {
            drawStatus("Hata!", "Puls yazilamadi");
            delay(1200);
          }
        }
      } else if (sel == 3) {
        changePulseModeScreen(chIdx);
      }
      needRedraw = true;
    }
    delay(15);
  }
}

//  Tetik Sensoru Giris Okuma (RIi -> VL0 / VL1)
int readInputState(int ipNum) {
  clearPendingHeartbeat();
  while (cc320Client.available()) cc320Client.read();
  cc320Client.print("RI" + String(ipNum) + "\r");
  String resp = readCC320Response(150);

  if (resp.length() == 0 || resp.indexOf("Err") != -1) {
    resp = getWebCommandOutput(cc320_ip, "ri" + String(ipNum));
  }
  resp.replace(">", "");
  resp.replace("\r", "");
  resp.replace("\n", "");
  resp.trim();

  int vlIdx = resp.indexOf("VL");
  if (vlIdx != -1) {
    String val = resp.substring(vlIdx + 2);
    val.trim();
    if (val.startsWith("1")) return 1;
    if (val.startsWith("0")) return 0;
  }
  return -1;
}

//  Tetik Sensoru IP Girisi Secimi (IP1 - IP8)
void selectIpInputScreen(int& ipNum) {
  int sel = ipNum - 1;
  int top = 0;
  bool needRedraw = true;

  while (true) {
    if (needRedraw) {
      if (sel < top) top = sel;
      if (sel >= top + 3) top = sel - 2;

      u8g2.clearBuffer();
      drawHeader("GIRIS SEC IP");

      u8g2.setFont(u8g2_font_6x10_tr);
      for (int i = 0; i < 3; i++) {
        int idx = top + i;
        if (idx >= 8) break;

        int y = 25 + (i * 13);
        String row = "IP" + String(idx + 1) + " (Sensor " + String(idx + 1) + ")";

        if (idx == sel) {
          u8g2.drawBox(0, y - 10, 128, 12);
          u8g2.setDrawColor(0);
          u8g2.drawStr(4, y, row.c_str());
          u8g2.setDrawColor(1);
        } else {
          u8g2.drawStr(4, y, row.c_str());
        }
      }

      u8g2.setFont(u8g2_font_4x6_tr);
      u8g2.drawStr(2, 63, "2:^ 8:v #:Sec *:Iptal");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == '2') {
      sel = (sel - 1 + 8) % 8;
      needRedraw = true;
    } else if (k == '8') {
      sel = (sel + 1) % 8;
      needRedraw = true;
    } else if (k == '*') {
      return;
    } else if (k == '#') {
      ipNum = sel + 1;
      saveConfig();
      return;
    }
    delay(15);
  }
}

//  Tetik Sensoru Canli Durum Ekrani (RIi)
void sensorLiveScreen(int ipNum) {
  int prevState = 0;
  int failCount = 0;
  unsigned long triggerCount = 0;

  while (true) {
    heartbeat();

    int st = readInputState(ipNum);
    if (st == 1 && prevState == 0) {
      triggerCount++;
    }
    if (st == 0 || st == 1) {
      prevState = st;
      failCount = 0;
      cc320Connected = true;
    } else {
      failCount++;
      if (failCount >= 3 || WiFi.status() != WL_CONNECTED) {
        cc320Connected = false;
      }
    }

    u8g2.clearBuffer();
    String header = "IP" + String(ipNum) + " CANLI";
    drawHeader(header.c_str());

    // Canli durum kutusu
    u8g2.setFont(u8g2_font_7x13B_tr);
    if (st == 1) {
      u8g2.drawBox(14, 18, 100, 18);
      u8g2.setDrawColor(0);
      u8g2.drawStr(28, 32, "AKTIF (1)");
      u8g2.setDrawColor(1);
    } else if (st == 0) {
      u8g2.drawFrame(14, 18, 100, 18);
      u8g2.drawStr(28, 32, "PASIF (0)");
    } else {
      u8g2.drawFrame(14, 18, 100, 18);
      u8g2.drawStr(22, 32, "OKUNAMADI");
    }

    u8g2.setFont(u8g2_font_6x10_tr);
    String cntStr = "Tetik Sayisi: " + String(triggerCount);
    u8g2.drawStr(4, 50, cntStr.c_str());

    u8g2.setFont(u8g2_font_4x6_tr);
    u8g2.drawStr(2, 63, "A:Sifirla  0:Test  *:Geri");
    u8g2.sendBuffer();

    unsigned long t = millis();
    while (millis() - t < 120) {
      char k = readKey();
      if (k == '*') return;
      if (k == 'A') {
        triggerCount = 0;
        break;
      }
      if (k == '0') {
        sendCC320Command("MP" + String(ipNum));
        triggerCount++;
        break;
      }
      delay(10);
    }
  }
}

//  Tetik Sensoru Ekrani (IP1 - IP8)
void tetikSensorScreen(const char* devName, int& ipNum) {
  const int total = 3; // 0: Giris, 1: Canli Durum, 2: Test Tetigi
  int sel = 0;
  bool needRedraw = true;

  while (true) {
    if (needRedraw) {
      String rows[3];
      rows[0] = "Giris: IP" + String(ipNum);
      rows[1] = "Canli Durum";
      rows[2] = "Test Tetigi";

      u8g2.clearBuffer();
      String header = String(devName) + " IP" + String(ipNum);
      drawHeader(header.c_str());

      u8g2.setFont(u8g2_font_6x10_tr);
      for (int i = 0; i < total; i++) {
        int y = 25 + (i * 13);
        if (i == sel) {
          u8g2.drawBox(0, y - 10, 128, 12);
          u8g2.setDrawColor(0);
          u8g2.drawStr(4, y, rows[i].c_str());
          u8g2.setDrawColor(1);
        } else {
          u8g2.drawStr(4, y, rows[i].c_str());
        }
      }

      u8g2.setFont(u8g2_font_4x6_tr);
      u8g2.drawStr(2, 63, "2:^ 8:v #:Sec 0:Test *:Geri");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == '2') {
      sel = (sel - 1 + total) % total;
      needRedraw = true;
    } else if (k == '8') {
      sel = (sel + 1) % total;
      needRedraw = true;
    } else if (k == '*') {
      return;
    } else if (k == '0' || (k == '#' && sel == 2)) {
      drawStatus("SENSOR TEST!", ("IP" + String(ipNum) + " Tetik...").c_str());
      if (sendCC320Command("MP" + String(ipNum))) {
        drawStatus("SENSOR TEST!", ("IP" + String(ipNum) + " Atildi! [OK]").c_str());
      } else {
        drawStatus("Hata!", "Tetik gonderilemedi");
      }
      delay(700);
      needRedraw = true;
    } else if (k == '#') {
      if (sel == 0) {
        selectIpInputScreen(ipNum);
      } else if (sel == 1) {
        sensorLiveScreen(ipNum);
      }
      needRedraw = true;
    }
    delay(15);
  }
}

//  Cihaz Ekle Ekrani: tur sec, otomatik numaralandir (ATICI, ATICI 2 ...)
// Donus: eklenen cihazin indeksi, iptal veya hata ise -1
int addDeviceScreen() {
  const char* typeLabels[4] = {"ATICI", "ISIK", "KAMERA", "TETIK SENSORU"};
  int sel = 0;
  int top = 0;
  bool needRedraw = true;

  while (true) {
    if (needRedraw) {
      if (sel < top) top = sel;
      if (sel >= top + 3) top = sel - 2;

      u8g2.clearBuffer();
      drawHeader("CIHAZ EKLE");

      u8g2.setFont(u8g2_font_6x10_tr);
      for (int i = 0; i < 3; i++) {
        int idx = top + i;
        if (idx >= 4) break;
        int y = 25 + (i * 13);
        if (idx == sel) {
          u8g2.drawBox(0, y - 10, 128, 12);
          u8g2.setDrawColor(0);
          u8g2.drawStr(4, y, typeLabels[idx]);
          u8g2.setDrawColor(1);
        } else {
          u8g2.drawStr(4, y, typeLabels[idx]);
        }
      }

      u8g2.setFont(u8g2_font_4x6_tr);
      u8g2.drawStr(2, 63, "2:^ 8:v #:Ekle *:Iptal");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == '2') {
      sel = (sel - 1 + 4) % 4;
      needRedraw = true;
    } else if (k == '8') {
      sel = (sel + 1) % 4;
      needRedraw = true;
    } else if (k == '*') {
      return -1;
    } else if (k == '#') {
      if (deviceCount >= MAX_DEVICES) {
        drawStatus("Liste Dolu!", ("En fazla " + String(MAX_DEVICES) + " cihaz").c_str(), true);
        delay(1500);
        needRedraw = true;
        continue;
      }
      int idx = deviceCount;
      devices[idx].type = sel;
      devices[idx].num  = nextDeviceNum(sel);
      devices[idx].ch   = suggestChannel(sel);
      deviceCount++;
      saveConfig();
      if (sel != DEV_SENSOR) refreshChannel(devices[idx].ch + 1);

      drawStatus((deviceName(idx) + " Eklendi").c_str(), "Kanali secin...");
      delay(900);
      return idx;
    }
    delay(15);
  }
}

//  Silme Onay Ekrani
bool confirmScreen(const String& line1) {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_ncenB08_tr);
  u8g2.drawFrame(0, 0, 128, 64);
  u8g2.drawStr(8, 20, line1.c_str());
  u8g2.drawStr(8, 36, "silinsin mi?");
  u8g2.setFont(u8g2_font_4x6_tr);
  u8g2.drawStr(8, 56, "#:Evet   *:Hayir");
  u8g2.sendBuffer();

  while (true) {
    heartbeat();
    char k = readKey();
    if (k == '#') return true;
    if (k == '*') return false;
    delay(15);
  }
}

//  Cihaz Sil Ekrani: mevcut cihazlar listelenir, secilen silinir
void deleteDeviceScreen() {
  int sel = 0;
  int top = 0;
  bool needRedraw = true;

  while (true) {
    if (deviceCount == 0) {
      drawStatus("Silinecek cihaz", "yok!", true);
      delay(1200);
      return;
    }
    if (sel >= deviceCount) sel = deviceCount - 1;

    if (needRedraw) {
      if (sel < top) top = sel;
      if (sel >= top + 3) top = sel - 2;
      if (top < 0) top = 0;

      u8g2.clearBuffer();
      drawHeader("CIHAZ SIL");

      u8g2.setFont(u8g2_font_6x10_tr);
      for (int i = 0; i < 3; i++) {
        int idx = top + i;
        if (idx >= deviceCount) break;
        int y = 25 + (i * 13);
        String row = deviceRowText(idx);
        if (idx == sel) {
          u8g2.drawBox(0, y - 10, 128, 12);
          u8g2.setDrawColor(0);
          u8g2.drawStr(4, y, row.c_str());
          u8g2.setDrawColor(1);
        } else {
          u8g2.drawStr(4, y, row.c_str());
        }
      }

      u8g2.setFont(u8g2_font_4x6_tr);
      u8g2.drawStr(2, 63, "2:^ 8:v #:Sil *:Geri");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == '2') {
      sel = (sel - 1 + deviceCount) % deviceCount;
      needRedraw = true;
    } else if (k == '8') {
      sel = (sel + 1) % deviceCount;
      needRedraw = true;
    } else if (k == '*') {
      return;
    } else if (k == '#') {
      String name = deviceName(sel);
      if (confirmScreen(name)) {
        for (int i = sel; i < deviceCount - 1; i++) devices[i] = devices[i + 1];
        deviceCount--;
        saveConfig();
        drawStatus(name.c_str(), "Silindi!");
        delay(800);
      }
      needRedraw = true;
    }
    delay(15);
  }
}

//  Cihaz Ekranini Ac (cikislar: outputDeviceScreen, sensor: tetikSensorScreen)
void openDevice(int idx) {
  if (idx < 0 || idx >= deviceCount) return;
  String name = deviceName(idx);
  if (devices[idx].type == DEV_SENSOR) tetikSensorScreen(name.c_str(), devices[idx].ch);
  else                                 outputDeviceScreen(name.c_str(), devices[idx].ch);
}

//  2. EKRAN: Ana Kontrol Menusu (Genel Ayarlar + Cihazlar)
void mainTabsScreen() {
  const int fixedRows = 1;   // 0: GENEL AYARLAR, 1+: Cihazlar
  int sel = 0;
  int top = 0;
  bool needRedraw = true;

  while (true) {
    int total = fixedRows + deviceCount;
    if (sel >= total) sel = total - 1;

    if (needRedraw) {
      if (sel < top) top = sel;
      if (sel >= top + 3) top = sel - 2;
      if (top < 0) top = 0;

      u8g2.clearBuffer();
      drawHeader("KONTROL MENU");

      u8g2.setFont(u8g2_font_6x10_tr);
      for (int i = 0; i < 3; i++) {
        int idx = top + i;
        if (idx >= total) break;

        String row = (idx == 0) ? String("GENEL AYARLAR") : deviceRowText(idx - fixedRows);

        int y = 25 + (i * 13);
        if (idx == sel) {
          u8g2.drawBox(0, y - 10, 128, 12);
          u8g2.setDrawColor(0);
          u8g2.drawStr(4, y, row.c_str());
          u8g2.setDrawColor(1);
        } else {
          u8g2.drawStr(4, y, row.c_str());
        }
      }

      u8g2.setFont(u8g2_font_4x6_tr);
      u8g2.drawStr(2, 63, "2:^ 8:v #:Sec *:Geri");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == '2') {
      sel = (sel - 1 + total) % total;
      needRedraw = true;
    } else if (k == '8') {
      sel = (sel + 1) % total;
      needRedraw = true;
    } else if (k == '#') {
      if (sel == 0) {
        generalSettingsScreen();
      } else {
        openDevice(sel - fixedRows);
      }
      needRedraw = true;
    } else if (k == '*') {
      return;
    }
    delay(15);
  }
}

//  1. EKRAN: Cihaz Bilgi Ekrani 
void deviceInfoScreen() {
  fetchCC320Data();
  bool needRedraw = true;

  while (true) {
    if (needRedraw) {
      u8g2.clearBuffer();
      drawHeader("CC320 BILGI", 12);

      u8g2.setFont(u8g2_font_6x10_tr);
      String snLine = "Seri No: " + String(cc320_serial);
      u8g2.drawStr(2, 23, snLine.c_str());

      String hwLine = "Donanim: " + String(cc320_hw);
      u8g2.drawStr(2, 33, hwLine.c_str());

      String swLine = "Yazilim: " + String(cc320_sw);
      u8g2.drawStr(2, 43, swLine.c_str());

      String ipLine = "IP: " + String(cc320_ip);
      u8g2.drawStr(2, 53, ipLine.c_str());

      u8g2.setFont(u8g2_font_4x6_tr);
      u8g2.drawStr(2, 63, "#:Menu  *:Geri");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == '#') {
      mainTabsScreen();
      needRedraw = true;
    } else if (k == '*') {
      return;
    }
    delay(15);
  }
}

//  CC320 Baglan 
bool tryConnectCC320(const char* ip) {
  strlcpy(cc320_ip, ip, sizeof(cc320_ip));
  drawStatus("CC320 Baglaniyor", cc320_ip);
  Serial.print("CC320 deneniyor: "); Serial.println(cc320_ip);

  if (cc320Client.connect(cc320_ip, CC320_PORT)) {
    cc320Connected   = true;
    waitingHeartbeat = false;
    lastHeartbeat    = millis();
    addToHistory(cc320_ip);
    saveConfig();
    return true;
  }
  cc320Connected = false;
  return false;
}

//  IP Giris Ekrani 
void drawIPEntry(const String& ip) {
  u8g2.clearBuffer();
  drawHeader("IP GIRINIZ:", 15);

  u8g2.setFont(u8g2_font_7x13B_tr);
  String display = ip + "_";
  u8g2.drawStr(4, 38, display.c_str());

  u8g2.setFont(u8g2_font_4x6_tr);
  u8g2.drawStr(2, 54, "A:Nokta  *:Sil  #:Tamam");
  u8g2.sendBuffer();
}

String ipEntryScreen() {
  String ip = "";
  drawIPEntry(ip);

  while (true) {
    updateStatusCorner();
    char k = readKey();
    if (k == 0) { delay(15); continue; }

    if (k >= '0' && k <= '9') {
      if (ip.length() < 15) {
        ip += k;
        drawIPEntry(ip);
      }
    } else if (k == 'A') {
      if (ip.length() > 0 && ip.charAt(ip.length() - 1) != '.' && ip.length() < 15) {
        ip += '.';
        drawIPEntry(ip);
      }
    } else if (k == '*') {
      if (ip.length() > 0) {
        ip = ip.substring(0, ip.length() - 1);
        drawIPEntry(ip);
      } else {
        return "";
      }
    } else if (k == '#') {
      if (ip.length() >= 7) return ip;
    }
  }
}

//  IP Secim Ekrani (Liste) 
void drawIPSelectMenu(const char* list[], int count, int sel) {
  u8g2.clearBuffer();
  drawHeader("IP SECIMI");

  u8g2.setFont(u8g2_font_6x10_tr);
  for (int i = 0; i < count; i++) {
    int y = 24 + i * 13;
    if (i == sel) {
      u8g2.drawBox(0, y - 10, 128, 12);
      u8g2.setDrawColor(0);
      u8g2.drawStr(4, y, list[i]);
      u8g2.setDrawColor(1);
    } else {
      u8g2.drawStr(4, y, list[i]);
    }
  }
  u8g2.sendBuffer();
}

void startIPSelectScreen() {
  const char* ipList[4];
  int ipCount = 0;
  for (int i = 0; i < 3; i++) {
    if (strlen(ip_history[i]) > 0) ipList[ipCount++] = ip_history[i];
  }
  ipList[ipCount++] = "Yeni IP Gir";

  int sel = 0;
  drawIPSelectMenu(ipList, ipCount, sel);

  while (true) {
    updateStatusCorner();
    char k = readKey();
    if (k == 0) { delay(15); continue; }

    if (k == '2') {
      sel = (sel - 1 + ipCount) % ipCount;
      drawIPSelectMenu(ipList, ipCount, sel);
    } else if (k == '8') {
      sel = (sel + 1) % ipCount;
      drawIPSelectMenu(ipList, ipCount, sel);
    } else if (k == '*') {
      return;
    } else if (k == '#') {
      String chosenIP;
      if (sel == ipCount - 1) {
        chosenIP = ipEntryScreen();
        if (chosenIP.length() == 0) {
          ipCount = 0;
          for (int i = 0; i < 3; i++) {
            if (strlen(ip_history[i]) > 0) ipList[ipCount++] = ip_history[i];
          }
          ipList[ipCount++] = "Yeni IP Gir";
          sel = 0;
          drawIPSelectMenu(ipList, ipCount, sel);
          continue;
        }
      } else {
        chosenIP = String(ipList[sel]);
      }

      if (tryConnectCC320(chosenIP.c_str())) {
        deviceInfoScreen();
        return;
      } else {
        drawStatus("GARDASOFT", "Bulunamadi!", true);
        waitForBack();
        ipCount = 0;
        for (int i = 0; i < 3; i++) {
          if (strlen(ip_history[i]) > 0) ipList[ipCount++] = ip_history[i];
        }
        ipList[ipCount++] = "Yeni IP Gir";
        sel = 0;
        drawIPSelectMenu(ipList, ipCount, sel);
      }
    }
  }
}

//  Ana Menu 
const char* menuItems[] = {
  "CC320 Baglan",
  "WiFi Sifirla"
};
const int menuCount = 2;
int selectedItem = 0;

void drawMenu() {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_7x13B_tr);
  u8g2.drawStr(18, 11, "GARDASOFT");
  u8g2.drawHLine(0, 13, 128);
  u8g2.setFont(u8g2_font_6x10_tr);
  for (int i = 0; i < menuCount; i++) {
    int y = 30 + (i * 16);
    if (i == selectedItem) {
      u8g2.drawStr(2, y, ">");
      u8g2.drawBox(10, y - 10, 117, 12);
      u8g2.setDrawColor(0);
      u8g2.drawStr(12, y, menuItems[i]);
      u8g2.setDrawColor(1);
    } else {
      u8g2.drawStr(12, y, menuItems[i]);
    }
  }
  u8g2.setFont(u8g2_font_4x6_tr);
  u8g2.drawStr(2, 63, "2:Yukari  8:Asagi  #:Sec");
  u8g2.sendBuffer();
}

//  Menu Aksiyonlari 
void menuAction(int item) {
  switch (item) {

    //  0: CC320 Baglan 
    case 0: {
      startIPSelectScreen();
      break;
    }

    //  1: WiFi Sifirla 
    case 1: {
      drawStatus("WiFi Siliniyor", "...");
      delay(600);
      cc320Client.stop();
      cc320Connected = false;

      WiFiManager wm;
      wm.resetSettings();
      WiFi.disconnect(false);
      delay(300);

      drawStatus("WiFi Unutuldu!", "Yeniden basliyor...");
      delay(1500);
      ESP.restart();
      break;
    }
  }
}

//  Setup 
void setup() {
  Serial.begin(115200);
  Wire.begin(4, 5); // SDA=D2(GPIO4), SCL=D1(GPIO5)
  u8g2.begin();

  LittleFS.begin();
  loadConfig();

  //  Hosgeldiniz Ekrani 
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_10x20_tr);
  u8g2.drawStr(10, 28, "GARDASOFT");
  u8g2.setFont(u8g2_font_6x10_tr);
  u8g2.drawStr(22, 48, "Hos Geldiniz!");
  u8g2.sendBuffer();
  delay(1200);

  WiFi.persistent(true);

  drawStatus("WiFi Baglaniyor", "Kayitli ag...");

  WiFiManager wm;
  wm.setDebugOutput(true);
  wm.setConnectTimeout(60);
  wm.setConnectRetries(2);
  wm.setAPCallback([](WiFiManager* mgr) {
    u8g2.clearBuffer();
    u8g2.setFont(u8g2_font_7x13B_tr);
    u8g2.drawStr(8, 14, "GARDASOFT_AP");
    u8g2.drawHLine(0, 16, 128);
    u8g2.setFont(u8g2_font_6x10_tr);
    u8g2.drawStr(10, 30, "IP: 192.168.4.1");
    u8g2.drawStr(10, 42, "Ag secin, baglanin");
    u8g2.sendBuffer();
    Serial.println("[WiFiManager] Portal acildi: GARDASOFT_AP");
  });
  wm.setSaveConfigCallback([]() {
    Serial.println("[WiFiManager] Yeni ag kaydedildi.");
    drawStatus("Kaydedildi!", "Baglaniyor...");
  });

  bool wmOK = wm.autoConnect("GARDASOFT_AP");

  if (wmOK) {
    Serial.print("[WiFi] Baglandi! IP: "); Serial.println(WiFi.localIP());
    drawStatus("WiFi Baglandi!", WiFi.localIP().toString().c_str());
    delay(800);
    // Direkt CC320 ekranina gec
    startIPSelectScreen();
  } else {
    // autoConnect hic donmemeli ama garanti icin
    Serial.println("[WiFi] HATA: Baglanti kurulamadi!");
    drawStatus("WiFi Hatasi!", "Menuye donuluyor", true);
    delay(1500);
  }

  drawMenu();
}

//  Loop 
void loop() {
  heartbeat();

  char key = readKey();
  if (key == '2') {
    selectedItem = (selectedItem - 1 + menuCount) % menuCount;
    drawMenu();
  } else if (key == '8') {
    selectedItem = (selectedItem + 1) % menuCount;
    drawMenu();
  } else if (key == '#') {
    menuAction(selectedItem);
    drawMenu();
  }
}

