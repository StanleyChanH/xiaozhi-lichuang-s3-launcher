"""Publish a launcher release: record the Xiaozhi version, tag it, upload the firmware.

Usage:
  python release.py --tag TAG --image IMAGE --zip FILE --run-url URL [--sums FILE]
                    [--dry-run] [--github-step-summary FILE]

The CI runs this after a build succeeded (sync.yml). upstream.conf gets the Xiaozhi tag
and commit and the ESP-IDF image; when that changes the file, it is committed and pushed
to the default branch. Then the tag <xiaozhi tag>-launcher.<n> is created, n being one more
than the number of launcher releases of that Xiaozhi version, and a GitHub release with
the firmware zip is published.

Needs the gh command, logged in through GH_TOKEN (GitHub runners are).
"""
import argparse
import os
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import source

# Used only when the machine has no git identity of its own.
IDENTITY = {
    "GIT_AUTHOR_NAME": "github-actions[bot]",
    "GIT_AUTHOR_EMAIL": "41898282+github-actions[bot]@users.noreply.github.com",
    "GIT_COMMITTER_NAME": "github-actions[bot]",
    "GIT_COMMITTER_EMAIL": "41898282+github-actions[bot]@users.noreply.github.com",
}

# Name of the file in the firmware folder, where it goes, and what it is.
FILES = [
    ("xiaozhi.bin", "0x20000", "应用程序（约 3 MB）"),
    ("bootloader.bin", "0x0", "与官方固件相同，一般不用重烧"),
    ("partition-table.bin", "0x8000", "与官方固件相同"),
    ("ota_data_initial.bin", "0xd000", "让 bootloader 从 ota_0 分区启动"),
    ("generated_assets.bin", "0x800000", "语音提示音等资源"),
    ("merged-binary.bin", "0x0", "以上文件合并成一个。**写到 0x0 会连带擦掉 0x9000 处的 NVS（Wi-Fi 配置等）**"),
]


def run(*command, env=None):
    result = subprocess.run(command, cwd=source.ROOT, env=env, check=False)
    if result.returncode:
        sys.exit(f"'{' '.join(command)}' failed ({result.returncode})")
    return result


def say(dry_run, text):
    print(("[dry run] " if dry_run else "") + text, flush=True)


def git(*args, env=None, capture=False):
    if capture:
        result = subprocess.run(["git", *args], cwd=source.ROOT, env=env, check=False,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                                encoding="utf-8", errors="replace")
        if result.returncode:
            sys.exit(f"'git {' '.join(args)}' failed: {result.stderr.strip()}")
        return result.stdout.strip()
    return run("git", *args, env=env)


def gh(*args):
    result = subprocess.run(["gh", *args], cwd=source.ROOT, check=False,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                            encoding="utf-8", errors="replace")
    if result.returncode:
        sys.exit(f"'gh {' '.join(args)}' failed: {result.stderr.strip()}")
    return result.stdout.strip()


def upstream_commit(conf, tag):
    """The commit a Xiaozhi tag points to, an annotated tag included."""
    direct = peeled = None
    for line in git("ls-remote", conf["XIAOZHI_REPO"], f"refs/tags/{tag}", f"refs/tags/{tag}^{{}}",
                    capture=True).splitlines():
        sha, _, ref = line.partition("\t")
        if ref.endswith("^{}"):
            peeled = sha
        else:
            direct = sha
    commit = peeled or direct
    if not commit:
        sys.exit(f"Xiaozhi has no tag {tag}")
    return commit


def notes(tag, upstream, run_url, sums, info, repository):
    lines = [
        f"基于小智 [{tag}](https://github.com/{upstream}/releases/tag/{tag}) 的立创实战派 ESP32-S3 "
        f"启动器固件，由 [CI 编译]({run_url})。",
    ]
    if info and info.is_file():
        lines += ["", "固件信息（`firmware/BUILD_INFO` 里也有）：", ""]
        for line in info.read_text(encoding="utf-8").splitlines():
            key, _, value = line.partition(":")
            if value.strip():
                lines.append(f"- {key.strip()}：`{value.strip()}`")
    lines += [
        "",
        "## 烧录",
        "",
        "解压后得到 `firmware` 目录。只更新应用程序、保留 Wi-Fi 配置（推荐）：",
        "",
        "```",
        "esptool --chip esp32s3 --port COM4 --baud 921600 write-flash 0x20000 firmware/xiaozhi.bin 0xd000 firmware/ota_data_initial.bin",
        "```",
        "",
        "全部烧写（bootloader、分区表、应用程序、资源，同样保留 Wi-Fi 配置）：",
        "",
        "```",
        "cd firmware",
        "esptool --chip esp32s3 --port COM4 --baud 921600 write-flash @flash_args",
        "```",
        "",
        "| 文件 | 烧录地址 | 说明 |",
        "| --- | --- | --- |",
        *(f"| `{name}` | {offset} | {about} |" for name, offset, about in FILES),
        "",
        "操作方法和功能列表见 [README](https://github.com/" + repository + "#readme)。",
    ]
    if sums:
        lines += ["", "## SHA256", "", "| 文件 | SHA256 |", "| --- | --- |"]
        for line in sums.read_text(encoding="utf-8").splitlines():
            digest, _, name = line.partition("  ")
            lines.append(f"| `{name}` | `{digest}` |")
    return "\n".join(lines) + "\n"


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--tag", required=True, help="the Xiaozhi release, for example v2.6.0")
    parser.add_argument("--image", required=True, help="the ESP-IDF image that built it")
    parser.add_argument("--zip", type=pathlib.Path, required=True, help="the firmware zip to upload")
    parser.add_argument("--sums", type=pathlib.Path, help="SHA256SUMS of the firmware, for the release notes")
    parser.add_argument("--info", type=pathlib.Path, help="BUILD_INFO of the firmware, for the release notes")
    parser.add_argument("--run-url", required=True, help="the workflow run that built the firmware")
    parser.add_argument("--dry-run", action="store_true", help="print what would happen, change nothing")
    parser.add_argument("--github-step-summary", help="also append the release link to this file")
    args = parser.parse_args()

    conf = source.load_conf()
    commit = upstream_commit(conf, args.tag)
    # git config exits with 1 when no identity is configured, as on the runners.
    identified = subprocess.run(["git", "config", "--get", "user.email"], cwd=source.ROOT, check=False,
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0
    env = dict(os.environ) if identified else {**os.environ, **IDENTITY}

    before = source.CONF.read_text(encoding="utf-8").splitlines()
    updates = {"XIAOZHI_TAG": args.tag, "XIAOZHI_COMMIT": commit, "IDF_IMAGE": args.image}
    if not args.dry_run:
        source.save_conf(updates)
    if [key for key, value in updates.items() if f"{key}={value}" not in before]:
        say(args.dry_run, f"commit upstream.conf: Sync Xiaozhi {args.tag}")
        if not args.dry_run:
            git("add", "upstream.conf")
            git("commit", "--quiet", "-m", f"Sync Xiaozhi {args.tag}", "-m",
                f"Xiaozhi {conf['XIAOZHI_TAG']} -> {args.tag}, built and released by the version sync.", env=env)
        say(args.dry_run, "push main")
        if not args.dry_run:
            git("push", "origin", "HEAD:main")

    existing = git("tag", "--list", f"{args.tag}-launcher.*", capture=True).split()
    revision = 1
    while f"{args.tag}-launcher.{revision}" in existing:
        revision += 1
    name = f"{args.tag}-launcher.{revision}"
    say(args.dry_run, f"tag {name}")
    if not args.dry_run:
        git("tag", name, "HEAD")
        git("push", "origin", name)

    repository = os.environ.get("GITHUB_REPOSITORY") or "/".join(
        git("remote", "get-url", "origin", capture=True).rstrip("/").removesuffix(".git").split("/")[-2:])
    path = source.ROOT / ".work" / "release-notes.md"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(notes(args.tag, source.upstream_slug(conf), args.run_url, args.sums, args.info, repository),
                    encoding="utf-8", newline="\n")
    say(args.dry_run, f"release {name} with {args.zip}")
    if not args.dry_run:
        if subprocess.run(["gh", "release", "view", name], cwd=source.ROOT, check=False,
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
            gh("release", "upload", name, str(args.zip), "--clobber")
            gh("release", "edit", name, "--notes-file", str(path))
        else:
            gh("release", "create", name, str(args.zip), "--title", name, "--notes-file", str(path))
        url = gh("release", "view", name, "--json", "url", "--jq", ".url")
        print(url)
        if args.github_step_summary:
            with open(args.github_step_summary, "a", encoding="utf-8", newline="\n") as file:
                file.write(f"Release [{name}]({url})\n")


if __name__ == "__main__":
    main()
