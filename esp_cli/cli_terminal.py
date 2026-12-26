"""Minimal unbuffered serial CLI terminal for ESP32 on Windows."""

import ctypes
import msvcrt
import sys
import threading
import time
import serial


def enable_windows_ansi() -> None:
    """Enable VT100 ANSI escape processing in Windows cmd.exe / Terminal."""
    try:
        kernel32 = ctypes.windll.kernel32
        handle = kernel32.GetStdHandle(-11)  # STD_OUTPUT_HANDLE
        mode = ctypes.c_uint32()
        if kernel32.GetConsoleMode(handle, ctypes.byref(mode)):
            kernel32.SetConsoleMode(handle, mode.value | 0x0004)
    except Exception:
        pass


def reset_esp32(ser: serial.Serial) -> None:
    """Pulse EN (RTS) low for 120 ms with GPIO0 (DTR) released for normal boot."""
    ser.dtr = False
    ser.rts = True
    time.sleep(0.12)
    ser.rts = False


def reader_loop(ser: serial.Serial, stop_event: threading.Event) -> None:
    """Stream raw serial bytes immediately to stdout without line buffering."""
    while not stop_event.is_set():
        try:
            waiting = ser.in_waiting
            data = ser.read(waiting if waiting > 0 else 1)
            if data:
                text = data.decode("utf-8", errors="replace")
                sys.stdout.write(text)
                sys.stdout.flush()
        except serial.SerialException as exc:
            if not stop_event.is_set():
                sys.stdout.write(f"\r\n[Serial disconnected: {exc}]\r\n")
                sys.stdout.flush()
                stop_event.set()
            break


def main() -> int:
    port = sys.argv[1] if len(sys.argv) > 1 else "COM10"
    baud = int(sys.argv[2]) if len(sys.argv) > 2 else 115200

    enable_windows_ansi()

    ser = serial.Serial()
    ser.port = port
    ser.baudrate = baud
    ser.timeout = 0.05
    ser.dtr = False
    ser.rts = False

    try:
        ser.open()
    except serial.SerialException as exc:
        print(f"Could not open {port}: {exc}")
        print("Make sure no other terminal, monitor, or VS Code Serial Monitor is using this port.")
        return 1

    print(f"Connected to {port} at {baud} baud. Press Ctrl+] to quit.")
    reset_esp32(ser)

    stop_event = threading.Event()
    rx_thread = threading.Thread(target=reader_loop, args=(ser, stop_event), daemon=True)
    rx_thread.start()

    try:
        while not stop_event.is_set():
            if not msvcrt.kbhit():
                time.sleep(0.01)
                continue
            ch = msvcrt.getwch()
            if ch == "\x1d":  # Ctrl+]
                break
            if ch in ("\x00", "\xe0"):
                msvcrt.getwch()  # Consume extended key (arrows/F-keys)
                continue
            ser.write(ch.encode("utf-8", errors="replace"))
    except (KeyboardInterrupt, serial.SerialException):
        pass
    finally:
        stop_event.set()
        ser.close()
        print("\nClosed serial connection.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
