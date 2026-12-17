"""Build the launcher firmware for the Lichuang ESP32-S3 board.

Runs source.py prepare (unless --no-prepare), then Xiaozhi's own build script with
the board, OTA name and language from upstream.conf, and copies the flash images
to --out.

Usage (inside an ESP-IDF environment, or through build.cmd):
  python build.py [--src DIR] [--out DIR] [--no-prepare] [--zip FILE] [-- <arguments for Xiaozhi's build.py>]

Examples:
  python build.py                          firmware/ from the pinned Xiaozhi release
  python build.py --zip dist/xiaozhi-v2.6.0_lichuang-dev.zip
  python build.py -- --list-boards         an argument for Xiaozhi's build.py
"""
import argparse
import hashlib
import pathlib
import shutil
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import source

# Path inside Xiaozhi's build directory -> name in --out.
IMAGES = [
    "xiaozhi.bin",
    "merged-binary.bin",
    "flash_args",
    "bootloader/bootloader.bin",
    "partition_table/partition-table.bin",
    "ota_data_initial.bin",
    "generated_assets.bin",
]


def describe(binary, tree, conf):
    """What the application image says about itself, plus the Xiaozhi release under it.

    The strings come from the application descriptor at the start of the image
    (esp_app_desc_t): version, build time and date, ESP-IDF version.
    """
    data = binary.read_bytes()[0x20:0x120]

    def text(start, size):
        return data[start:start + size].split(b"\0")[0].decode("ascii", "replace")

    base = source.base_commit(tree, conf)
    tag = source.git("describe", "--tags", "--exact-match", base, cwd=tree, check=False) or "no tag"
    return [
        ("Xiaozhi", f"{text(16, 32)} ({tag} {base[:10]})"),
        ("Board", f"{conf['BOARD']} as {conf['BOARD_NAME']}, {conf['LANGUAGE']}"),
        ("ESP-IDF", text(112, 32)),
        ("Built", f"{text(96, 16)} {text(80, 16)}"),
    ]


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--src", help="Xiaozhi working directory (default: see source.py)")
    parser.add_argument("--out", type=pathlib.Path, default=source.ROOT / "firmware",
                        help="where the flash images go (default: firmware/)")
    parser.add_argument("--no-prepare", action="store_true", help="use the working directory as it is")
    parser.add_argument("--zip", type=pathlib.Path, help="also pack the images into this zip file")
    parser.add_argument("extra", nargs="*", help="arguments for Xiaozhi's build.py, after --")
    args = parser.parse_args()

    conf = source.load_conf()
    if not args.no_prepare:
        command = [sys.executable, str(source.ROOT / "tools" / "source.py"), "prepare"]
        if args.src:
            command += ["--dir", args.src]
        if subprocess.run(command, cwd=source.ROOT).returncode:
            sys.exit(1)
    src = source.working_dir(args.src)
    if not (src / "scripts" / "build.py").is_file():
        sys.exit(f"{src} does not hold the Xiaozhi sources")

    command = [sys.executable, "scripts/build.py", conf["BOARD"],
               "--name", conf["BOARD_NAME"], "--language", conf["LANGUAGE"], *args.extra]
    print(f"+ cd {src} && {' '.join(command)}", flush=True)
    if subprocess.run(command, cwd=src).returncode:
        sys.exit("The build failed.")

    args.out = args.out.resolve()
    args.out.mkdir(parents=True, exist_ok=True)
    for name in [*IMAGES, "SHA256SUMS"]:
        target = args.out / pathlib.Path(name).name
        if target.is_file():
            target.unlink()
    sums = []
    for name in IMAGES:
        origin = src / "build" / name
        if not origin.is_file():
            sys.exit(f"{origin} is missing after the build")
        target = args.out / origin.name
        shutil.copy2(origin, target)
        print(f"  {target.stat().st_size:>10,} bytes  {target.name}")

    # The firmware folder is flat, while flash_args names the files where they sit in
    # the build directory. Point it at the flat names, so that "esptool ... write-flash
    # @flash_args" works inside the folder.
    lines = []
    for line in (args.out / "flash_args").read_text(encoding="utf-8").splitlines():
        parts = line.split()
        if parts and not parts[0].startswith("--"):
            parts[1] = pathlib.Path(parts[1]).name
        lines.append(" ".join(parts))
    (args.out / "flash_args").write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")

    for name in IMAGES:
        target = args.out / pathlib.Path(name).name
        sums.append(f"{hashlib.sha256(target.read_bytes()).hexdigest()}  {target.name}")
    (args.out / "SHA256SUMS").write_text("\n".join(sums) + "\n", encoding="utf-8", newline="\n")
    info = describe(args.out / "xiaozhi.bin", src, conf)
    (args.out / "BUILD_INFO").write_text("".join(f"{key + ':':12}{value}\n" for key, value in info),
                                         encoding="utf-8", newline="\n")
    for key, value in info:
        print(f"  {key + ':':12}{value}")
    print(f"firmware: {args.out}")
    if args.zip:
        args.zip = args.zip.resolve()
        args.zip.parent.mkdir(parents=True, exist_ok=True)
        shutil.make_archive(str(args.zip.with_suffix("")), "zip", root_dir=args.out.parent, base_dir=args.out.name)
        print(f"zip: {args.zip}")


if __name__ == "__main__":
    main()
