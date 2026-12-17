"""Capture the boot log from a serial port, optionally resetting an ESP32 board first.

Usage:
  python -I serial_monitor.py <PORT> <baud> <seconds> [--reset]
"""
import sys
import time

import serial

sys.stdout.reconfigure(encoding="utf-8", errors="replace")


def main():
    port, baud, seconds = sys.argv[1], int(sys.argv[2]), float(sys.argv[3])
    do_reset = "--reset" in sys.argv[4:]
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = baud
    ser.timeout = 0.2
    # Open with both lines de-asserted so the auto-download circuit leaves EN and IO0 high.
    ser.dtr = False
    ser.rts = False
    ser.open()
    if do_reset:
        # Same idea as esptool's hard reset: pulse EN (via RTS) low while IO0 (via DTR) stays high.
        ser.dtr = False
        ser.rts = True
        time.sleep(0.2)
        ser.rts = False
        ser.reset_input_buffer()
        print(f"[{port}] reset pulse sent, capturing {seconds:.0f}s ...")
    else:
        ser.reset_input_buffer()
        print(f"[{port}] capturing {seconds:.0f}s (no reset) ...")
    end = time.time() + seconds
    total = 0
    while time.time() < end:
        chunk = ser.read(4096)
        if chunk:
            total += len(chunk)
            sys.stdout.write(chunk.decode("utf-8", "replace"))
            sys.stdout.flush()
    ser.close()
    print(f"\n[{port}] captured {total} bytes")


if __name__ == "__main__":
    main()
