# ESP32 Remote Fan Control

Control a 3D holographic LED fan display from an ESP32 via WiFi, replacing the phone app entirely.

The protocol was reverse-engineered by capturing network traffic from the "3D Circle" Android app using [PCAPdroid](https://github.com/emanuele-f/PCAPdroid) and analyzing the raw TCP packets.

## What This Does

The ESP32 connects to the fan's WiFi hotspot, establishes a persistent TCP session, and lets you control the fan through serial terminal commands — toggle the motor, start/stop video playback, switch between files on the SD card, and more.

## Supported Fan

Tested with a **VBESTLIFE 42cm 3D Hologram Fan** (2-blade, 2000x224 resolution, 224 LEDs). Should work with similar fans that use the **"3D Circle"** app and communicate over TCP port 20320.

Key specs:
- WiFi hotspot mode (fan creates its own network)
- Fan IP: `192.168.4.1`
- Protocol: Custom TCP on port `20320`

## Hardware Required

- **ESP32-WROOM-32D** (or any ESP32 dev board with WiFi)
- USB cable for flashing and serial communication
- The 3D hologram fan itself

## Getting Started

### 1. Install PlatformIO

Install [PlatformIO IDE](https://platformio.org/install/ide?install=vscode) for VS Code, or the [PlatformIO CLI](https://docs.platformio.org/en/latest/core/installation.html).

### 2. Find Your Fan's Credentials

Power on your fan and check your WiFi networks for its SSID (e.g., `3D_42CM_XXXXXX`). Most of these fans have no password.

### 3. Capture the Phone MAC

This is the critical step. The fan **validates the sender MAC address** in protocol packets and will reject connections from unknown MACs. You need to capture the MAC that your phone uses when communicating with the fan.

**Using PCAPdroid (Android):**
1. Install [PCAPdroid](https://play.google.com/store/apps/details?id=com.emanuelef.remote_capture) on your phone
2. Connect your phone to the fan's WiFi
3. Start capture in PCAPdroid, then open the "3D Circle" app and connect to the fan
4. Stop capture and examine the `.pcap` file — look for TCP packets to port `20320`
5. The first 12 ASCII characters of each payload sent to the fan is your phone's MAC (no colons, uppercase)

**Using Wireshark (PC):**
1. Set up your PC as a WiFi hotspot
2. Connect both your phone and fan to it
3. Capture on the hotspot interface, filter: `tcp.port == 20320`

### 4. Configure the Code

Edit `src/main.cpp` and update these values:

```cpp
const char* FAN_SSID  = "3D_42CM_XXXXXX";     // your fan's WiFi SSID
const char* FAN_PASS  = "";                     // your fan's WiFi password (often empty)
const char* PHONE_MAC = "XXXXXXXXXXXX";         // your phone's MAC (12 hex chars, no colons)
const char* FAN_MAC   = "XXXXXXXXXXXX";         // your fan's MAC (from PCAP response)
String senderMac      = "XXXXXXXXXXXX";         // same as PHONE_MAC
```

### 5. Build and Flash

```bash
# Build
pio run

# Flash to ESP32
pio run -t upload

# Open serial monitor
pio device monitor
```

## Serial Commands

Once flashed, open the serial monitor at **115200 baud**. The ESP32 auto-connects to the fan on boot.

### Fan Control

| Command | Description |
|---------|-------------|
| `motor` | Toggle fan motor on/off |
| `video` | Toggle video playback |
| `file N` | Select file by index (0 = first file on SD card) |
| `poll` | Send status poll |

### Connection

| Command | Description |
|---------|-------------|
| `open` | Connect TCP + handshake |
| `close` | Close TCP connection |
| `status` | Show connection status |
| `wifi` | Reconnect WiFi |

### MAC Options

If the fan rejects connections, try these:

| Command | Description |
|---------|-------------|
| `usemac phone` | Use the phone's MAC in packets (default) |
| `usemac esp` | Use the ESP32's own MAC |
| `spoofmac` | Spoof the ESP32's WiFi MAC to match the phone |

### Debug / Advanced

| Command | Description |
|---------|-------------|
| `raw HEX` | Send hex bytes wrapped in MAC headers |
| `direct HEX` | Send raw hex bytes directly on TCP |
| `polling on` | Enable auto-polling every 2s (keeps session alive) |
| `polling off` | Disable auto-polling |
| `help` | Show all commands |

## Protocol Reference

The fan uses a custom binary protocol over TCP port 20320. All packets follow this structure:

```
[SENDER_MAC (12 ASCII hex chars)] [COMMAND (variable bytes)] [FAN_MAC (12 ASCII hex chars)]
```

### Session Flow

1. **WiFi connect** to the fan's hotspot
2. **TCP connect** to `192.168.4.1:20320`
3. **Handshake** — send just the two MACs concatenated (24 bytes, no command)
4. **Receive** 151-byte response containing the SD card file listing
5. **Send commands** — fan replies with a 151-byte status after each
6. **Keep alive** — send periodic `cgb` polls to prevent timeout

### Known Commands

| Bytes | Code | Function |
|-------|------|----------|
| `00 63 63 61` | `\0cca` | Toggle fan motor on/off |
| `00 63 63 65` | `\0cce` | Toggle video playback |
| `00 63 64 42 XX` | `\0cdB` + index | Select file (XX = 0-based index) |
| `00 63 67 62 XX F8 00 00` | `\0cgb` + data | Status poll / keep-alive |
| *(empty)* | | Handshake (MACs only) |

### Response Format (151 bytes)

```
[Sender MAC echo] [00 6A 67 69] [file listing with length-prefixed names] [status bytes] [Fan MAC]
```

The response contains the list of files on the fan's SD card as length-prefixed strings, followed by status bytes that reflect the current fan/video state.

## Reverse Engineering Your Own Fan

If you have a different fan model, the approach is:

1. **Capture traffic** between the phone app and fan using PCAPdroid or Wireshark
2. **Identify the port** — filter for non-standard TCP ports
3. **Decode the handshake** — usually the first data packet after TCP connect
4. **Map commands** — press buttons in the app one at a time and observe the packets
5. **Check MAC validation** — try sending from a different MAC to see if the fan rejects it

The `raw` and `direct` serial commands in this firmware are specifically designed to help with protocol experimentation.

## Future Plans

- Add a DFPlayer Mini MP3 module for synchronized audio playback
- Auto-restart both video and audio in a loop to keep them in sync
- OLED display for status (using ESP32-C3 OLED board)

## License

MIT
