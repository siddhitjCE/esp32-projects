@echo off
title ESP32 Bluetooth Keyboard Bridge (COM10)
"C:\Espressif\tools\python\v6.1.1\venv\Scripts\python.exe" "%~dp0kbd_bridge.py" COM10
echo.
pause
