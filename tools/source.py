"""Put the launcher on top of a Xiaozhi release, and take changes back out.

The Xiaozhi sources are not part of this repository. "prepare" checks the release
named in upstream.conf out into a working directory, applies the patches in
patches/ with git am (3-way merge) and copies overlay/ over the result. "export"
is the way back: it copies the changes made under the overlay directories to
overlay/, makes patches/ from the commits on top of the release, and updates
upstream.conf.

Usage:
  python source.py prepare [--ref TAG] [--dir DIR] [--force]
  python source.py export [--dir DIR]
  python source.py info [--github-output FILE]

The working directory is --dir, else $XIAOZHI_SRC, else ../xiaozhi-esp32 next to
this repository. Keep it on a path without non-ASCII characters: the xtensa
toolchain cannot handle them inside its response files.
"""
import argparse
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
CONF = ROOT / "upstream.conf"
PATCHES = ROOT / "patches"
OVERLAY = ROOT / "overlay"
IMAGE_RE = re.compile(r"espressif/idf:[^\s'\"]+")
EXCLUDE_MARK = "# The entries below are written by tools/source.py"


def load_conf():
    """The KEY=VALUE lines of upstream.conf."""
    values = {}
    for line in CONF.read_text(encoding="utf-8").splitlines():
        key, sep, value = line.partition("=")
        if sep and not key.lstrip().startswith("#"):
            values[key.strip()] = value.strip()
    return values


def save_conf(changes):
    """Replaces the values of the given keys; comments and the order of the lines stay."""
    lines = CONF.read_text(encoding="utf-8").splitlines()
    for key, value in changes.items():
        for index, line in enumerate(lines):
            name, sep, _ = line.partition("=")
            if sep and name.strip() == key:
                lines[index] = f"{key}={value}"
                break
        else:
            sys.exit(f"upstream.conf has no line for {key}")
    CONF.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")


def working_dir(given=None):
    """The Xiaozhi working directory: the argument, $XIAOZHI_SRC, or ../xiaozhi-esp32."""
    path = pathlib.Path(given or os.environ.get("XIAOZHI_SRC") or ROOT.parent / "xiaozhi-esp32")
    if not path.is_absolute():
        path = pathlib.Path.cwd() / path
    return path.resolve()


def upstream_slug(conf):
    """'78/xiaozhi-esp32' for 'https://github.com/78/xiaozhi-esp32.git'."""
    url = conf["XIAOZHI_REPO"].rstrip("/").removesuffix(".git")
    return "/".join(url.split("/")[-2:])


def git(*args, cwd, check=True):
    result = subprocess.run(["git", *args], cwd=cwd, check=False,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if check and result.returncode:
        sys.stderr.write(result.stderr.decode("utf-8", "replace"))
        raise SystemExit(f"'git {' '.join(args)}' failed in {cwd}")
    return result.stdout.decode("utf-8", "replace").strip()


def git_path(tree, name):
    """A file inside the .git directory of the working directory."""
    path = pathlib.Path(git("rev-parse", "--git-path", name, cwd=tree))
    return path if path.is_absolute() else tree / path


def overlay_dirs(conf):
    return conf["OVERLAY_DIRS"].split()


def files_under(base, root):
    """The files below base, as paths relative to root."""
    return sorted(p.relative_to(root).as_posix() for p in base.rglob("*") if p.is_file()) if base.is_dir() else []


def replace_tree(source, target):
    if target.is_dir():
        shutil.rmtree(target)
    shutil.copytree(source, target)


def same_file(one, other):
    """Equal contents, line endings aside: git converts them on Windows."""
    def read(path):
        return path.read_bytes().replace(b"\r\n", b"\n")
    return read(one) == read(other)


def overlay_differences(tree, dirs):
    """Overlay files changed in the working directory, and files there that overlay/ lacks.

    Overlay files missing from the working directory are no difference: prepare
    copies them in anyway.
    """
    changed, extra = [], []
    for rel in dirs:
        changed += [name for name in files_under(OVERLAY / rel, OVERLAY)
                    if (tree / name).is_file() and not same_file(OVERLAY / name, tree / name)]
        extra += [name for name in files_under(tree / rel, tree)
                  if not (OVERLAY / name).is_file()]
    return changed, extra


def patch_body(path):
    """The lines of a patch, the commit named in its first line aside: that commit is
    a different one every time the patches are applied, even when nothing changed."""
    lines = path.read_text(encoding="utf-8").splitlines()
    if lines and re.match(r"From [0-9a-f]{40}( |$)", lines[0]):
        lines[0] = "From <commit>"
    return lines


def write_patches(tree, base):
    """Makes patches/ from the commits on top of base. Patches whose content is still
    the same are left alone, so that applying and exporting changes nothing."""
    with tempfile.TemporaryDirectory() as folder:
        git("format-patch", "--quiet", "-o", folder, f"{base}..HEAD", cwd=tree)
        fresh = sorted(pathlib.Path(folder).glob("*.patch"))
        for path in fresh:
            target = PATCHES / path.name
            if not (target.is_file() and patch_body(target) == patch_body(path)):
                shutil.copyfile(path, target)
        for old in sorted(PATCHES.glob("*.patch")):
            if not (pathlib.Path(folder) / old.name).is_file():
                old.unlink()


def exclude_overlay(tree, dirs):
    """Keeps the overlay files out of git status: this repository tracks them, not the tree."""
    path = git_path(tree, "info/exclude")
    current = path.read_text(encoding="utf-8").splitlines() if path.is_file() else []
    if all(f"/{rel}/" in current for rel in dirs):
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("a", encoding="utf-8", newline="\n") as file:
        if current and current[-1].strip():
            file.write("\n")
        file.write(EXCLUDE_MARK + "\n")
        for rel in dirs:
            if f"/{rel}/" not in current:
                file.write(f"/{rel}/\n")


def base_commit(tree, conf):
    """The Xiaozhi commit that the patches of the working directory sit on."""
    marker = git_path(tree, "launcher-base")
    if marker.is_file():
        return marker.read_text(encoding="utf-8").strip()
    return conf["XIAOZHI_COMMIT"]


def detect_image(tree):
    """The ESP-IDF image that Xiaozhi's own CI builds with, if its workflow says so."""
    workflow = tree / ".github" / "workflows" / "build.yml"
    if workflow.is_file():
        match = IMAGE_RE.search(workflow.read_text(encoding="utf-8", errors="replace"))
        if match:
            return match.group(0)
    return None


def prepare(args):
    conf = load_conf()
    dirs = overlay_dirs(conf)
    patches = sorted(PATCHES.glob("*.patch"))
    if not patches:
        sys.exit(f"{PATCHES} holds no patches")
    tree = working_dir(args.dir)
    if not (tree / ".git").exists():
        if tree.exists() and any(tree.iterdir()):
            sys.exit(f"{tree} is not a git repository")
        print(f"cloning {conf['XIAOZHI_REPO']} into {tree}")
        git("clone", "--quiet", conf["XIAOZHI_REPO"], str(tree), cwd=ROOT)
    exclude_overlay(tree, dirs)

    if args.force:
        git("am", "--abort", cwd=tree, check=False)
    else:
        problems = []
        if git("status", "--porcelain", cwd=tree):
            problems.append("git status is not clean: changes that were not committed, or a git am in progress")
        changed, extra = overlay_differences(tree, dirs)
        if changed:
            problems.append("overlay files changed here: " + ", ".join(changed[:5]))
        if extra:
            problems.append("files that overlay/ does not have: " + ", ".join(extra[:5]))
        marker = git_path(tree, "launcher-base")
        if marker.is_file():
            base = marker.read_text(encoding="utf-8").strip()
            count = int(git("rev-list", "--count", f"{base}..HEAD", cwd=tree, check=False) or 0)
            on_the_patches = subprocess.run(["git", "merge-base", "--is-ancestor", base, "HEAD"],
                                            cwd=tree, check=False).returncode == 0
            if on_the_patches and count > len(patches):
                problems.append(f"{count - len(patches)} commit(s) on top of the patches are not in patches/")
        if problems:
            print(f"{tree} holds work that is not in this repository:")
            for problem in problems:
                print(f"  - {problem}")
            print("Run 'python tools/source.py export' first, or pass --force to discard that work.")
            return 1

    # The 3-way merge of git am needs the blobs that the patches were made from.
    if git("rev-parse", "--is-shallow-repository", cwd=tree) == "true":
        git("fetch", "--quiet", "--unshallow", "--tags", "origin", cwd=tree, check=False)
    git("fetch", "--quiet", "--tags", "origin", cwd=tree)
    ref = args.ref or conf["XIAOZHI_TAG"]
    commit = git("rev-parse", "--verify", "--quiet", f"{ref}^{{commit}}", cwd=tree, check=False)
    if not commit:
        sys.exit(f"Xiaozhi has no ref '{ref}'")
    git("checkout", "--quiet", "--detach", commit, cwd=tree)
    git("reset", "--quiet", "--hard", cwd=tree)
    for rel in dirs:
        replace_tree(OVERLAY / rel, tree / rel)
    # Written before git am: should the patches conflict, whatever gets committed on
    # top after resolving them belongs to this base.
    marker = git_path(tree, "launcher-base")
    marker.parent.mkdir(parents=True, exist_ok=True)
    marker.write_text(commit + "\n", encoding="utf-8")

    env = dict(os.environ)
    if not git("config", "--get", "user.email", cwd=tree, check=False):
        env.update(GIT_AUTHOR_NAME="launcher", GIT_AUTHOR_EMAIL="launcher@localhost",
                   GIT_COMMITTER_NAME="launcher", GIT_COMMITTER_EMAIL="launcher@localhost")
    print(f"{tree}: Xiaozhi {ref} ({commit[:10]}) + {len(patches)} patches + overlay")
    if subprocess.run(["git", "am", "-3", *(str(p) for p in patches)], cwd=tree, env=env).returncode:
        print(f"\nThe patches do not apply to Xiaozhi {ref}. To fix that by hand:")
        print(f"  1. resolve the conflicts in {tree} (git status lists the files)")
        print("  2. git add <files> && git am --continue")
        print("  3. python tools/source.py export")
        return 1
    return 0


def export(args):
    conf = load_conf()
    dirs = overlay_dirs(conf)
    tree = working_dir(args.dir)
    if git("status", "--porcelain", cwd=tree):
        sys.exit(f"git status is not clean in {tree}: commit changes to Xiaozhi's own files first (git commit -a)")
    base = base_commit(tree, conf)
    commits = git("rev-list", "--reverse", f"{base}..HEAD", cwd=tree, check=False).split()
    if not commits:
        sys.exit(f"No commits on top of {base[:10]} in {tree}; there is nothing to put into patches/")
    for sha in commits:
        if git("branch", "-r", "--contains", sha, cwd=tree, check=False):
            sys.exit(f"{sha[:10]} in {tree} is a Xiaozhi commit, not a patch: {base[:10]} is not the base "
                     f"of this working directory. Run 'python tools/source.py prepare' first.")
    before = set(git("status", "--porcelain", cwd=ROOT, check=False).splitlines())

    write_patches(tree, base)
    for rel in dirs:
        replace_tree(tree / rel, OVERLAY / rel)

    changes = {"XIAOZHI_COMMIT": base}
    tag = git("describe", "--tags", "--exact-match", base, cwd=tree, check=False)
    if tag:
        changes["XIAOZHI_TAG"] = tag
    image = detect_image(tree)
    if image:
        changes["IDF_IMAGE"] = image
    save_conf(changes)

    count = sum(len(files_under(OVERLAY / rel, OVERLAY)) for rel in dirs)
    print(f"{len(commits)} patch(es) and {count} overlay files written, "
          f"for Xiaozhi {changes.get('XIAOZHI_TAG', conf['XIAOZHI_TAG'])} ({base[:10]})")
    touched = sorted(set(git("status", "--porcelain", cwd=ROOT, check=False).splitlines()) - before)
    if touched:
        print("changed in this repository:")
        for line in touched:
            print("  " + line)
    else:
        print("nothing changed in this repository")


def info(args):
    conf = load_conf()
    fields = {"tag": conf["XIAOZHI_TAG"], "image": conf["IDF_IMAGE"]}
    for key, value in fields.items():
        print(f"{key}={value}")
    if args.github_output:
        with open(args.github_output, "a", encoding="utf-8", newline="\n") as file:
            for key, value in fields.items():
                file.write(f"{key}={value}\n")


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    commands = parser.add_subparsers(dest="command", required=True)

    prepare_parser = commands.add_parser("prepare", help="check the Xiaozhi release out and put the launcher on top")
    prepare_parser.add_argument("--ref", help="Xiaozhi tag or commit to build on (default: upstream.conf)")
    prepare_parser.add_argument("--dir", help="working directory (default: $XIAOZHI_SRC or ../xiaozhi-esp32)")
    prepare_parser.add_argument("--force", action="store_true", help="discard work in the directory that was not exported")

    export_parser = commands.add_parser("export", help="copy changes back into patches/ and overlay/")
    export_parser.add_argument("--dir", help="working directory (default: $XIAOZHI_SRC or ../xiaozhi-esp32)")

    info_parser = commands.add_parser("info", help="print the pinned Xiaozhi tag and the CI image")
    info_parser.add_argument("--github-output", help="also append the values to this file")

    args = parser.parse_args()
    sys.exit({"prepare": prepare, "export": export, "info": info}[args.command](args) or 0)


if __name__ == "__main__":
    main()
