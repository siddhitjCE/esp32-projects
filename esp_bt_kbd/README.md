# `esp_bt_kbd` — USB-to-Classic-Bluetooth HID Keyboard Bridge

Turns an ESP32 into a wired-USB-to-Bluetooth keyboard bridge so typing on a laptop controls a paired smartphone directly—**no app required on the phone** and no Wi-Fi needed.

```text
  Laptop Keyboard  ──USB Serial (COM10, 115200)──►  ESP32  ──Classic BT HID──►  Phone
```

---

## Hardware & Environment
| Item | Spec |
| :--- | :--- |
| **MCU** | `ESP32-D0WD-V3` (rev `v3.1`), dual-core Xtensa @ `160 MHz` |
| **Flash** | `4 MB` external SPI flash (`SINGLE_APP_LARGE` partition, `0x177000` app slot) |
| **Firmware Size** | `~629 KB` (`0x9d270` bytes, ~58% app partition free) |
| **SDK** | ESP-IDF `v6.1.1` (Bluedroid Classic Bluetooth HID + SDP) |
| **Serial** | `115200` baud over USB-UART (`COM10`) |
| **Status LED** | Onboard `GPIO 2` — fast blink (`150 ms` on / `350 ms` off) while discoverable; slow pulse (`100 ms` every `2 s`) when connected |
| **Bluetooth Name** | `ESP32 Keyboard` (Class of Device: Peripheral / Keyboard) |

---

## Why Classic Bluetooth HID (Bluedroid) Instead of BLE HID (NimBLE)?
An initial prototype used BLE HID-over-GATT (NimBLE) with "Just Works" pairing (`sm_mitm = 0`). Some Android builds (notably Samsung One UI) treat unrecognized BLE HID advertisements as generic accessories and display **"An app is needed to use this device."**

Switching to **Classic Bluetooth HID (`ESP_HID_TRANSPORT_BT`)** with Bluedroid + SDP Device ID Profile (DIP) + the explicit `ESP_BT_COD_MINOR_PERIPHERAL_KEYBOARD` Class of Device allows Android phones to recognize and pair with the ESP32 natively as a standard wireless keyboard.

---

## HID Report Map
- **Report ID `1` — Standard Keyboard:**
  - 8-byte Input Report: `[modifier, reserved, key1, key2, key3, key4, key5, key6]` (6-key rollover)
  - 1-byte Output Report: keyboard LEDs (Num Lock / Caps Lock / Scroll Lock)
- **Report ID `2` — Consumer Control (Media Keys):**
  - 2-byte Input Report: 16-bit Consumer Usage ID (supports Volume Up `0x00E9`, Volume Down `0x00EA`, Mute `0x00E2`, Play/Pause `0x00CD`, etc.)

---

## Serial Command Protocol (`115200` baud, newline-terminated)

| Command | Format | Action |
| :--- | :--- | :--- |
| **Tap key** | `T <mod_hex> <keycode_hex>` | Press for `18 ms`, release, wait `12 ms` |
| **Raw report** | `K <mod> <k1> <k2> <k3> <k4> <k5> <k6>` | Set exact 8-byte HID keyboard state (hex values; supports holding modifiers/combos) |
| **Media key** | `C <usage_hex>` | Tap a 16-bit Consumer Control usage ID |
| **Type text** | `P <ascii text>` | Convert and tap each printable ASCII character |
| **Release all** | `R` | Send all-zero keyboard report (safety release) |
| **Status** | `S` | Prints `STATE:CONNECTED` or `STATE:DISCOVERABLE` |
| **Clear bonds** | `B` | Remove all bonded Bluetooth devices and re-enter discoverable mode |

---

## Host Bridge (`kbd_bridge.py` / `open_kbd.bat`)

Uses Python `pyserial` and Windows `msvcrt` inside a focused terminal window—**no administrator rights and no global OS keyboard hook** required.

- When the bridge console window is focused, keystrokes are forwarded straight to your phone.
- Switch to any other window (`Alt+Tab`) to use your laptop keyboard normally with zero risk of getting locked out.

### Supported Keys & Controls
| Input | Behavior |
| :--- | :--- |
| Letters, numbers, punctuation | Forwarded with Shift modifier as needed |
| `Enter`, `Backspace`, `Tab`, `Esc`, `Space` | Forwarded directly |
| Arrows, `Home`, `End`, `PgUp`, `PgDn`, `Insert`, `Delete`, `F1`–`F7` | Forwarded directly |
| `Ctrl+A` … `Ctrl+Z` | Sent as `Ctrl+<key>` shortcuts to the phone |
| `F8` | Query and print Bluetooth connection state |
| `F9` / `F10` | Phone **Volume Down / Volume Up** |
| `F11` | Phone **Play / Pause** |
| `F12` | Clear all Bluetooth bonds on the ESP32 |
| `Ctrl+]` | Release all keys and exit safely |

---

## Project Files
```text
esp_bt_kbd/
├── CMakeLists.txt
├── sdkconfig.defaults        # 4 MB flash, SINGLE_APP_LARGE, Bluedroid Classic BT HID + SDP
├── kbd_bridge.py             # Windows console keyboard-to-serial bridge (msvcrt + pyserial)
├── open_kbd.bat              # Launcher for kbd_bridge.py on COM10
└── main/
    ├── CMakeLists.txt
    ├── esp_hid_gap.c / .h    # Bluedroid init, SSP "Just Works" pairing, legacy PIN, bond clearing
    └── main.c                # HID report map, SDP DIP record, UART parser, LED status task
```

---

## Build, Flash & Pair

```bash
cd esp_bt_kbd
idf.py set-target esp32
idf.py build
idf.py -p COM10 -b 115200 flash
```

### Pairing with Android
1. Open **Settings → Connections → Bluetooth** on your phone.
2. Wait for **`ESP32 Keyboard`** (the ESP32's blue LED blinks quickly while discoverable).
3. Tap **`ESP32 Keyboard`** → **Pair** (uses SSP "Just Works"—no PIN required; fallback legacy PIN is `1234`).
4. Once connected, the LED switches to a slow pulse (every `2 s`).
5. Double-click `open_kbd.bat`, click inside the terminal window, and type.

> If you previously paired the older BLE version, **Unpair** the old entry on your phone and toggle Bluetooth off/on before pairing again.
