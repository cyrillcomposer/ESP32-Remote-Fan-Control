#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>

// ── Fan network config ────────────────────────────────
const char* FAN_SSID = "3D_42CM_D6DE88";
const char* FAN_PASS = "";
const char* FAN_IP   = "192.168.4.1";
const int   FAN_PORT = 20320;

// MACs as ASCII hex (no colons, uppercase) — from PCAP
const char* PHONE_MAC = "C0EEB7C9BAA3";  // phone's MAC that worked
const char* FAN_MAC   = "C0EEBDF9E5B7";  // fan's MAC

// Which sender MAC to use — defaults to phone MAC (fan validates it)
String senderMac = "C0EEB7C9BAA3";

// ── State ─────────────────────────────────────────────
WiFiClient fanClient;
bool sessionActive = false;
unsigned long lastPollTime = 0;
const unsigned long POLL_INTERVAL_MS = 2000; // cgb poll every 2s like the app

// ── Debug: print bytes ────────────────────────────────
void printHex(const uint8_t* data, size_t len) {
  for (size_t i = 0; i < len; i++) {
    if (data[i] < 0x10) Serial.print("0");
    Serial.print(data[i], HEX);
    Serial.print(" ");
  }
}

void printHexAndAscii(const uint8_t* data, size_t len) {
  // Hex line (wrap at 32 bytes)
  Serial.print("   HEX: ");
  for (size_t i = 0; i < len; i++) {
    if (data[i] < 0x10) Serial.print("0");
    Serial.print(data[i], HEX);
    Serial.print(" ");
    if ((i + 1) % 32 == 0 && i + 1 < len) Serial.print("\n         ");
  }
  Serial.println();
  // ASCII line
  Serial.print("   ASC: ");
  for (size_t i = 0; i < len; i++) {
    Serial.print((data[i] >= 0x20 && data[i] < 0x7F) ? (char)data[i] : '.');
  }
  Serial.println();
}

// ── Read response from fan (blocking, with timeout) ───
bool readResponse(unsigned long timeoutMs = 2000) {
  unsigned long start = millis();
  while (!fanClient.available() && (millis() - start < timeoutMs)) {
    delay(5);
  }
  if (!fanClient.available()) {
    Serial.println("<< No response (timeout)");
    return false;
  }

  // Read all available data
  delay(50); // small delay to let full packet arrive
  uint8_t buf[512];
  size_t total = 0;
  while (fanClient.available() && total < sizeof(buf)) {
    buf[total++] = fanClient.read();
  }
  Serial.print("<< RESPONSE (");
  Serial.print(total);
  Serial.println(" bytes):");
  printHexAndAscii(buf, total);
  return true;
}

// ── Send a command on the persistent connection ───────
// Protocol: [SENDER_MAC_12chars] + [cmd_bytes] + [FAN_MAC_12chars]
bool sendCommand(const char* label, const uint8_t* cmd, size_t cmdLen) {
  if (!fanClient.connected()) {
    Serial.println("ERROR: Not connected");
    return false;
  }

  // Build packet
  size_t totalLen = 12 + cmdLen + 12;
  uint8_t* packet = (uint8_t*)malloc(totalLen);
  if (!packet) { Serial.println("ERROR: malloc"); return false; }

  memcpy(packet, senderMac.c_str(), 12);
  if (cmd && cmdLen > 0) {
    memcpy(packet + 12, cmd, cmdLen);
  }
  memcpy(packet + 12 + cmdLen, FAN_MAC, 12);

  Serial.print(">> ");
  Serial.print(label);
  Serial.print(" (");
  Serial.print(totalLen);
  Serial.println(" bytes):");
  printHexAndAscii(packet, totalLen);

  fanClient.write(packet, totalLen);
  fanClient.flush();
  free(packet);

  return true;
}

// ── Connect and handshake ─────────────────────────────
bool connectAndHandshake() {
  if (fanClient.connected()) {
    fanClient.stop();
  }

  Serial.print(">> TCP connect to ");
  Serial.print(FAN_IP);
  Serial.print(":");
  Serial.print(FAN_PORT);
  Serial.print("...");

  if (!fanClient.connect(FAN_IP, FAN_PORT)) {
    Serial.println(" FAILED");
    return false;
  }
  Serial.println(" OK");

  // Send handshake immediately (just the two MACs, no command)
  if (!sendCommand("HANDSHAKE", nullptr, 0)) {
    return false;
  }

  // Wait for the 151-byte response
  if (readResponse(3000)) {
    sessionActive = true;
    lastPollTime = millis();
    Serial.println(">> Session established!");
    return true;
  } else {
    Serial.print(">> Connection alive after handshake: ");
    Serial.println(fanClient.connected() ? "YES" : "NO");
    sessionActive = false;
    return false;
  }
}

// ── Commands ──────────────────────────────────────────
void fanMotor() {
  uint8_t cmd[] = {0x00, 0x63, 0x63, 0x61}; // \0cca = toggle motor
  if (sendCommand("MOTOR TOGGLE", cmd, sizeof(cmd))) {
    readResponse();
  }
}

void fanVideo() {
  uint8_t cmd[] = {0x00, 0x63, 0x63, 0x65}; // \0cce = toggle video
  if (sendCommand("VIDEO TOGGLE", cmd, sizeof(cmd))) {
    readResponse();
  }
}

void fanSelectFile(uint8_t index) {
  uint8_t cmd[] = {0x00, 0x63, 0x64, 0x42, index}; // \0cdB + file index
  char label[20];
  snprintf(label, sizeof(label), "SELECT FILE %d", index);
  if (sendCommand(label, cmd, sizeof(cmd))) {
    readResponse();
  }
}

void fanPoll() {
  // cgb poll command from PCAP (the 4th byte varies, using 0x00)
  uint8_t cmd[] = {0x00, 0x63, 0x67, 0x62, 0x00, 0xF8, 0x00, 0x00};
  sendCommand("POLL", cmd, sizeof(cmd));
  // Don't block on response - it'll be read in loop
}

// ── Parse hex string to bytes ─────────────────────────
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
  Serial.print("Connecting to WiFi '");
  Serial.print(FAN_SSID);
  Serial.print("'...");

  WiFi.mode(WIFI_STA);
  WiFi.begin(FAN_SSID, FAN_PASS);

  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries < 30) {
    delay(500);
    Serial.print(".");
    tries++;
  }

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println(" FAILED");
    return false;
  }
  Serial.println(" OK");
  Serial.print("  IP:  ");
  Serial.println(WiFi.localIP());
  Serial.print("  MAC: ");
  Serial.println(WiFi.macAddress());

  Serial.print("  Sender MAC for protocol: ");
  Serial.println(senderMac);

  return true;
}

// ── Spoof WiFi MAC to match phone ─────────────────────
void spoofMac() {
  WiFi.disconnect();
  delay(100);

  // Phone MAC: C0:EE:B7:C9:BA:A3
  uint8_t newMac[6] = {0xC0, 0xEE, 0xB7, 0xC9, 0xBA, 0xA3};
  esp_wifi_set_mac(WIFI_IF_STA, newMac);

  Serial.println(">> MAC spoofed to C0:EE:B7:C9:BA:A3 (phone's MAC)");
  Serial.println(">> Reconnecting WiFi...");

  WiFi.begin(FAN_SSID, FAN_PASS);
  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries < 30) {
    delay(500);
    tries++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("  IP:  ");
    Serial.println(WiFi.localIP());
    Serial.print("  MAC: ");
    Serial.println(WiFi.macAddress());
    senderMac = PHONE_MAC;
  } else {
    Serial.println("  WiFi reconnect FAILED");
  }
}

// ── Print help ────────────────────────────────────────
void printHelp() {
  Serial.println();
  Serial.println("=== 3D Fan Controller v3 (persistent TCP) ===");
  Serial.println();
  Serial.println("Connection:");
  Serial.println("  open         - Connect TCP + handshake");
  Serial.println("  close        - Close TCP connection");
  Serial.println("  status       - Show connection status");
  Serial.println("  wifi         - Reconnect WiFi");
  Serial.println();
  Serial.println("Fan commands:");
  Serial.println("  motor        - Toggle fan motor on/off");
  Serial.println("  video        - Toggle video playback");
  Serial.println("  file N       - Select file by index (0=first)");
  Serial.println("  poll         - Send status poll (cgb)");
  Serial.println();
  Serial.println("MAC options (try if connection is rejected):");
  Serial.println("  usemac phone - Use phone's MAC in packets");
  Serial.println("  usemac esp   - Use ESP32's own MAC in packets");
  Serial.println("  spoofmac     - Spoof WiFi MAC to match phone");
  Serial.println();
  Serial.println("Debug:");
  Serial.println("  raw HEX      - Send hex wrapped in MACs");
  Serial.println("  direct HEX   - Send raw hex on TCP (no MACs)");
  Serial.println("  polling on   - Enable auto-polling (keeps session alive)");
  Serial.println("  polling off  - Disable auto-polling");
  Serial.println("  help         - This help");
  Serial.println();
}

// ── State for auto-polling ────────────────────────────
bool autoPolling = false;

// ── Process a serial command ──────────────────────────
void processCommand(String input) {
  input.trim();
  if (input.length() == 0) return;

  if (input == "help") {
    printHelp();
  }
  else if (input == "open") {
    connectAndHandshake();
  }
  else if (input == "close") {
    fanClient.stop();
    sessionActive = false;
    Serial.println(">> TCP closed");
  }
  else if (input == "motor") {
    fanMotor();
  }
  else if (input == "video") {
    fanVideo();
  }
  else if (input.startsWith("file ")) {
    int val = input.substring(5).toInt();
    fanSelectFile((uint8_t)constrain(val, 0, 255));
  }
  else if (input == "poll") {
    fanPoll();
    readResponse();
  }
  else if (input == "usemac phone") {
    senderMac = PHONE_MAC;
    Serial.print(">> Using phone MAC: ");
    Serial.println(senderMac);
  }
  else if (input == "usemac esp") {
    senderMac = WiFi.macAddress();
    senderMac.replace(":", "");
    Serial.print(">> Using ESP32 MAC: ");
    Serial.println(senderMac);
  }
  else if (input == "spoofmac") {
    spoofMac();
  }
  else if (input.startsWith("raw ")) {
    String hex = input.substring(4);
    hex.trim();
    uint8_t bytes[256];
    size_t len = hexToBytes(hex.c_str(), bytes, sizeof(bytes));
    if (len > 0) {
      sendCommand("RAW", bytes, len);
      readResponse();
    } else {
      Serial.println("ERROR: Invalid hex");
    }
  }
  else if (input.startsWith("direct ")) {
    String hex = input.substring(7);
    hex.trim();
    uint8_t bytes[256];
    size_t len = hexToBytes(hex.c_str(), bytes, sizeof(bytes));
    if (len > 0) {
      if (!fanClient.connected()) {
        Serial.println("ERROR: Not connected. Use 'open' first.");
        return;
      }
      Serial.print(">> DIRECT (");
      Serial.print(len);
      Serial.println(" bytes):");
      printHexAndAscii(bytes, len);
      fanClient.write(bytes, len);
      fanClient.flush();
      readResponse();
    } else {
      Serial.println("ERROR: Invalid hex");
    }
  }
  else if (input == "polling on") {
    autoPolling = true;
    Serial.println(">> Auto-polling enabled (every 2s)");
  }
  else if (input == "polling off") {
    autoPolling = false;
    Serial.println(">> Auto-polling disabled");
  }
  else if (input == "status") {
    Serial.print("WiFi:    ");
    Serial.println(WiFi.status() == WL_CONNECTED ? "Connected" : "Disconnected");
    Serial.print("TCP:     ");
    Serial.println(fanClient.connected() ? "Connected" : "Disconnected");
    Serial.print("Session: ");
    Serial.println(sessionActive ? "Active" : "Inactive");
    Serial.print("Sender:  ");
    Serial.println(senderMac);
    Serial.print("Polling: ");
    Serial.println(autoPolling ? "ON" : "OFF");
    if (WiFi.status() == WL_CONNECTED) {
      Serial.print("IP:      ");
      Serial.println(WiFi.localIP());
      Serial.print("MAC:     ");
      Serial.println(WiFi.macAddress());
    }
  }
  else if (input == "wifi") {
    fanClient.stop();
    sessionActive = false;
    WiFi.disconnect();
    delay(500);
    connectWiFi();
  }
  else {
    Serial.print("Unknown: '");
    Serial.print(input);
    Serial.println("' — type 'help'");
  }
}

// ── Setup ─────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  delay(1000);

  Serial.println();
  Serial.println("================================");
  Serial.println("  3D Hologram Fan Controller v3");
  Serial.println("  Persistent TCP + MAC options");
  Serial.println("================================");

  if (connectWiFi()) {
    Serial.println();
    Serial.println("Auto-connecting with phone MAC...");
    connectAndHandshake();
  }
  printHelp();
}

// ── Loop ──────────────────────────────────────────────
void loop() {
  // Read serial input
  if (Serial.available()) {
    String input = Serial.readStringUntil('\n');
    processCommand(input);
  }

  // Read any unsolicited data from fan
  if (fanClient.connected() && fanClient.available()) {
    readResponse(100);
  }

  // Auto-poll to keep session alive
  if (autoPolling && sessionActive && fanClient.connected()) {
    if (millis() - lastPollTime >= POLL_INTERVAL_MS) {
      fanPoll();
      lastPollTime = millis();
    }
  }

  // Detect connection loss
  if (sessionActive && !fanClient.connected()) {
    Serial.println("!! Session lost (TCP disconnected)");
    sessionActive = false;
  }
}
