"""Flash the firmware to the board through its USB-Serial/JTAG port.

The flash layout is read from <build>/flash_args, the list `idf.py flash` uses as
well: bootloader @0x0, partition table @0x8000, otadata @0xd000, application @0x20000,
assets @0x800000. NVS (0x9000) is never touched, so the Wi-Fi settings survive.

Usage:
  python -I flash.py [--build DIR] [--port COM4] [--baud 921600] [--only OFFSET]... [--no-reset]

Examples:
  python -I flash.py --only 0x20000 --only 0xd000   # application only
  python -I flash.py                                # everything in the build directory
  python -I flash.py --build Downloads/fw           # a release downloaded from GitHub

Needs esptool in this Python (pip install esptool, or an ESP-IDF command prompt).
"""
import argparse
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_BUILD = ROOT / "firmware"


def read_flash_args(path):
    """Returns (esptool_options, [(offset, file), ...])."""
    options, files = [], []
    for line in path.read_text(encoding="utf-8").splitlines():
        parts = line.split()
        if not parts:
            continue
        if parts[0].startswith("--"):
            options.extend(parts)
        else:
            files.append((parts[0], parts[1]))
    return options, files


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--build", type=pathlib.Path, default=DEFAULT_BUILD)
    parser.add_argument("--port", default="COM4")
    parser.add_argument("--baud", type=int, default=921600)
    parser.add_argument("--only", action="append", default=[],
                        help="flash only this offset (repeatable), e.g. 0x20000")
    parser.add_argument("--no-reset", action="store_true",
                        help="leave the chip in the reset state instead of rebooting")
    args = parser.parse_args()

    options, files = read_flash_args(args.build / "flash_args")
    if args.only:
        files = [entry for entry in files if entry[0] in args.only]
        missing = sorted(set(args.only) - {entry[0] for entry in files})
        if missing:
            sys.exit(f"Unknown offset(s) {missing}; flash_args has "
                     f"{[entry[0] for entry in files]}")
    for offset, name in files:
        size = (args.build / name).stat().st_size
        print(f"  {offset:>9}  {size:>10,} bytes  {name}")

    command = [
        sys.executable, "-I", "-m", "esptool",
        "--chip", "esp32s3", "--port", args.port, "--baud", str(args.baud),
        "--before", "default-reset",
        "--after", "no-reset" if args.no_reset else "hard-reset",
        "write-flash", *options,
    ]
    for offset, name in files:
        command += [offset, str(args.build / name)]
    result = subprocess.run(command)
    print(f"flash_exit={result.returncode}")
    sys.exit(result.returncode)


if __name__ == "__main__":
    main()
