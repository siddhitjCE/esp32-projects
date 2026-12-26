# ESP32 Projects

Standalone ESP-IDF (`v6.1.1`) projects built for an **ESP32-D0WD-V3** (4 MB flash, no extra hardware required).

## Projects

### 1. [`esp_cli/`](esp_cli/) — Wi-Fi CSI Motion & Pattern Radar + Serial CLI
Device-free motion sensing using 2.4 GHz Wi-Fi Channel State Information (CSI) between the ESP32 and a standard AP/mobile hotspot, paired with an interactive serial CLI and a self-hosted web dashboard.

- **CSI DSP Pipeline (`20 Hz`, static buffers):** per-packet L2 normalization (AGC compensation), adaptive EMA baseline, dual-band RMS energy (slow/body vs. fast/gesture), 6 s autocorrelation cadence detection (`0.4–5.0 Hz`), and 4-state classifier (`STILL`, `SUBTLE`, `RHYTHMIC`, `ACTIVE`).
- **Web Dashboard (`GET /`, `GET /api/csi`):** 2D Time × Subcarrier waterfall heatmap, dual-band motion energy timeline, live subcarrier disturbance bars, and event feed — pure HTML/CSS/Canvas served directly from flash.
- **Interactive CLI (`115200` baud):** `motion` / `radar`, `status`, `scan`, `connect`, `disconnect`, `ping`, `nslookup`, `http` (HTTP/HTTPS with CA bundle), `time` (SNTP), `info`, `free`, `tasks`, `gpio`, `led`, `reboot`, `help`.
- **On-demand sensing:** `25 Hz` ICMP gateway probe runs only while a web viewer or CLI session is active; auto-pauses after `25 s` of inactivity.

#### Configure & Build
```bash
cd esp_cli
idf.py set-target esp32
idf.py menuconfig   # Set ESP CLI Configuration -> Default Wi-Fi SSID / Password
idf.py build
idf.py -p COM10 -b 115200 flash
```
Launch the serial terminal on Windows with `esp_cli/open_cli.bat` (or pass credentials at runtime with `connect -s "<ssid>" "<password>"`).

---

### 2. [`esp_bt_kbd/`](esp_bt_kbd/) — USB-to-Classic-Bluetooth HID Keyboard Bridge
Turns the ESP32 into a wired-USB-to-Bluetooth keyboard bridge so typing on a laptop controls a paired phone with no companion app required.

- **Classic Bluetooth HID (Bluedroid):** advertises as `ESP32 Keyboard` with Keyboard Class of Device (`CoD`) and Consumer Control media keys (Volume Up/Down, Play/Pause).
- **SSP "Just Works" Pairing:** tap **Pair** on the phone (fallback legacy PIN `1234`).
- **Host Bridge (`kbd_bridge.py` / `open_kbd.bat`):** forwards typed keys, navigation/arrow keys, function keys, `Ctrl+A..Z` shortcuts, and media keys over serial (`115200` baud).

#### Build & Flash
```bash
cd esp_bt_kbd
idf.py set-target esp32
idf.py build
idf.py -p COM10 -b 115200 flash
```
Pair **`ESP32 Keyboard`** in your phone's Bluetooth settings, then run `esp_bt_kbd/open_kbd.bat`, focus the console window, and type.
