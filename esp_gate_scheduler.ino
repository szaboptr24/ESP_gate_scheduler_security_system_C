#include <WiFi.h>
#include <WebServer.h>
#include <ArduinoJson.h>

#include <LiquidCrystal_I2C.h>
#include <ESP32Servo.h>
#include <Keypad.h>
#include <WiFiUdp.h>
#include <NTPClient.h>

#include <SPI.h>
#include <MFRC522.h>

// ---------------- LCD (I2C) ----------------
LiquidCrystal_I2C lcd(0x27, 16, 2);

// ---------------- SERVO ----------------
Servo gateServo;
const int servoPin = 14;

// ---------------- WIFI ----------------
const char* ssid = "schneider";
const char* wifiPassword = "topgobe2024";

// ---------------- TIME (NTP) ----------------
WiFiUDP ntpUDP;
NTPClient timeClient(ntpUDP, "pool.ntp.org", 7200, 30 * 1000); // UTC+2

// ---------------- HTTP SERVER ----------------
WebServer server(80);

// ---------------- KEYPAD ----------------
const byte ROWS = 4;
const byte COLS = 4;

char keys[ROWS][COLS] = {
  {'1','2','3','A'},
  {'4','5','6','B'},
  {'7','8','9','C'},
  {'*','0','#','D'}
};

// KEEP your original keypad wiring (GPIO18 stays here)
byte colPins[COLS] = {32, 33, 25, 26};
byte rowPins[ROWS] = {27, 16, 17, 18};

Keypad keypad = Keypad(makeKeymap(keys), rowPins, colPins, ROWS, COLS);

// ---------------- RFID RC522 (custom SPI pins, NOT using GPIO18) ----------------
// SCK=13, MISO=19, MOSI=23, SS=5, RST=4
static const int RFID_SCK  = 13;
static const int RFID_MISO = 19;
static const int RFID_MOSI = 23;
static const int RFID_SS   = 5;
static const int RFID_RST  = 4;

MFRC522 mfrc522(RFID_SS, RFID_RST);

// ---------------- SCHEDULE (30 x 2-minute slots repeating each hour) ----------------
struct Slot {
  String name;  // display
  String code;  // 6 digits (or empty)
  String uid;   // optional (uppercase hex, no spaces)
};

Slot slots[30];
bool scheduleLoaded = false;

// ---------------- ENTERED CODE ----------------
String entered = "";

// ---------------- LCD UI ----------------
unsigned long lastHeaderMs = 0;

// ---------------- Helpers ----------------
static String jsonStringOrEmpty(JsonVariant v) {
  if (v.isNull()) return "";
  if (v.is<const char*>()) return String((const char*)v);
  if (v.is<String>()) return v.as<String>();
  return "";
}

static bool codeIsValidOrEmpty(const String& code) {
  if (code.length() == 0) return true;
  if (code.length() != 6) return false;
  for (int i = 0; i < 6; i++) {
    if (code[i] < '0' || code[i] > '9') return false;
  }
  return true;
}

static bool isHexString(const String& s) {
  // allow empty
  if (s.length() == 0) return true;
  for (int i = 0; i < (int)s.length(); i++) {
    char c = s[i];
    bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F');
    if (!ok) return false;
  }
  return true;
}

void clearSlots() {
  for (int i = 0; i < 30; i++) {
    slots[i].name = "";
    slots[i].code = "";
    slots[i].uid  = "";
  }
  scheduleLoaded = false;
}

int currentSlotIndex() {
  int m = timeClient.getMinutes(); // 0..59
  return m / 2;                    // 0..29
}

Slot currentSlot() {
  return slots[currentSlotIndex()];
}

bool slotHasReservation(const Slot& s) {
  return (s.name.length() > 0 && s.code.length() == 6);
}

String currentDisplayName() {
  if (!scheduleLoaded) return "NO SCHED";
  Slot s = currentSlot();
  if (slotHasReservation(s)) return s.name;
  return "FREE";
}

// ---------------- Keep server responsive during waits ----------------
void delayWithServer(unsigned long ms) {
  unsigned long start = millis();
  while (millis() - start < ms) {
    server.handleClient();
    timeClient.update();
    delay(1);
  }
}

// ---------------- LCD Drawing ----------------
void drawHeaderTimeUser() {
  String t = timeClient.getFormattedTime(); // HH:MM:SS
  String name = currentDisplayName();
  String line = t + " " + name;
  if (line.length() > 16) line = line.substring(0, 16);
  while (line.length() < 16) line += " ";
  lcd.setCursor(0, 0);
  lcd.print(line);
}

void drawStars() {
  lcd.setCursor(6, 1);
  for (int i = 0; i < 6; i++) {
    lcd.print(i < (int)entered.length() ? '*' : ' ');
  }
}

void showPrompt() {
  entered = "";
  lcd.clear();
  drawHeaderTimeUser();
  lcd.setCursor(0, 1);
  lcd.print("Code: ");
  lcd.print("      ");
}

// ---------------- Gate Actions ----------------
void openGate() {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("ACCESS GRANTED");
  gateServo.write(90);
  delayWithServer(1500);
  gateServo.write(0);
}

void denyGate() {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("ACCESS DENIED");
  delayWithServer(1500);
}

void afterDecision() {
  delayWithServer(700);
  showPrompt();
}

// ---------------- Code Evaluation ----------------
void evaluateIfComplete() {
  if (entered.length() == 6) {
    if (!scheduleLoaded) {
      denyGate();
      afterDecision();
      return;
    }

    Slot s = currentSlot();
    if (slotHasReservation(s) && entered == s.code) {
      openGate();
    } else {
      denyGate();
    }
    afterDecision();
  }
}

void acceptChar(char ch, const char* src) {
  if (ch == '\n' || ch == '\r') return;
  if (ch == ' ' || ch == '\t') return;

  // digits only
  if (ch < '0' || ch > '9') return;

  if (entered.length() < 6) {
    entered += ch;
    drawStars();

    Serial.print(src);
    Serial.print(" got: ");
    Serial.println(ch);

    evaluateIfComplete();
  }
}

// ---------------- RFID helpers ----------------
String uidToString(const MFRC522::Uid& uid) {
  String out = "";
  for (byte i = 0; i < uid.size; i++) {
    if (uid.uidByte[i] < 0x10) out += "0";
    out += String(uid.uidByte[i], HEX);
  }
  out.toUpperCase();
  return out;
}

void handleRFID() {
  if (!mfrc522.PICC_IsNewCardPresent()) return;
  if (!mfrc522.PICC_ReadCardSerial()) return;

  String uidStr = uidToString(mfrc522.uid);
  Serial.print("RFID UID: ");
  Serial.println(uidStr);

  mfrc522.PICC_HaltA();
  mfrc522.PCD_StopCrypto1();

  if (!scheduleLoaded) {
    denyGate();
    afterDecision();
    return;
  }

  Slot s = currentSlot();
  // RFID grants only if slot has reservation AND slot uid is set AND matches
  if (slotHasReservation(s) && s.uid.length() > 0 && uidStr == s.uid) {
    openGate();
  } else {
    denyGate();
  }
  afterDecision();
}

// ---------------- JSON API ----------------
void handleGetSchedule() {
  StaticJsonDocument<4096> doc;
  JsonArray arr = doc.createNestedArray("slots");
  for (int i = 0; i < 30; i++) {
    JsonObject o = arr.createNestedObject();
    o["name"] = slots[i].name;
    o["code"] = slots[i].code;
    o["uid"]  = slots[i].uid;
  }
  doc["loaded"] = scheduleLoaded;
  doc["current_slot"] = currentSlotIndex();

  String out;
  serializeJson(doc, out);
  server.send(200, "application/json", out);
}

void handlePostSchedule() {
  if (!server.hasArg("plain")) {
    server.send(400, "text/plain", "Missing body");
    return;
  }

  StaticJsonDocument<8192> doc;
  DeserializationError err = deserializeJson(doc, server.arg("plain"));
  if (err) {
    server.send(400, "text/plain", String("JSON parse error: ") + err.c_str());
    return;
  }

  JsonArray arr = doc["slots"].as<JsonArray>();
  if (arr.isNull() || arr.size() < 30) {
    server.send(400, "text/plain", "Body must contain {\"slots\":[...30 items...]}");
    return;
  }

  for (int i = 0; i < 30; i++) {
    String name = jsonStringOrEmpty(arr[i]["name"]);
    String code = jsonStringOrEmpty(arr[i]["code"]);
    String uid  = jsonStringOrEmpty(arr[i]["uid"]);

    uid.toUpperCase();
    uid.replace(" ", "");

    if (!codeIsValidOrEmpty(code)) {
      server.send(400, "text/plain", "code must be 6 digits or empty");
      return;
    }
    if (!isHexString(uid)) {
      server.send(400, "text/plain", "uid must be HEX (0-9,A-F) or empty");
      return;
    }

    slots[i].name = name;
    slots[i].code = code;
    slots[i].uid  = uid;
  }

  scheduleLoaded = true;
  server.send(200, "text/plain", "OK");
}

void handleDeleteSlot() {
  if (!server.hasArg("idx")) {
    server.send(400, "text/plain", "Missing idx query param");
    return;
  }

  int idx = server.arg("idx").toInt();
  if (idx < 0 || idx > 29) {
    server.send(400, "text/plain", "idx must be 0..29");
    return;
  }

  slots[idx].name = "";
  slots[idx].code = "";
  slots[idx].uid  = "";
  server.send(200, "text/plain", "OK");
}

// ---------------- Browser UI (HTML page) ----------------
String slotLabel(int idx) {
  int startMin = idx * 2;
  int endMin = startMin + 2;
  char buf[16];
  snprintf(buf, sizeof(buf), "%02d-%02d", startMin, endMin);
  return String(buf);
}

void handleRootPage() {
  // Simple HTML + JS UI that loads /schedule and posts /schedule
  String html;
  html.reserve(12000);

  html += "<!doctype html><html><head><meta charset='utf-8'/>"
          "<meta name='viewport' content='width=device-width,initial-scale=1'/>"
          "<title>ESP32 Scheduler</title>"
          "<style>"
          "body{font-family:system-ui,Arial;margin:16px;background:#0b0f14;color:#e8eef6}"
          "h1{font-size:20px;margin:0 0 10px}"
          ".info{opacity:.9;margin-bottom:12px}"
          "table{border-collapse:collapse;width:100%;max-width:900px}"
          "th,td{border:1px solid #223041;padding:6px;font-size:13px}"
          "th{background:#111826}"
          "input{width:100%;box-sizing:border-box;padding:6px;border-radius:6px;border:1px solid #2b3b52;background:#0f1623;color:#e8eef6}"
          "button{padding:8px 12px;border-radius:10px;border:0;cursor:pointer;margin:6px 6px 6px 0}"
          ".primary{background:#2c7be5;color:white}"
          ".danger{background:#e55353;color:white}"
          ".small{padding:6px 10px;border-radius:8px}"
          ".rowbtn{white-space:nowrap}"
          ".ok{color:#7CFC98}"
          ".bad{color:#ff8484}"
          "</style>"
          "</head><body>";

  html += "<h1>ESP32 Reservations (2-minute slots, repeats every hour)</h1>";
  html += "<div class='info'>Edit Name + 6-digit Code (+ optional UID). Click <b>Save All</b>.</div>";
  html += "<div id='status' class='info'></div>";

  html += "<button class='primary' onclick='saveAll()'>Save All</button>";
  html += "<button onclick='reloadData()'>Reload</button>";

  html += "<table><thead><tr>"
          "<th>Slot</th><th>Minutes</th><th>Name</th><th>Code (6 digits)</th><th>UID (HEX)</th><th>Actions</th>"
          "</tr></thead><tbody id='tbody'></tbody></table>";

  html += "<script>"
          "async function reloadData(){"
          "  setStatus('Loading...', false);"
          "  const r = await fetch('/schedule');"
          "  const j = await r.json();"
          "  const tb = document.getElementById('tbody');"
          "  tb.innerHTML='';"
          "  for(let i=0;i<30;i++){"
          "    const s=j.slots[i]||{name:'',code:'',uid:''};"
          "    const start=i*2; const end=start+2;"
          "    const tr=document.createElement('tr');"
          "    tr.innerHTML=`"
          "      <td>${i}</td>"
          "      <td>${String(start).padStart(2,'0')}:${'00'} - ${String(end).padStart(2,'0')}:${'00'} (mm ${String(start).padStart(2,'0')}-${String(end).padStart(2,'0')})</td>"
          "      <td><input id='name_${i}' value='${escapeHtml(s.name)}' placeholder='Name'></td>"
          "      <td><input id='code_${i}' value='${escapeHtml(s.code)}' placeholder='123456' inputmode='numeric'></td>"
          "      <td><input id='uid_${i}'  value='${escapeHtml(s.uid)}' placeholder='04A1B2C3D4'></td>"
          "      <td class='rowbtn'><button class='danger small' onclick='clearSlot(${i})'>Clear</button></td>`;"
          "    tb.appendChild(tr);"
          "  }"
          "  setStatus('Loaded. Current slot: '+j.current_slot, true);"
          "}"
          "function escapeHtml(x){"
          "  return String(x||'').replaceAll('&','&amp;').replaceAll('<','&lt;').replaceAll('>','&gt;').replaceAll('\"','&quot;').replaceAll(\"'\",'&#39;');"
          "}"
          "function setStatus(msg, ok){"
          "  const el=document.getElementById('status');"
          "  el.innerHTML = (ok?'<span class=ok>':'<span class=bad>') + msg + '</span>';"
          "}"
          "function is6digits(s){ return s=='' || /^\\d{6}$/.test(s); }"
          "function isHex(s){ return s=='' || /^[0-9a-fA-F]+$/.test(s); }"
          "async function saveAll(){"
          "  const slots=[];"
          "  for(let i=0;i<30;i++){"
          "    const name=document.getElementById('name_'+i).value.trim();"
          "    const code=document.getElementById('code_'+i).value.trim();"
          "    let uid=document.getElementById('uid_'+i).value.trim();"
          "    uid = uid.replaceAll(' ','').toUpperCase();"
          "    if(!is6digits(code)){ setStatus('Slot '+i+': code must be 6 digits or empty', false); return; }"
          "    if(!isHex(uid)){ setStatus('Slot '+i+': UID must be HEX or empty', false); return; }"
          "    slots.push({name,code,uid});"
          "  }"
          "  setStatus('Saving...', false);"
          "  const r = await fetch('/schedule',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({slots})});"
          "  const t = await r.text();"
          "  if(r.ok){ setStatus('Saved OK', true); } else { setStatus('Save failed: '+t, false); }"
          "}"
          "async function clearSlot(i){"
          "  if(!confirm('Clear slot '+i+'?')) return;"
          "  const r = await fetch('/slot?idx='+i,{method:'DELETE'});"
          "  const t = await r.text();"
          "  if(r.ok){"
          "    document.getElementById('name_'+i).value='';"
          "    document.getElementById('code_'+i).value='';"
          "    document.getElementById('uid_'+i).value='';"
          "    setStatus('Cleared slot '+i, true);"
          "  } else {"
          "    setStatus('Clear failed: '+t, false);"
          "  }"
          "}"
          "reloadData();"
          "</script>";

  html += "</body></html>";

  server.send(200, "text/html; charset=utf-8", html);
}

// ---------------- SETUP / LOOP ----------------
void setup() {
  Serial.begin(115200);
  delay(300);

  lcd.init();
  lcd.backlight();

  gateServo.attach(servoPin);
  gateServo.write(0);

  // WiFi connect
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Connecting WiFi");
  WiFi.begin(ssid, wifiPassword);
  while (WiFi.status() != WL_CONNECTED) {
    delay(300);
  }

  Serial.print("ESP32 IP: ");
  Serial.println(WiFi.localIP());

  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("WiFi OK");
  delay(500);

  // Time
  timeClient.begin();
  timeClient.update();

  // RFID init
  SPI.begin(RFID_SCK, RFID_MISO, RFID_MOSI, RFID_SS);
  mfrc522.PCD_Init();
  delay(50);

  // Schedule init
  clearSlots();

  // HTTP routes
  server.on("/", HTTP_GET, handleRootPage);
  server.on("/schedule", HTTP_GET, handleGetSchedule);
  server.on("/schedule", HTTP_POST, handlePostSchedule);
  server.on("/slot", HTTP_DELETE, handleDeleteSlot);

  server.onNotFound([]() {
    server.send(404, "text/plain", "Not found");
  });

  server.begin();
  Serial.println("HTTP server started (port 80)");

  showPrompt();
  Serial.println("READY: Keypad + Serial + RC522 + ESP32 Web Scheduler");
  Serial.println("Open browser: http://<ESP32_IP>/");
}

void loop() {
  timeClient.update();
  server.handleClient();

  // Refresh LCD header once per second
  if (millis() - lastHeaderMs >= 1000) {
    lastHeaderMs = millis();
    drawHeaderTimeUser();
  }

  handleRFID();

  char k = keypad.getKey();
  if (k) acceptChar(k, "KEYPAD");

  while (Serial.available()) {
    char ch = (char)Serial.read();
    acceptChar(ch, "SERIAL");
  }

  delay(10);
}