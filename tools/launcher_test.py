"""Drive the launcher firmware over the serial console and collect evidence.

Usage:
  python -I launcher_test.py boot              reset, wait for the menu, screenshot it
  python -I launcher_test.py apps              open every demo app in turn: screenshot, leave
  python -I launcher_test.py bootkey           BOOT button logic (console stand-ins b / B)
  python -I launcher_test.py xiaozhi           select Xiaozhi and capture its startup
  python -I launcher_test.py send <keys> [s]   send keys once the menu is up, read for s seconds

Options:
  --out-port COM4   console output (the USB-Serial/JTAG port, which mirrors the console)
  --key-port COM3   keys to the device, and the reset line (the UART bridge)
  --out DIR  --log FILE  --dwell SECONDS  --only 3,5  --no-reset

Why two ports: the UART bridge (COM3) drops bytes on the PC side when the console streams
more than a few kilobytes, so screenshots are read from the USB port instead. Every byte
read is written to --log. A screenshot arrives as base64 JPEG between SNAPSHOT-BEGIN and
SNAPSHOT-END markers (console key 's') and is saved under --out; the CRC in the END line is
checked.
"""
import argparse
import binascii
import base64
import pathlib
import re
import sys
import time
import zlib

import serial

MENU_MARK = b"==== Launcher ===="
ITEM_RE = re.compile(r"^[ \t]+(\d+)\.[ \t]+(.+?)[ \t]*\r?$", re.M)
B64_RE = re.compile(rb"[A-Za-z0-9+/]+={0,2}")
B64_LINE_RE = re.compile(rb"[A-Za-z0-9+/]{4,76}={0,2}")
BEGIN_RE = re.compile(rb"SNAPSHOT-BEGIN (\d+)\r?\n")
END_RE = re.compile(rb"SNAPSHOT-END(?: ([0-9A-Fa-f]+))?\r?\n")

# Extra keys per menu position (1 = Xiaozhi) and how long to wait for them to take effect.
# Every app is screenshotted once before and once after these keys.
EXTRA_KEYS = {
    2: [("r", 1.0)],                 # system information: refresh
    3: [("12+34*2=", 0.8)],          # toolbox: calculator 12+34x2=80
    4: [(" ", 1.5)],                 # backlight: next test pattern
    5: [("f", 1.0), (" ", 1.0)],     # camera: next filter, freeze
    6: [(" ", 12.0)],                # recorder: record 5 s, then playback
    8: [("]", 0.5), ("]", 0.5), ("m", 2.0)],  # tone: two notes up, next mode
    10: [("t", 4.0)],                # SD card: read/write test
}
# Apps that need longer than --dwell before their first screenshot.
DWELL = {10: 6.0, 11: 14.0}          # SD card mount, Wi-Fi scan

INTERESTING_RE = re.compile(
    r"Launcher|enter '|leave '|E \(\d+\) |Guru|Backtrace|abort|Rebooting|QMI8658|Qmi8658|WifiScan|"
    r"sdmmc|SD card|Failed|W \(\d+\) (Launcher|Qmi|WifiScan|LichuangDev|CameraApp)"
)


class Console:
    """Keys go out through the UART port; output is read from the USB-Serial/JTAG port."""

    def __init__(self, key_port, out_port, baud, log_path):
        self.baud = baud
        self.out_port = out_port
        self.keys = self._open(key_port, baud)
        # Set later by start() when a separate output port is used.
        self.ser = self.keys if out_port == key_port else None
        self.log = open(log_path, "ab")  # appended: runs build on each other
        self.buffer = b""

    @staticmethod
    def _open(port, baud):
        ser = serial.Serial()
        ser.port, ser.baudrate, ser.timeout = port, baud, 0.1
        # Open with both lines de-asserted so the open() call does not reset the board.
        ser.dtr = False
        ser.rts = False
        ser.open()
        ser.reset_input_buffer()
        return ser

    def close(self):
        self.keys.close()
        if self.ser is not None and self.ser is not self.keys:
            self.ser.close()
        self.log.close()

    def start(self, reset):
        """Brings the console up, optionally resetting the board first."""
        if reset:
            # EN is driven by RTS; DTR stays high so IO0 is not pulled low (no download mode).
            self.keys.dtr = False
            self.keys.rts = True
            time.sleep(0.2)
            self.keys.rts = False
        if self.ser is not self.keys:
            if self.ser is not None:
                self.ser.close()
            # After a reset the USB device re-enumerates, so the port may be gone for a moment.
            deadline = time.time() + 20
            while True:
                try:
                    self.ser = self._open(self.out_port, self.baud)
                    break
                except serial.SerialException:
                    if time.time() >= deadline:
                        raise
                    time.sleep(0.5)
        self.buffer = b""

    def pump(self):
        chunk = self.ser.read(4096)
        if chunk:
            self.buffer += chunk
            self.log.write(chunk)
            self.log.flush()
        if self.ser is not self.keys:
            self.keys.read(4096)  # the same output comes back on the UART; discard it
        return chunk

    def wait_for(self, pattern, timeout):
        deadline = time.time() + timeout
        while True:
            if self.buffer.find(pattern) >= 0:
                return True
            if time.time() >= deadline:
                return False
            self.pump()

    def read_for(self, seconds):
        start = len(self.buffer)
        deadline = time.time() + seconds
        while time.time() < deadline:
            self.pump()
        text = self.buffer[start:]
        self.buffer = self.buffer[max(0, len(self.buffer) - 65536):]
        return text

    def send(self, keys):
        self.keys.write(keys.encode("utf-8"))
        self.keys.flush()

    def snapshot(self, path, attempts=3):
        """Occasionally a marker goes missing in the console traffic; simply try again."""
        for _ in range(attempts):
            if self._snapshot_once(path):
                return True
        return False

    def _snapshot_once(self, path):
        self.read_for(0.6)  # let the screen settle
        self.buffer = b""
        self.send("s")
        if not self.wait_for(b"SNAPSHOT-BEGIN ", 15):
            print(f"    screenshot {path.name}: no SNAPSHOT-BEGIN")
            return False
        if not self.wait_for(b"SNAPSHOT-END", 30):
            print(f"    screenshot {path.name}: no SNAPSHOT-END")
            return False
        begin = BEGIN_RE.search(self.buffer)
        body = self.buffer[begin.end():]
        body = body[:END_RE.search(body).start()]
        # Log lines from other tasks may land between the base64 lines: keep whole lines
        # that are nothing but base64 (76 characters, except for the last one).
        encoded = b"".join(token for token in (line.strip() for line in body.splitlines())
                           if B64_LINE_RE.fullmatch(token))
        try:
            data = base64.b64decode(encoded)
        except binascii.Error as error:
            print(f"    screenshot {path.name}: damaged base64 ({error})")
            return False
        expected = int(begin.group(1))
        if len(data) != expected:
            print(f"    screenshot {path.name}: got {len(data)} of {expected} bytes")
            return False
        note = ""
        crc = END_RE.search(self.buffer).group(1)
        if crc is not None:
            # The device prints esp_crc32_le(UINT32_MAX, ...), which equals this.
            computed = zlib.crc32(data, 0xFFFFFFFF) & 0xFFFFFFFF
            if int(crc) != computed:
                note = f" (CRC mismatch: sent {crc}, computed {computed})"
        path.write_bytes(data)
        print(f"    screenshot {path.name}: {len(data):,} bytes{note}")
        return not note


def show(text):
    """Print the interesting lines of a console chunk."""
    for line in text.decode("utf-8", "replace").splitlines():
        line = line.rstrip()
        if not line or B64_RE.fullmatch(line.encode("ascii", "replace")):
            continue
        if INTERESTING_RE.search(line):
            print("    " + line[:200])


def wait_menu(console, timeout, reset):
    """Bring the console up and, after a reset, wait for the menu text.

    Without a reset the menu is already on screen but its text was printed earlier, so
    the item list is unknown and only Xiaozhi (position 1) is reported.
    """
    console.start(reset)
    if not reset:
        console.read_for(0.5)
        return [(1, "小智 AI")]
    if not console.wait_for(MENU_MARK, timeout):
        print("ERROR: the launcher menu did not appear")
        return []
    mark = console.buffer.find(MENU_MARK)
    console.read_for(2.0)
    # The whole menu usually arrives in the same chunk as its mark: start at the mark.
    text = console.buffer[mark:]
    show(text)
    return [(int(m.group(1)), m.group(2))
            for m in ITEM_RE.finditer(text.decode("utf-8", "replace"))]


def run_boot(console, out, args):
    wait_menu(console, args.timeout, not args.no_reset)
    console.snapshot(out / "menu.jpg")
    return 0


def run_apps(console, out, args):
    items = wait_menu(console, args.timeout, not args.no_reset)
    if not items:
        return 1
    console.snapshot(out / "menu.jpg")
    wanted = None
    if args.only:
        wanted = {int(part) for part in args.only.split(",")}
    failures = 0
    for number, name in items[1:]:
        if wanted is not None and number not in wanted:
            continue
        print(f"\n== {number}. {name}")
        console.buffer = b""  # forget earlier "enter" lines
        console.send(str(number))
        if not console.wait_for(b"enter '", 6):
            print(f"ERROR: '{name}' did not start")
            failures += 1
            continue
        show(console.read_for(DWELL.get(number, args.dwell)))
        console.snapshot(out / f"{number:02d}_a.jpg")
        for keys, wait in EXTRA_KEYS.get(number, []):
            console.send(keys)
            console.read_for(wait)
        if number in EXTRA_KEYS:
            console.snapshot(out / f"{number:02d}_b.jpg")
        console.buffer = b""
        console.send("q")
        if not console.wait_for(b"leave '", 6):
            print(f"ERROR: '{name}' did not exit")
            failures += 1
            continue
        show(console.read_for(1.0))
    print("\n== back at the menu")
    console.snapshot(out / "menu_again.jpg")
    return failures


def run_bootkey(console, out, args):
    """Exercise the BOOT button logic through the console stand-ins b (click) and B (hold)."""
    items = wait_menu(console, args.timeout, not args.no_reset)
    if len(items) < 3:
        return 1
    # Three clicks move the highlight from Xiaozhi (1) to item 4; a long press confirms.
    console.send("bbb")
    console.read_for(0.8)
    console.snapshot(out / "button_highlight.jpg")
    console.buffer = b""
    console.send("B")
    if not console.wait_for(b"enter '", 6):
        print("ERROR: the BOOT long press did not open the highlighted app")
        return 1
    entered = re.search(rb"enter '([^']*)'", console.buffer).group(1).decode("utf-8", "replace")
    print(f"    BOOT long press opened: {entered}")
    if entered != items[3][1]:
        print(f"ERROR: expected {items[3][1]}")
        return 1
    console.read_for(1.0)
    console.buffer = b""
    console.send("B")
    if not console.wait_for(b"leave '", 6):
        print("ERROR: the BOOT long press did not leave the app")
        return 1
    print("    BOOT long press left the app")
    return 0


def run_xiaozhi(console, out, args):
    items = wait_menu(console, args.timeout, not args.no_reset)
    if not items:
        return 1
    console.send("1")
    show(console.read_for(args.dwell))
    if args.screenshot:
        console.snapshot(out / "xiaozhi.jpg")
    return 0


def run_send(console, out, args):
    wait_menu(console, args.timeout, not args.no_reset)
    console.send(args.keys)
    show(console.read_for(args.seconds))
    if args.screenshot:
        console.snapshot(out / "after_send.jpg")
    return 0


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("scenario", choices=["boot", "apps", "bootkey", "xiaozhi", "send"])
    parser.add_argument("keys", nargs="?", help="scenario 'send': keys to send")
    parser.add_argument("seconds", nargs="?", type=float, default=5.0)
    parser.add_argument("--out-port", default="COM4")
    parser.add_argument("--key-port", default="COM3")
    parser.add_argument("--baud", type=int, default=115200)
    parser.add_argument("--out", type=pathlib.Path,
                        default=pathlib.Path(__file__).resolve().parent.parent / "out" / "screenshots")
    parser.add_argument("--log", type=pathlib.Path,
                        default=pathlib.Path(__file__).resolve().parent.parent / "out" / "logs"
                        / "launcher-test.log")
    parser.add_argument("--dwell", type=float, default=5.0)
    parser.add_argument("--timeout", type=float, default=25.0)
    parser.add_argument("--only")
    parser.add_argument("--no-reset", action="store_true", help="do not reset the board first")
    parser.add_argument("--screenshot", action="store_true", help="scenario 'send': screenshot after")
    args = parser.parse_args()

    args.out.mkdir(parents=True, exist_ok=True)
    args.log.parent.mkdir(parents=True, exist_ok=True)
    console = Console(args.key_port, args.out_port, args.baud, args.log)
    try:
        if args.scenario == "boot":
            result = run_boot(console, args.out, args)
        elif args.scenario == "apps":
            result = run_apps(console, args.out, args)
        elif args.scenario == "bootkey":
            result = run_bootkey(console, args.out, args)
        elif args.scenario == "xiaozhi":
            result = run_xiaozhi(console, args.out, args)
        else:
            if args.keys is None:
                sys.exit("scenario 'send' needs the keys to send")
            result = run_send(console, args.out, args)
    finally:
        console.close()
    print(f"log: {args.log}")
    sys.exit(result or 0)


if __name__ == "__main__":
    main()
