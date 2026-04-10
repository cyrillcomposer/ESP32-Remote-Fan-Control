#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>

// ── Fan network config ────────────────────────────────
const char* FAN_SSID = "3D_42CM_D6DE88";
const char* FAN_PASS = "";
const char* FAN_IP   = "192.168.4.1";
const int   FAN_PORT = 20320;

const char* PHONE_MAC = "C0EEB7C9BAA3";
const char* FAN_MAC   = "C0EEBDF9E5B7";
String senderMac = "C0EEB7C9BAA3";

// ── State ─────────────────────────────────────────────
WiFiClient fanClient;
bool sessionActive = false;
uint8_t pollCounter = 0x15;
uint8_t sessionByte = 0x89;   // arbitrary — varies across real-app sessions
unsigned long lastActivityMs = 0;
const unsigned long IDLE_POLL_MS = 4000;  // send idle poll every 4s when no commands

// Stats
int statsOK = 0;
int statsFail = 0;
int statsReconn = 0;

// ── Low-level send ────────────────────────────────────
bool rawSend(const uint8_t* cmd, size_t cmdLen) {
  if (!fanClient.connected()) return false;
  size_t totalLen = 12 + cmdLen + 12;
  uint8_t* pkt = (uint8_t*)malloc(totalLen);
  if (!pkt) return false;
  memcpy(pkt, senderMac.c_str(), 12);
  if (cmd && cmdLen > 0) memcpy(pkt + 12, cmd, cmdLen);
  memcpy(pkt + 12 + cmdLen, FAN_MAC, 12);
  fanClient.write(pkt, totalLen);
  fanClient.flush();
  free(pkt);
  return true;
}

// ── Drain pending data ────────────────────────────────
int drainRx() {
  int n = 0;
  while (fanClient.available()) { fanClient.read(); n++; }
  return n;
}

// ── Read response (accumulates all bytes within window) ──
int readResponse(unsigned long timeoutMs = 1500) {
  unsigned long start = millis();
  while (!fanClient.available() && (millis() - start < timeoutMs)) {
    delay(1);
  }
  if (!fanClient.available()) return 0;
  // Wait briefly for rest of data to arrive
  delay(50);
  int total = 0;
  while (fanClient.available()) {
    fanClient.read();
    total++;
  }
  return total;
}

// ── Send poll (cgb + counter + sessionByte + 0x00 0x00) ──
void sendPoll() {
  if (!fanClient.connected()) return;
  uint8_t cmd[] = {0x00, 0x63, 0x67, 0x62, pollCounter, sessionByte, 0x00, 0x00};
  rawSend(cmd, sizeof(cmd));
  pollCounter++;
}

// ── Connect + handshake ───────────────────────────────
bool doConnect() {
  if (fanClient.connected()) {
    fanClient.stop();
    delay(100);
  }

  if (!fanClient.connect(FAN_IP, FAN_PORT)) return false;

  // Disable Nagle's algorithm — packets must go out immediately
  fanClient.setNoDelay(true);

  // Handshake: 24-byte MAC pair (no command byte, no 0x00 separator)
  if (!rawSend(nullptr, 0)) return false;

  int bytes = readResponse(3000);
  if (bytes > 0) {
    // Drain any extra status pushes the fan sends after handshake
    delay(100);
    drainRx();
    sessionActive = true;
    pollCounter = 0x15;  // counter starts low
    lastActivityMs = millis();
    return true;
  }
  fanClient.stop();
  return false;
}

bool connectWithRetries(int maxRetries = 3) {
  for (int i = 0; i < maxRetries; i++) {
    if (i > 0) delay(300);
    if (doConnect()) {
      Serial.println(">> Connected");
      return true;
    }
  }
  Serial.println(">> Connection FAILED");
  sessionActive = false;
  return false;
}

bool ensureSession() {
  if (sessionActive && fanClient.connected()) return true;
  sessionActive = false;
  return connectWithRetries();
}

// ── Send command following the app's flow ────────────
// 1. drain stale data
// 2. send command
// 3. read command response (52b expected)
// 4. small pause
// 5. drain any extra status pushes
// 6. send poll (app always does this after commands)
// 7. small pause
// 8. drain poll response
bool sendCommand(const char* label, const uint8_t* cmd, size_t cmdLen) {
  for (int attempt = 0; attempt < 2; attempt++) {
    if (!ensureSession()) return false;

    // Step 1: drain stale data
    drainRx();

    // Step 2: send command
    rawSend(cmd, cmdLen);

    // Step 3: read command response
    int bytes = readResponse(1500);

    if (bytes > 0) {
      // Step 4-5: small pause, drain any extra status
      delay(30);
      drainRx();

      // Step 6: send poll (mimics app behavior, keeps session alive)
      sendPoll();

      // Step 7-8: brief pause and drain poll response
      delay(80);
      drainRx();

      lastActivityMs = millis();
      statsOK++;
      Serial.print(">> ");
      Serial.print(label);
      Serial.print(" OK (");
      Serial.print(bytes);
      Serial.print("b) [");
      Serial.print(statsOK);
      Serial.print("/");
      Serial.print(statsOK + statsFail);
      Serial.println("]");
      return true;
    }

    // Failed — reconnect and try once more
    if (attempt == 0) {
      statsReconn++;
      Serial.print(">> ");
      Serial.print(label);
      Serial.println(" no response, reconnecting...");
      sessionActive = false;
    }
  }

  statsFail++;
  Serial.print(">> ");
  Serial.print(label);
  Serial.print(" FAILED [");
  Serial.print(statsOK);
  Serial.print("/");
  Serial.print(statsOK + statsFail);
  Serial.println("]");
  return false;
}

// ── Fan commands ──────────────────────────────────────
void fanPower() {       // Off/On (cca)
  uint8_t cmd[] = {0x00, 0x63, 0x63, 0x61};
  sendCommand("POWER", cmd, sizeof(cmd));
}

void fanPlayPause() {   // Play/Pause (cce)
  uint8_t cmd[] = {0x00, 0x63, 0x63, 0x65};
  sendCommand("PLAY/PAUSE", cmd, sizeof(cmd));
}

void fanForward() {     // Next file (ccc)
  uint8_t cmd[] = {0x00, 0x63, 0x63, 0x63};
  sendCommand("FORWARD", cmd, sizeof(cmd));
}

void fanBackward() {    // Previous file (ccd)
  uint8_t cmd[] = {0x00, 0x63, 0x63, 0x64};
  sendCommand("BACKWARD", cmd, sizeof(cmd));
}

void fanSelectFile(uint8_t index) {
  uint8_t cmd[] = {0x00, 0x63, 0x64, 0x42, index};
  char label[20];
  snprintf(label, sizeof(label), "FILE %d", index);
  sendCommand(label, cmd, sizeof(cmd));
}

// ── Parse hex ─────────────────────────────────────────
size_t hexToBytes(const char* hexStr, uint8_t* out, size_t maxLen) {
  size_t len = strlen(hexStr);
  if (len % 2 != 0) return 0;
  size_t byteLen = len / 2;
  if (byteLen > maxLen) return 0;
  for (size_t i = 0; i < byteLen; i++) {
    char b[3] = { hexStr[i * 2], hexStr[i * 2 + 1], '\0' };
    out[i] = (uint8_t)strtoul(b, nullptr, 16);
  }
  return byteLen;
}

// ── WiFi connect ──────────────────────────────────────
bool connectWiFi() {
  Serial.print("WiFi '");
  Serial.print(FAN_SSID);
  Serial.print("'...");
  WiFi.mode(WIFI_STA);
  WiFi.begin(FAN_SSID, FAN_PASS);
  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries < 30) {
    delay(500); Serial.print("."); tries++;
  }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println(" FAILED");
    return false;
  }
  Serial.println(" OK");
  Serial.print("  IP: "); Serial.print(WiFi.localIP());
  Serial.print("  MAC: "); Serial.println(WiFi.macAddress());
  return true;
}

// ── Spoof MAC ─────────────────────────────────────────
void spoofMac() {
  WiFi.disconnect(); delay(100);
  uint8_t newMac[6] = {0xC0, 0xEE, 0xB7, 0xC9, 0xBA, 0xA3};
  esp_wifi_set_mac(WIFI_IF_STA, newMac);
  Serial.println(">> MAC spoofed to C0:EE:B7:C9:BA:A3");
  WiFi.begin(FAN_SSID, FAN_PASS);
  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries < 30) { delay(500); tries++; }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("  MAC: "); Serial.println(WiFi.macAddress());
    senderMac = PHONE_MAC;
  } else Serial.println("  WiFi FAILED");
}

// ── Help ──────────────────────────────────────────────
void printHelp() {
  Serial.println();
  Serial.println("=== 3D Fan Controller v13 ===");
  Serial.println("  poll-after-command strategy");
  Serial.println();
  Serial.println("Fan commands:");
  Serial.println("  power        - Off/On (cca)");
  Serial.println("  play         - Play/Pause (cce)");
  Serial.println("  fwd          - Next file (ccc)");
  Serial.println("  back         - Prev file (ccd)");
  Serial.println("  file N       - Select file index");
  Serial.println();
  Serial.println("Connection:");
  Serial.println("  open / close / wifi / spoofmac");
  Serial.println("  status / help");
  Serial.println();
  Serial.println("Debug:");
  Serial.println("  sbyte HH     - Set session byte (hex, default 89)");
  Serial.println("  raw HEX      - Send raw hex wrapped in MACs");
  Serial.println();
}

// ── Process serial command ────────────────────────────
void processCommand(String input) {
  input.trim();
  if (input.length() == 0) return;

  if (input == "help") printHelp();
  else if (input == "open") connectWithRetries();
  else if (input == "close") {
    fanClient.stop(); sessionActive = false;
    Serial.println(">> Closed");
  }
  else if (input == "power") fanPower();
  else if (input == "play") fanPlayPause();
  else if (input == "fwd" || input == "forward" || input == "next") fanForward();
  else if (input == "back" || input == "backward" || input == "prev") fanBackward();
  else if (input.startsWith("file ")) {
    int val = input.substring(5).toInt();
    fanSelectFile((uint8_t)constrain(val, 0, 255));
  }
  else if (input.startsWith("sbyte ")) {
    String hex = input.substring(6); hex.trim();
    sessionByte = (uint8_t)strtoul(hex.c_str(), nullptr, 16);
    Serial.print(">> Session byte: 0x");
    Serial.println(sessionByte, HEX);
  }
  else if (input.startsWith("raw ")) {
    if (!ensureSession()) return;
    String hex = input.substring(4); hex.trim();
    uint8_t bytes[256];
    size_t len = hexToBytes(hex.c_str(), bytes, sizeof(bytes));
    if (len > 0) sendCommand("RAW", bytes, len);
    else Serial.println("ERROR: Invalid hex");
  }
  else if (input == "spoofmac") spoofMac();
  else if (input == "status") {
    Serial.print("WiFi:    "); Serial.println(WiFi.status() == WL_CONNECTED ? "OK" : "NO");
    Serial.print("TCP:     "); Serial.println(fanClient.connected() ? "OK" : "NO");
    Serial.print("Session: "); Serial.println(sessionActive ? "OK" : "NO");
    Serial.print("Sender:  "); Serial.println(senderMac);
    Serial.print("SByte:   0x"); Serial.println(sessionByte, HEX);
    Serial.print("PollCt:  0x"); Serial.println(pollCounter, HEX);
    int total = statsOK + statsFail;
    Serial.print("Stats:   "); Serial.print(statsOK); Serial.print("/");
    Serial.print(total); Serial.print(" OK");
    if (total > 0) {
      Serial.print(" ("); Serial.print(statsOK * 100 / total); Serial.print("%)");
    }
    Serial.print(", reconns="); Serial.println(statsReconn);
    if (WiFi.status() == WL_CONNECTED) {
      Serial.print("IP:      "); Serial.println(WiFi.localIP());
      Serial.print("MAC:     "); Serial.println(WiFi.macAddress());
    }
  }
  else if (input == "reset") {
    statsOK = statsFail = statsReconn = 0;
    Serial.println(">> Stats reset");
  }
  else if (input == "wifi") {
    fanClient.stop(); sessionActive = false;
    WiFi.disconnect(); delay(500); connectWiFi();
  }
  else {
    Serial.print("Unknown: '"); Serial.print(input); Serial.println("'");
  }
}

// ── Connect WiFi with spoofed MAC from the start ──────
bool connectWiFiSpoofed() {
  Serial.print("WiFi '");
  Serial.print(FAN_SSID);
  Serial.print("' (spoofed MAC)...");
  WiFi.mode(WIFI_STA);

  // Set MAC BEFORE connecting — fan sees us as the phone at WiFi level
  uint8_t phoneMacBytes[6] = {0xC0, 0xEE, 0xB7, 0xC9, 0xBA, 0xA3};
  esp_wifi_set_mac(WIFI_IF_STA, phoneMacBytes);

  WiFi.begin(FAN_SSID, FAN_PASS);
  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries < 30) {
    delay(500); Serial.print("."); tries++;
  }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println(" FAILED");
    return false;
  }
  Serial.println(" OK");
  Serial.print("  IP: "); Serial.print(WiFi.localIP());
  Serial.print("  MAC: "); Serial.println(WiFi.macAddress());
  senderMac = PHONE_MAC;
  return true;
}

// ── Setup ─────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println();
  Serial.println("================================");
  Serial.println("  3D Hologram Fan Controller v14");
  Serial.println("  NODELAY + MAC spoof + stats");
  Serial.println("================================");

  if (connectWiFiSpoofed()) {
    Serial.println();
    connectWithRetries();
  }
  printHelp();
}

// ── Loop ──────────────────────────────────────────────
void loop() {
  if (Serial.available()) {
    String input = Serial.readStringUntil('\n');
    processCommand(input);
  }

  // Idle poll: if session active and no activity for IDLE_POLL_MS, send a poll
  // This mimics the app's behavior of polling ~every 4-5s when idle
  if (sessionActive && fanClient.connected()) {
    if (millis() - lastActivityMs >= IDLE_POLL_MS) {
      drainRx();
      sendPoll();
      delay(80);
      drainRx();
      lastActivityMs = millis();
    }
  }

  // Detect disconnection
  if (sessionActive && !fanClient.connected()) {
    Serial.println("!! Session lost");
    sessionActive = false;
  }
}
