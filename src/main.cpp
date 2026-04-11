#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>

// ===================== Fan network config =====================
static const char* FAN_SSID = "3D_42CM_D6DE88";
static const char* FAN_PASS = "";
static const char* FAN_IP   = "192.168.4.1";
static const uint16_t FAN_PORT = 20320;

// ASCII IDs seen in captures
static const char SENDER_ID[] = "C0EEB7C9BAA3";
static const char FAN_ID[]    = "C0EEBDF9E5B7";
static constexpr size_t ID_LEN = 12;

// Usually not needed. Keep false unless clearly required.
static const bool SPOOF_STA_MAC = false;
static const uint8_t SPOOFED_STA_MAC[6] = {0xC0, 0xEE, 0xB7, 0xC9, 0xBA, 0xA3};

// ===================== Protocol tuning =====================
static uint8_t g_cgbHi     = 0x89;
static uint8_t g_cgbLoBase = 0x15;

// ===================== Timeouts =====================
static const uint32_t WIFI_CONNECT_TIMEOUT_MS = 15000;
static const uint32_t SESSION_OPEN_TIMEOUT_MS = 5000;
static const uint32_t QUICK_REPLY_WAIT_MS     = 1200;
static const uint32_t STATE_CHANGE_WAIT_MS    = 1500;

// ===================== State =====================
WiFiClient fanClient;
bool sessionActive = false;
uint32_t sessionStartMs = 0;
uint32_t lastFrameMs = 0;
uint32_t lastCommandTxMs = 0;
static const uint32_t MIN_COMMAND_GAP_MS = 250;
static const uint32_t COMMAND_WINDOW_MS  = 700;

bool commandInFlight = false;
uint32_t commandSentMs = 0;

// ===================== RX buffer =====================
static uint8_t rxBuf[512];
static size_t rxLen = 0;

// ===================== Parsed state =====================
char currentName[32] = {0};
bool currentPlaying = false;

// ===================== Counters =====================
uint32_t framesRx = 0;
uint32_t djiRx = 0;
uint32_t jgiRx = 0;

uint32_t statsCmdOk = 0;
uint32_t statsCmdNoReply = 0;
uint32_t statsCmdFail = 0;
uint32_t statsReconnects = 0;
uint32_t statsAckSent = 0;

// ============================================================
// Forward declarations
// ============================================================

bool ensureSession();
void serviceConnection();
bool waitForAnyNewFrame(uint32_t previousCount, uint32_t timeoutMs);
bool waitForPlayStateChange(bool oldState, uint32_t timeoutMs);

// ============================================================
// Utility
// ============================================================

static inline bool bytesEqual(const uint8_t* a, const char* b, size_t n) {
  return memcmp(a, b, n) == 0;
}

static inline void dropBytes(size_t n) {
  if (n >= rxLen) {
    rxLen = 0;
    return;
  }
  memmove(rxBuf, rxBuf + n, rxLen - n);
  rxLen -= n;
}

static int findHeaderStart() {
  if (rxLen < ID_LEN) return -1;
  for (size_t i = 0; i + ID_LEN <= rxLen; ++i) {
    if (memcmp(rxBuf + i, SENDER_ID, ID_LEN) == 0) {
      return (int)i;
    }
  }
  return -1;
}

static uint8_t makeCgbLo() {
  uint32_t elapsedSec = (millis() - sessionStartMs) / 1000U;
  return uint8_t(g_cgbLoBase + elapsedSec);
}

void paceCommandTx(uint32_t minGapMs) {
  uint32_t now = millis();
  uint32_t dt = now - lastCommandTxMs;
  if (dt < minGapMs) {
    delay(minGapMs - dt);
  }
  lastCommandTxMs = millis();
}

// ============================================================
// TX
// ============================================================

bool sendWrappedInner(const uint8_t* inner, size_t innerLen) {
  if (!fanClient.connected()) return false;

  const size_t totalLen = ID_LEN + innerLen + ID_LEN;
  uint8_t pkt[80];
  if (totalLen > sizeof(pkt)) return false;

  memcpy(pkt, SENDER_ID, ID_LEN);
  if (innerLen > 0) {
    memcpy(pkt + ID_LEN, inner, innerLen);
  }
  memcpy(pkt + ID_LEN + innerLen, FAN_ID, ID_LEN);

  size_t written = fanClient.write(pkt, totalLen);
  return written == totalLen;
}

bool sendHello() {
  if (!fanClient.connected()) return false;

  uint8_t hello[24];
  memcpy(hello, SENDER_ID, ID_LEN);
  memcpy(hello + ID_LEN, FAN_ID, ID_LEN);

  size_t written = fanClient.write(hello, sizeof(hello));
  return written == sizeof(hello);
}

bool sendCgb() {
  uint8_t cmd[8] = {
    0x00, 'c', 'g', 'b',
    makeCgbLo(),
    g_cgbHi,
    0x00, 0x00
  };

  bool ok = sendWrappedInner(cmd, sizeof(cmd));
  if (ok) {
    statsAckSent++;
  }
  return ok;
}

bool sendCommandControlled(const char* label, const uint8_t* cmd, size_t cmdLen, bool retryOnce = true) {
  if (!ensureSession()) {
    statsCmdFail++;
    Serial.printf("%s FAILED (no session)\n", label);
    return false;
  }

  serviceConnection();

  // Do not stack commands while one is still in flight.
  uint32_t busyStart = millis();
  while (commandInFlight && (millis() - commandSentMs) < COMMAND_WINDOW_MS) {
    serviceConnection();
    delay(1);
  }

  // Small pacing gap between commands.
  paceCommandTx(MIN_COMMAND_GAP_MS);

  int attempts = retryOnce ? 2 : 1;

  for (int attempt = 0; attempt < attempts; ++attempt) {
    uint32_t before = framesRx;

    if (!sendWrappedInner(cmd, cmdLen)) {
      sessionActive = false;
      commandInFlight = false;
      statsCmdFail++;
      Serial.printf("%s FAILED (write)\n", label);
      return false;
    }

    commandInFlight = true;
    commandSentMs = millis();

    uint32_t start = millis();
    while ((millis() - start) < COMMAND_WINDOW_MS) {
      serviceConnection();

      if (framesRx > before) {
        commandInFlight = false;
        statsCmdOk++;
        Serial.printf("%s OK\n", label);
        return true;
      }

      delay(1);
    }

    commandInFlight = false;

    // One controlled retry, not a burst.
    if (attempt == 0 && retryOnce) {
      delay(80);
      paceCommandTx(MIN_COMMAND_GAP_MS);
    }
  }

  statsCmdNoReply++;
  Serial.printf("%s SENT (no observed reply)\n", label);
  return true;
}

// ============================================================
// Frame handlers
// ============================================================

void handleDjiFrame(const uint8_t* frame, size_t len) {
  (void)len;

  size_t nameLen = frame[16];
  const size_t maxNameBytesInFrame = 40 - 17;
  if (nameLen > maxNameBytesInFrame) nameLen = maxNameBytesInFrame;
  if (nameLen > sizeof(currentName) - 1) nameLen = sizeof(currentName) - 1;

  memcpy(currentName, frame + 17, nameLen);
  currentName[nameLen] = '\0';

  // Best current guess from captures
  currentPlaying = (frame[30] != 0);

  lastFrameMs = millis();
  framesRx++;
  djiRx++;
  if (commandInFlight && (millis() - commandSentMs) >= 5) {
  commandInFlight = false;
}
  sendCgb();
}

void handleJgiFrame(const uint8_t* frame, size_t len) {
  (void)frame;
  (void)len;

  lastFrameMs = millis();
  framesRx++;
  jgiRx++;

  sendCgb();
}

// ============================================================
// RX stream parser
// ============================================================

void readFromSocket() {
  while (fanClient.connected() && fanClient.available()) {
    int c = fanClient.read();
    if (c < 0) break;

    if (rxLen < sizeof(rxBuf)) {
      rxBuf[rxLen++] = (uint8_t)c;
    } else {
      rxLen = 0;
      rxBuf[rxLen++] = (uint8_t)c;
    }
  }
}

void parseRxBuffer() {
  while (true) {
    if (rxLen == 0) return;

    int start = findHeaderStart();
    if (start < 0) {
      if (rxLen > ID_LEN - 1) {
        memmove(rxBuf, rxBuf + rxLen - (ID_LEN - 1), ID_LEN - 1);
        rxLen = ID_LEN - 1;
      }
      return;
    }

    if (start > 0) {
      dropBytes((size_t)start);
    }

    if (rxLen < 16) return;

    if (rxBuf[12] != 0x00) {
      dropBytes(1);
      continue;
    }

    if (memcmp(rxBuf + 13, "dji", 3) == 0) {
      const size_t frameLen = 52;
      if (rxLen < frameLen) return;

      if (!bytesEqual(rxBuf + frameLen - ID_LEN, FAN_ID, ID_LEN)) {
        dropBytes(1);
        continue;
      }

      handleDjiFrame(rxBuf, frameLen);
      dropBytes(frameLen);
      continue;
    }

    if (memcmp(rxBuf + 13, "jgi", 3) == 0) {
      const size_t frameLen = 151;
      if (rxLen < frameLen) return;

      if (!bytesEqual(rxBuf + frameLen - ID_LEN, FAN_ID, ID_LEN)) {
        dropBytes(1);
        continue;
      }

      handleJgiFrame(rxBuf, frameLen);
      dropBytes(frameLen);
      continue;
    }

    dropBytes(1);
  }
}

void serviceConnection() {
  if (!fanClient.connected()) return;
  readFromSocket();
  parseRxBuffer();
}

bool waitForAnyNewFrame(uint32_t previousCount, uint32_t timeoutMs) {
  uint32_t start = millis();
  while ((millis() - start) < timeoutMs) {
    serviceConnection();
    if (framesRx > previousCount) return true;
    delay(1);
  }
  return false;
}

bool waitForPlayStateChange(bool oldState, uint32_t timeoutMs) {
  uint32_t start = millis();
  while ((millis() - start) < timeoutMs) {
    serviceConnection();
    if (currentPlaying != oldState) {
      return true;
    }
    delay(1);
  }
  return false;
}

// ============================================================
// Wi-Fi / session
// ============================================================

bool connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return true;

  WiFi.mode(WIFI_STA);
  WiFi.persistent(false);
  WiFi.setSleep(false);
  esp_wifi_set_ps(WIFI_PS_NONE);
  WiFi.setAutoReconnect(true);
  delay(50);

  if (SPOOF_STA_MAC) {
    esp_err_t err = esp_wifi_set_mac(WIFI_IF_STA, const_cast<uint8_t*>(SPOOFED_STA_MAC));
    if (err != ESP_OK) {
      Serial.printf("WiFi MAC spoof failed: %d\n", (int)err);
    }
  }

  Serial.printf("Connecting Wi-Fi to '%s' ...\n", FAN_SSID);
  WiFi.begin(FAN_SSID, FAN_PASS);

  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - start) < WIFI_CONNECT_TIMEOUT_MS) {
    delay(250);
    Serial.print('.');
  }
  Serial.println();

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Wi-Fi connect FAILED");
    return false;
  }

  Serial.println("Wi-Fi connected");
  Serial.print("IP:  ");
  Serial.println(WiFi.localIP());
  Serial.print("MAC: ");
  Serial.println(WiFi.macAddress());
  return true;
}

bool openSession() {
  // The fan can refuse early attempts; give it a few tries.
  for (int attempt = 0; attempt < 3; ++attempt) {
    fanClient.stop();
    rxLen = 0;
    sessionActive = false;
    delay(100 + attempt * 150);

    if (!fanClient.connect(FAN_IP, FAN_PORT)) {
      continue;
    }

    fanClient.setNoDelay(true);

    sessionStartMs = millis();
    lastFrameMs = 0;
    lastCommandTxMs = 0;

    uint32_t before = framesRx;

    if (!sendHello()) {
      fanClient.stop();
      continue;
    }

    if (!waitForAnyNewFrame(before, SESSION_OPEN_TIMEOUT_MS)) {
      fanClient.stop();
      continue;
    }

    sessionActive = true;
    Serial.println("Session OPEN");
    return true;
  }

  Serial.println("Session open timed out");
  return false;
}

bool sessionLooksHealthy() {
  if (!sessionActive) return false;
  if (!fanClient.connected()) return false;

  serviceConnection();
  return true;
}

bool ensureSession() {
  if (!connectWiFi()) return false;

  if (sessionLooksHealthy()) {
    return true;
  }

  statsReconnects++;
  return openSession();
}

// ============================================================
// Commands
// ============================================================

bool sendCommandSoft(const char* label, const uint8_t* cmd, size_t cmdLen, uint32_t waitMs = QUICK_REPLY_WAIT_MS) {
  if (!ensureSession()) {
    statsCmdFail++;
    Serial.printf("%s FAILED (no session)\n", label);
    return false;
  }

  serviceConnection();
  paceCommandTx(120);
  uint32_t before = framesRx;

  if (!sendWrappedInner(cmd, cmdLen)) {
    sessionActive = false;
    statsCmdFail++;
    Serial.printf("%s FAILED (write)\n", label);
    return false;
  }

  bool gotReply = waitForAnyNewFrame(before, waitMs);

  if (gotReply) {
    statsCmdOk++;
    Serial.printf("%s OK\n", label);
  } else {
    statsCmdNoReply++;
    Serial.printf("%s SENT (no immediate reply)\n", label);
  }

  return true;
}

void cmdPlayPause() {
  if (!ensureSession()) {
    statsCmdFail++;
    Serial.println("PLAY/PAUSE FAILED (no session)");
    return;
  }

  // Wait for any prior command to settle.
  while (commandInFlight && (millis() - commandSentMs) < COMMAND_WINDOW_MS) {
    serviceConnection();
    delay(1);
  }

  const uint8_t cmd[] = {0x00, 'c', 'c', 'e'};
  bool oldState = currentPlaying;

  serviceConnection();
  paceCommandTx(MIN_COMMAND_GAP_MS);

  if (!sendWrappedInner(cmd, sizeof(cmd))) {
    sessionActive = false;
    commandInFlight = false;
    statsCmdFail++;
    Serial.println("PLAY/PAUSE FAILED (write)");
    return;
  }

  commandInFlight = true;
  commandSentMs = millis();

  bool toggled = waitForPlayStateChange(oldState, 900);

  commandInFlight = false;

  if (toggled) {
    statsCmdOk++;
    Serial.println("PLAY/PAUSE TOGGLED");
  } else {
    statsCmdNoReply++;
    Serial.println("PLAY/PAUSE SENT");
  }
}

void cmdPower() {
  const uint8_t cmd[] = {0x00, 'c', 'c', 'a'};
  sendCommandControlled("POWER", cmd, sizeof(cmd), true);
}

void cmdForward() {
  const uint8_t cmd[] = {0x00, 'c', 'c', 'c'};
  sendCommandControlled("FORWARD", cmd, sizeof(cmd), true);
}

void cmdBackward() {
  const uint8_t cmd[] = {0x00, 'c', 'c', 'd'};
  sendCommandControlled("BACKWARD", cmd, sizeof(cmd), true);
}

void cmdSelectFile(uint8_t index) {
  const uint8_t cmd[] = {0x00, 'c', 'd', 'B', index};
  char label[24];
  snprintf(label, sizeof(label), "FILE %u", index);

  // File-select is flaky/silent on repeated same-file commands,
  // so do not retry it blindly.
  sendCommandControlled(label, cmd, sizeof(cmd), false);
}

// ============================================================
// Serial commands
// ============================================================

size_t hexToBytes(const char* hexStr, uint8_t* out, size_t maxLen) {
  size_t len = strlen(hexStr);
  if ((len % 2) != 0) return 0;

  size_t n = len / 2;
  if (n > maxLen) return 0;

  for (size_t i = 0; i < n; ++i) {
    char tmp[3] = {hexStr[i * 2], hexStr[i * 2 + 1], '\0'};
    out[i] = (uint8_t)strtoul(tmp, nullptr, 16);
  }
  return n;
}

void printHelp() {
  Serial.println();
  Serial.println("=== 3D Fan Controller ===");
  Serial.println("open              - open session");
  Serial.println("close             - close session");
  Serial.println("wifi              - reconnect Wi-Fi");
  Serial.println("status            - show status");
  Serial.println("power             - off/on");
  Serial.println("play              - play/pause");
  Serial.println("fwd               - next");
  Serial.println("back              - previous");
  Serial.println("file N            - select file index");
  Serial.println("sbyte HH          - set cgb high byte (89/F3/F8)");
  Serial.println("looff HH          - set cgb low-byte offset");
  Serial.println("raw HEX...        - send raw INNER command");
  Serial.println("help");
  Serial.println();
}

void printStatus() {
  Serial.println();
  Serial.println("=== STATUS ===");
  Serial.printf("Wi-Fi:          %s\n", WiFi.status() == WL_CONNECTED ? "OK" : "NO");
  Serial.printf("TCP:            %s\n", fanClient.connected() ? "OK" : "NO");
  Serial.printf("Session:        %s\n", sessionActive ? "OK" : "NO");
  Serial.printf("Frames RX:      %lu\n", (unsigned long)framesRx);
  Serial.printf("  dji:          %lu\n", (unsigned long)djiRx);
  Serial.printf("  jgi:          %lu\n", (unsigned long)jgiRx);
  Serial.printf("ACK sent:       %lu\n", (unsigned long)statsAckSent);
  Serial.printf("Cmd OK:         %lu\n", (unsigned long)statsCmdOk);
  Serial.printf("Cmd no-reply:   %lu\n", (unsigned long)statsCmdNoReply);
  Serial.printf("Cmd fail:       %lu\n", (unsigned long)statsCmdFail);
  Serial.printf("Reconnects:     %lu\n", (unsigned long)statsReconnects);
  Serial.printf("Current file:   %s\n", currentName[0] ? currentName : "(unknown)");
  Serial.printf("Playing:        %s\n", currentPlaying ? "yes" : "no");
  Serial.printf("cgb hi:         0x%02X\n", g_cgbHi);
  Serial.printf("cgb lo base:    0x%02X\n", g_cgbLoBase);

  if (lastFrameMs != 0) {
    Serial.printf("Last frame age: %lu ms\n", (unsigned long)(millis() - lastFrameMs));
  } else {
    Serial.println("Last frame age: n/a");
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("IP:             ");
    Serial.println(WiFi.localIP());
    Serial.print("MAC:            ");
    Serial.println(WiFi.macAddress());
  }
  Serial.println();
}

void processCommand(String input) {
  input.trim();
  if (input.length() == 0) return;

  if (input == "help") {
    printHelp();
    return;
  }

  if (input == "open") {
    ensureSession();
    return;
  }

  if (input == "close") {
    fanClient.stop();
    sessionActive = false;
    rxLen = 0;
    Serial.println("Session CLOSED");
    return;
  }

  if (input == "wifi") {
    fanClient.stop();
    sessionActive = false;
    rxLen = 0;
    WiFi.disconnect();
    delay(250);
    connectWiFi();
    return;
  }

  if (input == "status") {
    printStatus();
    return;
  }

  if (input == "power") {
    cmdPower();
    return;
  }

  if (input == "play") {
    cmdPlayPause();
    return;
  }

  if (input == "fwd" || input == "forward" || input == "next") {
    cmdForward();
    return;
  }

  if (input == "back" || input == "backward" || input == "prev") {
    cmdBackward();
    return;
  }

  if (input.startsWith("file ")) {
    int val = input.substring(5).toInt();
    if (val < 0) val = 0;
    if (val > 255) val = 255;
    cmdSelectFile((uint8_t)val);
    return;
  }

  if (input.startsWith("sbyte ")) {
    String hex = input.substring(6);
    hex.trim();
    g_cgbHi = (uint8_t)strtoul(hex.c_str(), nullptr, 16);

    if (g_cgbHi == 0x89) g_cgbLoBase = 0x15;
    else if (g_cgbHi == 0xF3) g_cgbLoBase = 0x6E;
    else if (g_cgbHi == 0xF8) g_cgbLoBase = 0x94;

    Serial.printf("cgb high byte set to 0x%02X, low base now 0x%02X\n", g_cgbHi, g_cgbLoBase);
    return;
  }

  if (input.startsWith("looff ")) {
    String hex = input.substring(6);
    hex.trim();
    g_cgbLoBase = (uint8_t)strtoul(hex.c_str(), nullptr, 16);
    Serial.printf("cgb low-byte base set to 0x%02X\n", g_cgbLoBase);
    return;
  }

  if (input.startsWith("raw ")) {
    String hex = input.substring(4);
    hex.trim();

    uint8_t inner[32];
    size_t n = hexToBytes(hex.c_str(), inner, sizeof(inner));
    if (n == 0) {
      Serial.println("Invalid raw hex");
      return;
    }

    if (!ensureSession()) {
      Serial.println("No session");
      return;
    }

    serviceConnection();
    paceCommandTx(88);

    if (!sendWrappedInner(inner, n)) {
      sessionActive = false;
      Serial.println("RAW FAILED (write)");
      return;
    }

    uint32_t before = framesRx;
    bool gotReply = waitForAnyNewFrame(before, QUICK_REPLY_WAIT_MS);
    if (gotReply) {
      Serial.println("RAW OK");
    } else {
      Serial.println("RAW SENT (no immediate reply)");
    }
    return;
  }

  Serial.print("Unknown command: ");
  Serial.println(input);
}

// ============================================================
// Arduino
// ============================================================

void setup() {
  Serial.begin(115200);
  delay(800);

  Serial.println();
  Serial.println("======================================");
  Serial.println("  3D Hologram Fan Controller");
  Serial.println("  app-like ack / no idle keepalive");
  Serial.println("======================================");

  printHelp();
  connectWiFi();
  ensureSession();
}

void loop() {
  serviceConnection();

  if (Serial.available()) {
    String input = Serial.readStringUntil('\n');
    processCommand(input);
  }

  if (sessionActive && !fanClient.connected()) {
    sessionActive = false;
    rxLen = 0;
    Serial.println("Session LOST");
  }
}