#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>

// ── Fan network config ────────────────────────────────
const char* FAN_SSID = "3D_42CM_D6DE88";
const char* FAN_PASS = "";
const char* FAN_IP   = "192.168.4.1";
const int   FAN_PORT = 20320;

// 12-char ASCII MAC identifiers used in the protocol payload
static const char PHONE_MAC[13] = "C0EEB7C9BAA3";
static const char FAN_MAC[13]   = "C0EEBDF9E5B7";

// ── State ─────────────────────────────────────────────
WiFiClient fanClient;
bool sessionActive = false;
uint8_t pollCounter = 0x15;
uint8_t sessionByte = 0x89;

// RX stream buffer — TCP is a stream, not packets
static uint8_t rxBuf[512];
static size_t  rxLen = 0;

// Activity timestamps for idle heartbeat
unsigned long lastTxMs = 0;
unsigned long lastRxMs = 0;

// Idle-heartbeat thresholds
static const unsigned long IDLE_TX_MS = 3000;  // send cgb if we haven't sent anything in this long
static const unsigned long IDLE_RX_MS = 5000;  // send cgb if we haven't heard anything in this long

// Stats
int statsOK = 0;
int statsFail = 0;
int statsReconn = 0;
int statsAcks = 0;
int statsFrames = 0;
int statsResync = 0;
int statsIdlePolls = 0;

// ── Low-level send ────────────────────────────────────
// Fixed-size stack buffer, no malloc, no flush().
// Nagle is disabled via setNoDelay(true), so write() goes out immediately.
bool rawSend(const uint8_t* cmd, size_t cmdLen) {
  if (!fanClient.connected()) return false;
  uint8_t pkt[64];
  size_t totalLen = 12 + cmdLen + 12;
  if (totalLen > sizeof(pkt)) return false;
  memcpy(pkt, PHONE_MAC, 12);
  if (cmd && cmdLen > 0) memcpy(pkt + 12, cmd, cmdLen);
  memcpy(pkt + 12 + cmdLen, FAN_MAC, 12);
  size_t w = fanClient.write(pkt, totalLen);
  if (w == totalLen) {
    lastTxMs = millis();
    return true;
  }
  return false;
}

// ── Send cgb ACK for one fan frame ───────────────────
// Called once per complete dji/jgi frame received.
void sendCgb() {
  uint8_t cmd[8] = {0x00, 0x63, 0x67, 0x62, pollCounter, sessionByte, 0x00, 0x00};
  rawSend(cmd, sizeof(cmd));
  pollCounter++;
  statsAcks++;
}

// ── Expected frame length by opcode ──────────────────
// Frame layout: [12B sender MAC ASCII][0x00][3B opcode]...[12B dest MAC ASCII]
// Returns total frame length, or 0 if unknown.
static size_t frameLengthFor(const uint8_t* opcode3) {
  if (opcode3[0] == 'd' && opcode3[1] == 'j' && opcode3[2] == 'i') return 52;   // status push
  if (opcode3[0] == 'j' && opcode3[1] == 'g' && opcode3[2] == 'i') return 151;  // file list/info
  return 0;
}

// Check whether the byte at offset 'off' in rxBuf looks like the start
// of a frame (i.e. sender MAC [12] + 0x00 + 3 lowercase opcode bytes).
static bool looksLikeFrameStart(size_t off) {
  if (off + 16 > rxLen) return false;
  if (rxBuf[off + 12] != 0x00) return false;
  for (int i = 13; i <= 15; i++) {
    uint8_t b = rxBuf[off + i];
    if (b < 'a' || b > 'z') return false;
  }
  return true;
}

// ── Poll the fan: drain socket, parse frames, ACK each ──
// Non-blocking. Call often. Returns number of complete frames processed.
int pollFan() {
  if (!fanClient.connected()) return 0;

  // Drain all available bytes into buffer
  bool gotBytes = false;
  while (fanClient.available()) {
    int b = fanClient.read();
    if (b < 0) break;
    gotBytes = true;
    if (rxLen < sizeof(rxBuf)) {
      rxBuf[rxLen++] = (uint8_t)b;
    } else {
      // Overflow safety: drop first half
      memmove(rxBuf, rxBuf + sizeof(rxBuf) / 2, sizeof(rxBuf) / 2);
      rxLen = sizeof(rxBuf) / 2;
      rxBuf[rxLen++] = (uint8_t)b;
    }
  }
  if (gotBytes) lastRxMs = millis();

  int framesThisCall = 0;

  // Parse as many complete frames as are available
  while (rxLen >= 16) {
    if (!looksLikeFrameStart(0)) {
      // Resync: scan forward for a plausible frame start
      size_t i = 1;
      for (; i + 16 <= rxLen; i++) {
        if (looksLikeFrameStart(i)) break;
      }
      if (i + 16 > rxLen) {
        // No frame start visible; keep tail bytes for next round
        size_t keep = (rxLen > 15) ? 15 : rxLen;
        memmove(rxBuf, rxBuf + rxLen - keep, keep);
        rxLen = keep;
        statsResync++;
        break;
      }
      memmove(rxBuf, rxBuf + i, rxLen - i);
      rxLen -= i;
      statsResync++;
      if (rxLen < 16) break;
    }

    size_t fLen = frameLengthFor(&rxBuf[13]);
    if (fLen == 0) {
      // Unknown opcode — skip one byte and try to resync on next pass
      memmove(rxBuf, rxBuf + 1, rxLen - 1);
      rxLen--;
      statsResync++;
      continue;
    }

    if (rxLen < fLen) break;  // wait for rest of frame

    // Complete frame — ACK it individually
    sendCgb();
    statsFrames++;
    framesThisCall++;

    // Pop frame from buffer
    memmove(rxBuf, rxBuf + fLen, rxLen - fLen);
    rxLen -= fLen;
  }

  return framesThisCall;
}

// ── Idle heartbeat ────────────────────────────────────
// Send an unsolicited cgb if the line has been too quiet.
// This mirrors what the real app does when no dji pushes arrive to ACK —
// without it, the fan stops talking to us and the session starves.
void maybeIdleHeartbeat() {
  if (!sessionActive || !fanClient.connected()) return;
  unsigned long now = millis();
  bool txStale = (now - lastTxMs) >= IDLE_TX_MS;
  bool rxStale = (now - lastRxMs) >= IDLE_RX_MS;
  if (txStale || rxStale) {
    sendCgb();
    statsIdlePolls++;
  }
}

// ── Connect + handshake ───────────────────────────────
bool doConnect() {
  fanClient.stop();
  rxLen = 0;
  delay(200);

  if (!fanClient.connect(FAN_IP, FAN_PORT)) return false;
  fanClient.setNoDelay(true);

  // 24-byte hello: phone MAC + fan MAC concatenated, no command
  if (!rawSend(nullptr, 0)) return false;

  // Wait briefly for the handshake response
  unsigned long start = millis();
  while (!fanClient.available() && millis() - start < 3000) {
    delay(5);
  }
  if (!fanClient.available()) {
    fanClient.stop();
    return false;
  }

  // Parse any frames that arrived (each gets its own ACK)
  pollFan();

  sessionActive = true;
  pollCounter = 0x15;
  lastTxMs = millis();
  lastRxMs = millis();
  return true;
}

bool connectWithRetries(int maxRetries = 3) {
  for (int i = 0; i < maxRetries; i++) {
    if (i > 0) {
      // Slower backoff — the fan is hostile to quick-fire reconnects
      delay(800 + i * 700);
      statsReconn++;
    }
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

// ── Send command ──────────────────────────────────────
// Fire the command, then keep parsing frames. If we see at least one
// frame within the window we call it OK. Do NOT tear down the session
// just because a response is missed — the fan is slow to accept fresh
// TCP sessions and reconnect churn makes things worse.
bool sendCommand(const char* label, const uint8_t* cmd, size_t cmdLen) {
  if (!ensureSession()) {
    statsFail++;
    Serial.print(">> "); Serial.print(label); Serial.println(" NO SESSION");
    return false;
  }

  // Drain any pending frames first (and ACK them)
  pollFan();

  // Try to send. If the write fails, the socket is truly dead — reconnect
  // once and try again. Don't reconnect on mere NO-REPLY.
  if (!rawSend(cmd, cmdLen)) {
    Serial.print(">> "); Serial.print(label); Serial.println(" WRITE FAILED, retrying...");
    sessionActive = false;
    if (!ensureSession() || !rawSend(cmd, cmdLen)) {
      statsFail++;
      Serial.print(">> "); Serial.print(label); Serial.println(" WRITE FAILED");
      return false;
    }
  }

  // Wait up to 1500ms for any frame(s) to arrive
  unsigned long start = millis();
  int framesSeen = 0;
  while (millis() - start < 1500) {
    framesSeen += pollFan();
    if (framesSeen > 0) break;
    if (!fanClient.connected()) break;
    delay(1);
  }

  if (framesSeen > 0) {
    statsOK++;
    Serial.print(">> "); Serial.print(label);
    Serial.print(" OK ["); Serial.print(statsOK); Serial.print("/");
    Serial.print(statsOK + statsFail); Serial.println("]");
    return true;
  }

  // No frame seen — log but keep session (unless socket actually died)
  statsFail++;
  Serial.print(">> "); Serial.print(label);
  Serial.print(" NO-REPLY ["); Serial.print(statsOK); Serial.print("/");
  Serial.print(statsOK + statsFail); Serial.println("]");
  return fanClient.connected();
}

// ── Fan commands ──────────────────────────────────────
void fanPower() {
  uint8_t cmd[] = {0x00, 0x63, 0x63, 0x61};
  sendCommand("POWER", cmd, sizeof(cmd));
}

void fanPlayPause() {
  uint8_t cmd[] = {0x00, 0x63, 0x63, 0x65};
  sendCommand("PLAY/PAUSE", cmd, sizeof(cmd));
}

void fanForward() {
  uint8_t cmd[] = {0x00, 0x63, 0x63, 0x63};
  sendCommand("FORWARD", cmd, sizeof(cmd));
}

void fanBackward() {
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

// ── WiFi connect with spoofed MAC ─────────────────────
bool connectWiFiSpoofed() {
  Serial.print("WiFi '");
  Serial.print(FAN_SSID);
  Serial.print("' (spoofed MAC)...");
  WiFi.mode(WIFI_STA);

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
  return true;
}

// ── Help ──────────────────────────────────────────────
void printHelp() {
  Serial.println();
  Serial.println("=== 3D Fan Controller v19 ===");
  Serial.println("  frame-parser ACK architecture");
  Serial.println();
  Serial.println("Fan commands:");
  Serial.println("  power        - Off/On");
  Serial.println("  play         - Play/Pause");
  Serial.println("  fwd          - Next file");
  Serial.println("  back         - Prev file");
  Serial.println("  file N       - Select file");
  Serial.println();
  Serial.println("Connection:");
  Serial.println("  open / close / wifi / status / help");
  Serial.println();
  Serial.println("Debug:");
  Serial.println("  sbyte HH     - Set session byte");
  Serial.println("  raw HEX      - Raw hex cmd");
  Serial.println("  reset        - Reset stats");
  Serial.println();
}

// ── Process serial command ────────────────────────────
void processCommand(String input) {
  input.trim();
  if (input.length() == 0) return;

  if (input == "help") printHelp();
  else if (input == "open") connectWithRetries();
  else if (input == "close") {
    fanClient.stop(); sessionActive = false; rxLen = 0;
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
  else if (input == "status") {
    Serial.print("WiFi:    "); Serial.println(WiFi.status() == WL_CONNECTED ? "OK" : "NO");
    Serial.print("TCP:     "); Serial.println(fanClient.connected() ? "OK" : "NO");
    Serial.print("Session: "); Serial.println(sessionActive ? "OK" : "NO");
    Serial.print("SByte:   0x"); Serial.println(sessionByte, HEX);
    Serial.print("PollCt:  0x"); Serial.println(pollCounter, HEX);
    Serial.print("RxBuf:   "); Serial.print(rxLen); Serial.println(" bytes");
    Serial.print("Frames:  "); Serial.println(statsFrames);
    Serial.print("ACKs:    "); Serial.println(statsAcks);
    Serial.print("Idle:    "); Serial.println(statsIdlePolls);
    Serial.print("Resync:  "); Serial.println(statsResync);
    int total = statsOK + statsFail;
    Serial.print("Cmds:    "); Serial.print(statsOK); Serial.print("/");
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
    statsOK = statsFail = statsReconn = statsAcks = statsFrames = statsResync = statsIdlePolls = 0;
    Serial.println(">> Stats reset");
  }
  else if (input == "wifi") {
    fanClient.stop(); sessionActive = false; rxLen = 0;
    WiFi.disconnect(); delay(500); connectWiFiSpoofed();
  }
  else {
    Serial.print("Unknown: '"); Serial.print(input); Serial.println("'");
  }
}

// ── Setup ─────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println();
  Serial.println("================================");
  Serial.println("  3D Hologram Fan Controller v19");
  Serial.println("  frame-parser ACK architecture");
  Serial.println("================================");

  if (connectWiFiSpoofed()) {
    Serial.println();
    connectWithRetries();
  }
  printHelp();
}

// ── Loop ──────────────────────────────────────────────
void loop() {
  // Continuously drain and ACK incoming fan frames
  if (fanClient.connected()) {
    pollFan();
    maybeIdleHeartbeat();
  }

  // Handle user input
  if (Serial.available()) {
    String input = Serial.readStringUntil('\n');
    processCommand(input);
  }

  // Detect true disconnection
  if (sessionActive && !fanClient.connected()) {
    Serial.println("!! Session lost");
    sessionActive = false;
    rxLen = 0;
  }
}
