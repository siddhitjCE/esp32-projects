"""Laptop keyboard -> ESP32 (USB COM10) -> Phone (Bluetooth HID Keyboard).

Click inside this terminal window and type normally.
Every keystroke is forwarded immediately to your paired phone.
Switch to another window to use your laptop keyboard normally.

Controls:
  Ctrl+]  Quit safely (releases all keys)
  F8      Show current Bluetooth status
  F9      Volume Down on phone
  F10     Volume Up on phone
  F11     Play/Pause media on phone
  F12     Clear Bluetooth bonds (if you need to re-pair)
"""

import msvcrt
import sys
import time
import threading
import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else "COM10"
BAUD = 115200

MOD_LCTRL = 0x01
MOD_LSHIFT = 0x02

# Map printable ASCII characters to (modifier, USB HID keycode)
ASCII_MAP = {}
for i, ch in enumerate("abcdefghijklmnopqrstuvwxyz"):
    ASCII_MAP[ch] = (0, 0x04 + i)
    ASCII_MAP[ch.upper()] = (MOD_LSHIFT, 0x04 + i)

for i, ch in enumerate("123456789"):
    ASCII_MAP[ch] = (0, 0x1E + i)
ASCII_MAP["0"] = (0, 0x27)

ASCII_MAP.update({
    "\r": (0, 0x28),   # Enter
    "\n": (0, 0x28),   # Enter
    "\x1b": (0, 0x29), # Escape
    "\b": (0, 0x2A),   # Backspace
    "\x7f": (0, 0x2A), # Backspace
    "\t": (0, 0x2B),   # Tab
    " ":  (0, 0x2C),   # Space
    "-":  (0, 0x2D),
    "_":  (MOD_LSHIFT, 0x2D),
    "=":  (0, 0x2E),
    "+":  (MOD_LSHIFT, 0x2E),
    "[":  (0, 0x2F),
    "{":  (MOD_LSHIFT, 0x2F),
    "]":  (0, 0x30),
    "}":  (MOD_LSHIFT, 0x30),
    "\\": (0, 0x31),
    "|":  (MOD_LSHIFT, 0x31),
    ";":  (0, 0x33),
    ":":  (MOD_LSHIFT, 0x33),
    "'":  (0, 0x34),
    '"':  (MOD_LSHIFT, 0x34),
    "`":  (0, 0x35),
    "~":  (MOD_LSHIFT, 0x35),
    ",":  (0, 0x36),
    "<":  (MOD_LSHIFT, 0x36),
    ".":  (0, 0x37),
    ">":  (MOD_LSHIFT, 0x37),
    "/":  (0, 0x38),
    "?":  (MOD_LSHIFT, 0x38),
    "!":  (MOD_LSHIFT, 0x1E),
    "@":  (MOD_LSHIFT, 0x1F),
    "#":  (MOD_LSHIFT, 0x20),
    "$":  (MOD_LSHIFT, 0x21),
    "%":  (MOD_LSHIFT, 0x22),
    "^":  (MOD_LSHIFT, 0x23),
    "&":  (MOD_LSHIFT, 0x24),
    "*":  (MOD_LSHIFT, 0x25),
    "(":  (MOD_LSHIFT, 0x26),
    ")":  (MOD_LSHIFT, 0x27),
})

# Extended keys returned by msvcrt.getwch() after '\x00' or '\xe0'
EXT_MAP = {
    "H": (0, 0x52, "UP"),
    "P": (0, 0x51, "DOWN"),
    "K": (0, 0x50, "LEFT"),
    "M": (0, 0x4F, "RIGHT"),
    "G": (0, 0x4A, "HOME"),
    "O": (0, 0x4D, "END"),
    "I": (0, 0x4B, "PGUP"),
    "Q": (0, 0x4E, "PGDN"),
    "R": (0, 0x49, "INSERT"),
    "S": (0, 0x4C, "DELETE"),
    ";": (0, 0x3A, "F1"),
    "<": (0, 0x3B, "F2"),
    "=": (0, 0x3C, "F3"),
    ">": (0, 0x3D, "F4"),
    "?": (0, 0x3E, "F5"),
    "@": (0, 0x3F, "F6"),
    "A": (0, 0x40, "F7"),
}

# Consumer media keys for F9-F11
MEDIA_MAP = {
    "C": (0x00EA, "VOL-"),
    "D": (0x00E9, "VOL+"),
    "\x85": (0x00CD, "PLAY/PAUSE"),  # F11
}

stop_event = threading.Event()


def reader_thread(ser: serial.Serial) -> None:
    while not stop_event.is_set():
        try:
            line = ser.readline()
            if not line:
                continue
            text = line.decode("utf-8", errors="replace").strip()
            if text.startswith("STATE:"):
                state = text.split(":", 1)[1]
                print(f"\n[ESP32 Bluetooth] {state}")
            elif "Advertising" in text or "connected" in text.lower() or "disconnected" in text.lower() or "Clearing" in text:
                print(f"\n[ESP32] {text}")
        except serial.SerialException:
            break


def send_cmd(ser: serial.Serial, cmd: str) -> None:
    ser.write((cmd + "\n").encode("ascii"))
    ser.flush()


def main() -> None:
    print(f"Opening {PORT} at {BAUD} baud...")
    try:
        ser = serial.Serial(PORT, BAUD, timeout=0.1)
    except Exception as exc:
        print(f"Failed to open {PORT}: {exc}")
        return

    # Gentle reset so ESP32 boots cleanly into BLE HID mode
    ser.dtr = False
    ser.rts = True
    time.sleep(0.12)
    ser.rts = False
    time.sleep(0.4)

    t = threading.Thread(target=reader_thread, args=(ser,), daemon=True)
    t.start()

    print(__doc__)
    send_cmd(ser, "S")

    try:
        while True:
            ch = msvcrt.getwch()

            # Ctrl+] quits cleanly
            if ch == "\x1d":
                print("\nQuitting... releasing all keys.")
                send_cmd(ser, "R")
                break

            # Extended key prefix (arrows, nav, function keys)
            if ch in ("\x00", "\xe0"):
                ext = msvcrt.getwch()
                if ext == "B":  # F8: status
                    send_cmd(ser, "S")
                elif ext == "\x86":  # F12: clear bonds
                    print("\n[Bridge] Clearing Bluetooth bonds...")
                    send_cmd(ser, "B")
                elif ext in MEDIA_MAP:
                    usage, label = MEDIA_MAP[ext]
                    send_cmd(ser, f"C {usage:X}")
                    print(f"[{label}]", end=" ", flush=True)
                elif ext in EXT_MAP:
                    mod, code, label = EXT_MAP[ext]
                    send_cmd(ser, f"T {mod:X} {code:X}")
                    print(f"[{label}]", end=" ", flush=True)
                continue

            # Ctrl+A .. Ctrl+Z (1..26), excluding Tab(9), Enter(13), Backspace(8)
            code_pt = ord(ch)
            if 1 <= code_pt <= 26 and ch not in ("\b", "\t", "\r", "\n"):
                letter = chr(ord("a") + code_pt - 1)
                hid_code = 0x04 + (code_pt - 1)
                send_cmd(ser, f"T {MOD_LCTRL:X} {hid_code:X}")
                print(f"[Ctrl+{letter.upper()}]", end=" ", flush=True)
                continue

            # Regular keys
            if ch in ASCII_MAP:
                mod, hid_code = ASCII_MAP[ch]
                send_cmd(ser, f"T {mod:X} {hid_code:X}")
                if ch == "\r":
                    print("")
                elif ch == "\b":
                    print("\b \b", end="", flush=True)
                elif ch == "\x1b":
                    print("[ESC]", end=" ", flush=True)
                else:
                    print(ch, end="", flush=True)
    except KeyboardInterrupt:
        send_cmd(ser, "R")
    finally:
        stop_event.set()
        time.sleep(0.1)
        ser.close()


if __name__ == "__main__":
    main()
