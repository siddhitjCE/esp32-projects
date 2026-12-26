# `esp_cli` — Wi-Fi CSI Motion & Pattern Radar + Interactive Serial CLI

Device-free motion sensing using **2.4 GHz Wi-Fi Channel State Information (CSI)** extracted directly from standard OFDM packets between an ESP32 and a Wi-Fi AP/mobile hotspot—combined with a self-hosted web dashboard and a full interactive serial CLI.

No cameras, PIR/ultrasonic/mmWave sensors, wearables, cloud backends, or external servers are required.

---

## Hardware & Environment
| Item | Spec |
| :--- | :--- |
| **MCU** | `ESP32-D0WD-V3` (rev `v3.1`), dual-core Xtensa @ `160 MHz` |
| **Flash** | `4 MB` external SPI flash (`SINGLE_APP_LARGE` partition, `0x177000` / ~1.5 MB app slot) |
| **Firmware Size** | `~1.05 MB` (`0x10ba90` bytes, ~29% app partition free) |
| **SDK** | ESP-IDF `v6.1.1` (C, FreeRTOS, lwIP, `mbedtls`) |
| **Serial** | Silicon Labs CP210x USB-UART bridge @ `115200` baud |
| **Status LED** | Onboard `GPIO 2` — fast blink (`150 ms`) when connecting/disconnected; slow pulse (`100 ms` every `2 s`) when connected |
| **RF Link** | 2.4 GHz Wi-Fi (20 MHz channel, WPA2/WPA3 SAE H2E + PMF, ~53 active subcarriers after filtering DC/null/guard carriers) |

---

## Architecture Overview

```text
  AP / Mobile Hotspot (2.4 GHz)
         │  ▲
   CSI   │  │ 25 Hz ICMP echo probe (active only while viewing)
         ▼  │
  ┌──────────────────────────────────────────────────────────┐
  │                        ESP32                             │
  │                                                          │
  │  csi_rx_cb()  ──► L2 Normalize ──► 16-frame Queue        │
  │                                         │                │
  │                                         ▼                │
  │                              csi_radar task (20 Hz)      │
  │                              • 50 ms frame averaging     │
  │                              • Adaptive EMA baseline     │
  │                              • Dual-band RMS (Slow/Fast) │
  │                              • 6 s autocorrelation       │
  │                              • 4-state classifier        │
  │                                  │               │       │
  │                   ┌──────────────┘               ▼       │
  │                   ▼                         CLI 'motion' │
  │      Embedded HTTP Server (port 80)          (10 Hz ASCII│
  │      • GET /          (Canvas UI)            meter on    │
  │      • GET /api/csi   (JSON telemetry)       UART0)      │
  └──────────────────────────────────────────────────────────┘
```

---

## Wi-Fi CSI Signal Processing Pipeline (`main/csi_radar.c`)

### 1. CSI Capture & Filtering
- Configured via `wifi_csi_config_t`:
  - `lltf_en = true`, `htltf_en = true`, `ltf_merge_en = true`, `channel_filter_en = true`
  - `stbc_htltf2_en = false`, `manu_scale = false`, `shift = 0`, `dump_ack_en = false`
- Accepts only frames whose source MAC matches the connected AP's BSSID.
- Skips invalid first word (`first_word_invalid`), DC subcarrier (`i == 0`), and null/guard subcarriers (`magnitude < 1.0`).
- Computes subcarrier amplitude from raw I/Q pairs: $\sqrt{\text{im}^2 + \text{re}^2}$ (capped at 64 subcarriers).
- **AGC Compensation:** L2-normalizes each packet's amplitude vector ($\mathbf{a} / \|\mathbf{a}\|_2$) to cancel Wi-Fi Automatic Gain Control jumps.

### 2. Active Probe Traffic & Power Management
- Generates an on-demand `25 Hz` ICMP ping (`40 ms` interval, `30 ms` timeout, `8-byte` payload) to the gateway AP so CSI frames arrive steadily even when no other traffic is flowing.
- Switches Wi-Fi to `WIFI_PS_NONE` while sensing is active.
- Automatically stops CSI + ping probes and restores `WIFI_PS_MIN_MODEM` after **`25 s`** without a web poll or CLI watcher.

### 3. Feature Extraction & Classification (`20 Hz` / `50 ms` tick)
- Runs in dedicated FreeRTOS task `csi_radar` (`5,120`-byte stack; all DSP arrays kept in `static` file scope to avoid stack overflow).
- Averages all normalized frames arriving within each `50 ms` tick.
- **Baseline:** 1-second (20-tick) initial warmup (`α = 0.12`), then continuous exponential moving average (`α = 0.025`).
- **Dual-Band Decomposition (RMS across active subcarriers):**
  - **Slow / body-shift energy:** RMS deviation vs. adaptive baseline (`|amp - baseline|`).
  - **Fast / gesture energy:** RMS frame-to-frame delta (`|amp - prev_amp|`).
- **Smoothing & Noise Floor:** Band-specific EMAs (`slow`: `0.72/0.28`, `fast`: `0.55/0.45`), composite energy (`0.55 × slow + 0.45 × fast`), adaptive noise floor tracking (updates when below `1.4×` current floor), `0–100` clamped scores, and decaying peak hold (`×0.965`/tick).
- **Cadence / Periodicity:** Mean-centered normalized autocorrelation over a **6-second rolling window** (`120` samples @ `20 Hz`), lags `4–50` (**`0.4–5.0 Hz`**), recomputed every `250 ms` (5 ticks).
- **4-State Pattern Classifier:**
  | State | Condition |
  | :--- | :--- |
  | `STILL` | Total motion score `< 9` |
  | `SUBTLE` | Score `9–32`, non-periodic |
  | `ACTIVE` | Score `≥ 32`, non-periodic |
  | `RHYTHMIC` | Score `≥ 9`, cadence `≥ 0.45 Hz`, confidence `≥ 0.45` (for `9–32`) or `≥ 0.42` (for `≥ 32`) |

---

## Embedded Web Dashboard & JSON API

Served directly from ESP32 flash (vanilla HTML/CSS/JS, no CDNs or external dependencies).

### Endpoints
- **`GET /`** — Responsive live dashboard (`Cache-Control: no-store`).
- **`GET /api/csi`** — Live JSON telemetry snapshot polled every **`95 ms`** (~10.5 Hz; duplicate `seq` IDs are ignored):
  ```json
  {
    "seq": 1420,
    "pat": "ACTIVE",
    "mot": 48.2,
    "fast": 61.5,
    "slow": 37.3,
    "pk": 72.0,
    "cad": 0.00,
    "pkt": 25,
    "rssi": -39,
    "diff": [12, 44, 180, "... up to 64 ints (0..255) ..."]
  }
  ```

### Dashboard Visuals (160-column rolling history / ~15 s)
1. **2D Multipath Waterfall Heatmap** (`780×220` Canvas): Time × Subcarriers with a 5-stop dark-to-white thermal color ramp.
2. **Motion Energy Timeline** (`780×130` Canvas): Total (cyan), Fast gestures (pink), and Slow body shift (amber) on a `0–100` scale.
3. **Live Subcarrier Disturbance Profile** (`780×75` Canvas): Per-subcarrier intensity bars.
4. **Controls & Event Feed:** Status badge, metric cards, packet rate (`pkt/s`), RSSI (`dBm`), active subcarrier count, recent transition feed (last 8 non-`STILL` events), Pause/Resume, and Clear.

---

## Interactive Serial CLI (`115200` baud)

Uses `esp_console` + `argtable3` with a **custom unbuffered UART REPL loop** and explicit `fflush(stdout)` (avoids `linenoise` ANSI cursor-probe blocking observed on ESP-IDF `v6.1.1` / `picolibc`).

| Category | Command | Description |
| :--- | :--- | :--- |
| **Sensing** | `motion [-t <sec>]` / `radar` | Live 10 Hz ASCII bar meter with state, M/F/S scores, cadence Hz, pkt/s, and RSSI |
| **Wi-Fi** | `status` | STA MAC, SSID, BSSID, channel, RSSI, auth mode, IPv4, gateway, DNS |
| | `scan` | Active scan of 2.4 GHz APs (RSSI, channel, auth, SSID) |
| | `connect [-s] [-r] [<ssid> <pass>]` | Connect to hotspot (`-s` saves to NVS, `-r` resets to default); auto-reconnects every `5 s` in background |
| | `disconnect` | Disconnect Wi-Fi and pause auto-reconnect |
| **Network** | `ping [-c <n>] [-i <ms>] [-W <ms>] [-s <bytes>] <host>` | Configurable ICMP echo client |
| | `nslookup <host>` | IPv4 (`A`) / IPv6 (`AAAA`) DNS lookup |
| | `http [-n <max_bytes>] <url>` | HTTP/HTTPS GET client using built-in Mozilla CA bundle |
| | `time` | SNTP-synchronized local & UTC time (`pool.ntp.org`, configurable POSIX TZ) |
| **System** | `info` | Chip model/rev, features, flash size, MAC, IDF version, uptime, heap |
| | `free` | 8-bit, internal, DMA, largest block, and min-ever free heap |
| | `tasks` | FreeRTOS task list (state, priority, stack high-water mark) |
| | `gpio <pin> <in\|high\|low\|toggle>` | Read/write GPIO (protects SPI flash pins `6–11`) |
| | `led <auto\|on\|off>` | Control onboard `GPIO 2` status LED |
| | `reboot` | Restart the ESP32 |
| | `help` | List registered commands |

---

## Project Files
```text
esp_cli/
├── CMakeLists.txt
├── sdkconfig.defaults        # 4 MB flash, SINGLE_APP_LARGE, CSI, WPA3 SAE H2E, TLS bundle, FreeRTOS stats
├── cli_terminal.py           # Unbuffered Windows serial terminal (DTR=False, 120 ms RTS reset, Ctrl+] exit)
├── open_cli.bat              # Windows launcher for cli_terminal.py
└── main/
    ├── CMakeLists.txt
    ├── Kconfig.projbuild     # Default Wi-Fi SSID/password, timeout, POSIX TZ
    ├── main.c                # Unbuffered UART REPL loop & command registration
    ├── wifi_cli.c / .h       # STA connect, NVS persistence, reconnect timer, link info
    ├── net_cli.c / .h        # ping, nslookup, http/https, SNTP time
    ├── sys_cli.c / .h        # info, free, tasks, gpio, led heartbeat, reboot
    └── csi_radar.c / .h      # CSI capture, DSP pipeline, HTTP server & Canvas dashboard
```

---

## Build, Configure & Flash

```bash
cd esp_cli
idf.py set-target esp32
idf.py menuconfig   # ESP CLI Configuration -> Default Wi-Fi SSID / Password / Timezone
idf.py build
idf.py -p COM10 -b 115200 flash
```

> **Note:** Flashing at **`-b 115200`** is recommended for stability on CP210x boards (higher baud rates such as `460800` may drop mid-transfer).

### Running
1. **Serial CLI:** Double-click `open_cli.bat` (or run `python cli_terminal.py COM10`). Press `Ctrl+]` to exit.
2. **Web Dashboard:** Connect your phone/laptop to the same 2.4 GHz network and open `http://<esp32-ip>/` printed on boot (or run `status` / `motion` in the CLI).

---

## Key Engineering Notes & Limitations
- **Fixed during bring-up:**
  - Switched from default 1 MB app partition to `SINGLE_APP_LARGE` (1.5 MB) to fit Wi-Fi + TLS CA bundle + HTTP server + CSI.
  - Moved autocorrelation and averaging arrays to `static` file scope and increased `csi_radar` stack to `5,120` bytes to prevent stack overflow.
  - Replaced `linenoise`-based REPL with direct unbuffered UART reads + explicit `fflush(stdout)`.
- **Limitations:** Detects coarse physical RF disturbance and repetition rate in the Wi-Fi propagation path—not imaging, identity, or software activity on connected devices. Sensitivity depends on packet rate, TX/RX geometry, and 2.4 GHz channel congestion.
- **Privacy:** Local-only processing; no audio/video capture and no external data uploads.
