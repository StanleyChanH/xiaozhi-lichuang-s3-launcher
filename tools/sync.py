"""The version sync of the CI: is there a new Xiaozhi release, and what then.

Usage:
  python sync.py check [--ref TAG] --github-output FILE     outputs run, latest and image
  python sync.py report-failure --tag TAG --run-url URL
  python sync.py close-issues --tag TAG

check takes the Xiaozhi tag from --ref, else from $XIAOZHI_REF (what the workflow
passes for a manual run), else it asks for the latest release. A manual run always
builds; a scheduled one only when the latest release is not the one in upstream.conf.

Needs the gh command, logged in through GH_TOKEN (GitHub runners are).
"""
import argparse
import base64
import os
import re
import subprocess
import sys
import pathlib

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import source

LABEL = "xiaozhi-sync"
IMAGE_RE = re.compile(r"espressif/idf:[^\s'\"]+")


def gh(*args, check=True):
    result = subprocess.run(["gh", *args], check=False,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                            encoding="utf-8", errors="replace")
    if check and result.returncode:
        sys.exit(f"'gh {' '.join(args)}' failed: {result.stderr.strip()}")
    return result.stdout.strip()


def upstream_image(repo, tag, fallback):
    """The ESP-IDF image Xiaozhi's own CI builds with at this tag; fallback if it does not say."""
    content = gh("api", f"repos/{repo}/contents/.github/workflows/build.yml?ref={tag}", "--jq", ".content")
    match = IMAGE_RE.search(base64.b64decode(content).decode("utf-8", "replace"))
    return match.group(0) if match else fallback


def check(args):
    conf = source.load_conf()
    repo = source.upstream_slug(conf)
    manual = os.environ.get("EVENT_NAME") == "workflow_dispatch"
    tag = args.ref or os.environ.get("XIAOZHI_REF") or gh("api", f"repos/{repo}/releases/latest", "--jq", ".tag_name")
    fields = {
        "run": "true" if manual or tag != conf["XIAOZHI_TAG"] else "false",
        "latest": tag,
        "image": upstream_image(repo, tag, conf["IDF_IMAGE"]),
    }
    for key, value in fields.items():
        print(f"{key}={value}")
    if args.github_output:
        with open(args.github_output, "a", encoding="utf-8", newline="\n") as file:
            for key, value in fields.items():
                file.write(f"{key}={value}\n")


def report_failure(args):
    body = f"""CI 在把启动器套到小智 **{args.tag}** 上时失败了：[运行记录]({args.run_url})。

多半是小智改了补丁涉及的文件（`main.cc`、`application.cc`、`Kconfig.projbuild`、`main/CMakeLists.txt`、`boards/common/board.h`、`lichuang_dev_board.cc`），或者新版本编译不过。在本地处理：

```
git pull
python tools/source.py prepare --ref {args.tag}     # 停在冲突的地方
git status                                        # 在工作目录里解决冲突
git add -A && git am --continue
tools\\build.cmd                                   # 确认能编译
python tools/source.py export
git commit -am "Sync Xiaozhi {args.tag}" && git push
```

然后在 Actions 里手动运行一次 **Sync Xiaozhi version**（保持勾选 publish）来发布固件；发布成功后这个 Issue 会自动关闭。
"""
    gh("label", "create", LABEL, "--color", "C62828", "--description", "The Xiaozhi version sync needs a hand", check=False)
    earlier = gh("issue", "list", "--label", LABEL, "--state", "open", "--json", "number", "--jq", ".[0].number")
    if earlier:
        print(gh("issue", "comment", earlier, "--body", body))
    else:
        print(gh("issue", "create", "--title", f"小智 {args.tag}：版本同步需要手动处理",
                 "--label", LABEL, "--body", body))


def close_issues(args):
    for number in gh("issue", "list", "--label", LABEL, "--state", "open", "--json", "number", "--jq", ".[].number").split():
        print(gh("issue", "close", number, "--comment", f"小智 {args.tag} 已编译通过并发布。"))


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    commands = parser.add_subparsers(dest="command", required=True)

    check_parser = commands.add_parser("check", help="compare the latest Xiaozhi release with upstream.conf")
    check_parser.add_argument("--ref", help="look at this Xiaozhi tag instead of the latest release")
    check_parser.add_argument("--github-output", help="also append the values to this file")

    failure_parser = commands.add_parser("report-failure", help="open, or comment on, the issue for a failed sync")
    failure_parser.add_argument("--tag", required=True)
    failure_parser.add_argument("--run-url", required=True)

    close_parser = commands.add_parser("close-issues", help="close the issues of failed syncs")
    close_parser.add_argument("--tag", required=True)

    args = parser.parse_args()
    {"check": check, "report-failure": report_failure, "close-issues": close_issues}[args.command](args)


if __name__ == "__main__":
    main()
