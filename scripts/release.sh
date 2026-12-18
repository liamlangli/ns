#!/bin/sh
# Build the prebuilt releases and publish them with the installers.
#
#   sh scripts/release.sh [--dry-run] [platform...]
#   sh scripts/release.sh --installers
#
# Platforms are darwin-arm64 (built on this Mac), linux-x86_64 and
# windows-x86_64 (built in amd64 Linux containers with Apple's `container`
# tool from the images in scripts/release/). With none named, all three build.
# --dry-run packages into bin/release without uploading. --installers builds
# nothing and uploads only the installers and the install page, leaving the
# published release and its latest marker as they are.
#
# Each build compiles an incremental source-synced copy of the working tree
# (tracked and untracked, non-ignored files) with NS_DEBUG=0, installs it into a
# clean staging root and packs that root: ns-<platform>.tar.zst (tar, zstd
# level 19) for macOS and Linux, or .zip for Windows, plus a .sha256. Uploading
# puts the archives under <dir>/<version>/,
# then the installers, the install page (scripts/release/index.html) and the
# latest marker under <dir>/, so an installer only ever sees a complete
# release. <version> is `git describe --dirty` of HEAD.
#
# Environment:
#   NS_RELEASE_HOST       ssh host to upload to (default: lang)
#   NS_RELEASE_DIR        web directory on that host (default: /var/www/ns)
#   MACOSX_DEPLOYMENT_TARGET  oldest macOS the build runs on (default: 14.0)
#   NS_REBUILD_IMAGE      set to 1 to force rebuilding container builder images
#   NS_CLEAN_RELEASE      set to 1 to discard cached per-platform build trees
#   NS_CONTAINER_CPUS     CPU count per builder container (default: 6)
#   NS_CONTAINER_MEMORY   RAM per builder container (default: 6g)
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
host=${NS_RELEASE_HOST:-lang}
dir=${NS_RELEASE_DIR:-/var/www/ns}
dry_run=0
installers_only=0
platforms=""
for arg in "$@"; do
    case "$arg" in
    --dry-run) dry_run=1 ;;
    --installers) installers_only=1 ;;
    darwin-arm64 | linux-x86_64 | windows-x86_64) platforms="$platforms $arg" ;;
    *) echo "release: unknown argument $arg" >&2; exit 2 ;;
    esac
done
[ -n "$platforms" ] || platforms="darwin-arm64 linux-x86_64 windows-x86_64"

version=$(git -C "$repo" describe --tags --always --dirty)
out=$repo/bin/release
mkdir -p "$out/$version"

ctl=""
ssh_opts=""
logdir=""
cleanup() {
    if [ -n "$ctl" ] && [ -S "$ctl" ]; then
        ssh -S "$ctl" -O exit "$host" >/dev/null 2>&1 || true
    fi
    rm -f "$ctl"
    if [ -n "$logdir" ]; then
        rm -rf "$logdir"
    fi
}
trap cleanup EXIT INT TERM

if [ "$dry_run" = 0 ]; then
    ctl="/tmp/ns-release-ssh-$$"
    ssh -fNM -S "$ctl" -o ControlPersist=300 "$host"
    ssh_opts="-o ControlPath=$ctl"
fi

# The installers and the page, as they are served beside the releases.
stage_installers() {
    cp "$repo/scripts/install.sh" "$repo/scripts/install.ps1" "$repo/scripts/release/index.html" \
        "$repo/sample/ns.svg" "$out/"
    # cmd.exe expects CRLF line endings.
    sed 's/\r*$/\r/' "$repo/scripts/install.bat" >"$out/install.bat"
}

upload_installers() {
    scp -q $ssh_opts "$out/install.sh" "$out/install.ps1" "$out/install.bat" "$out/index.html" \
        "$out/ns.svg" "$@" "$host:$dir/"
    if [ "$installers_only" = 1 ]; then
        ssh $ssh_opts "$host" "chmod a+r '$dir/install.sh' '$dir/install.ps1' '$dir/install.bat' '$dir/index.html' '$dir/ns.svg'"
    else
        ssh $ssh_opts "$host" "chmod -R a+rX '$dir/$version' && chmod a+r '$dir/install.sh' '$dir/install.ps1' '$dir/install.bat' '$dir/index.html' '$dir/ns.svg' '$dir/latest'"
    fi
}

if [ "$installers_only" = 1 ]; then
    stage_installers
    [ "$dry_run" = 1 ] && exit 0
    upload_installers
    echo "release: published the installers to $host:$dir"
    exit 0
fi

# Incrementally mirror tracked + untracked non-ignored files from $repo into $1,
# preserving unchanged mtimes and keeping bin/ build caches intact.
sync_source() {
    dest=$1
    mkdir -p "$dest"
    python3 - "$repo" "$dest" <<'PY'
import os
import shutil
import stat
import subprocess
import sys

repo, dest = sys.argv[1], sys.argv[2]
raw = subprocess.check_output(
    ["git", "-C", repo, "ls-files", "-z", "--cached", "--others", "--exclude-standard"]
)
files = [p.decode("utf-8", "surrogateescape") for p in raw.split(b"\0") if p]

zlib_dir = os.path.join(repo, "third_party", "zlib")
if os.path.isfile(os.path.join(zlib_dir, "zlib.h")):
    for root, _, names in os.walk(zlib_dir):
        for name in names:
            full = os.path.join(root, name)
            files.append(os.path.relpath(full, repo))

expected = set()
for rel in files:
    src = os.path.join(repo, rel)
    if not os.path.lexists(src):
        continue
    expected.add(rel)
    dst = os.path.join(dest, rel)
    parent = os.path.dirname(dst)
    if parent:
        os.makedirs(parent, exist_ok=True)
    if os.path.islink(src):
        target = os.readlink(src)
        if os.path.islink(dst) and os.readlink(dst) == target:
            continue
        if os.path.lexists(dst):
            if os.path.isdir(dst) and not os.path.islink(dst):
                shutil.rmtree(dst)
            else:
                os.unlink(dst)
        os.symlink(target, dst)
        continue
    if os.path.isdir(src):
        continue
    with open(src, "rb") as f:
        src_data = f.read()
    src_mode = stat.S_IMODE(os.stat(src).st_mode)
    if os.path.isfile(dst) and not os.path.islink(dst):
        dst_mode = stat.S_IMODE(os.stat(dst).st_mode)
        with open(dst, "rb") as f:
            dst_data = f.read()
        if dst_data == src_data and (dst_mode & 0o111) == (src_mode & 0o111):
            continue
    elif os.path.lexists(dst):
        if os.path.isdir(dst):
            shutil.rmtree(dst)
        else:
            os.unlink(dst)
    with open(dst, "wb") as f:
        f.write(src_data)
    os.chmod(dst, 0o755 if (src_mode & 0o100) else 0o644)

def is_preserved_bin(rel_dir):
    if rel_dir == "bin":
        return True
    parts = rel_dir.split(os.sep)
    return len(parts) == 3 and parts[0] == "nscode" and parts[2] == "bin"

for root, dirs, names in os.walk(dest, topdown=True, followlinks=False):
    rel_root = os.path.relpath(root, dest)
    kept_dirs = []
    for d in dirs:
        rel_d = d if rel_root == "." else os.path.join(rel_root, d)
        if is_preserved_bin(rel_d):
            continue
        kept_dirs.append(d)
    dirs[:] = kept_dirs
    for name in names:
        rel_f = name if rel_root == "." else os.path.join(rel_root, name)
        if rel_f not in expected:
            os.unlink(os.path.join(root, name))

for root, dirs, names in os.walk(dest, topdown=False, followlinks=False):
    if root == dest:
        continue
    rel_root = os.path.relpath(root, dest)
    if is_preserved_bin(rel_root):
        continue
    if not dirs and not names:
        os.rmdir(root)
PY
}

builder_hash() {
    case "$1" in
    linux)
        shasum -a 256 "$repo/scripts/release/linux.Dockerfile" | awk '{print substr($1,1,16)}'
        ;;
    windows)
        cat "$repo/scripts/release/windows.Dockerfile" "$repo/scripts/release/msys2_fetch.py" | \
            shasum -a 256 | awk '{print substr($1,1,16)}'
        ;;
    esac
}

# Build or reuse the builder image for linux or windows, keyed by input hash.
builder_image() {
    os=$1
    hash=$(builder_hash "$os")
    img="ns-release-$os:$hash"
    if [ "${NS_REBUILD_IMAGE:-0}" != 1 ] && container image inspect "$img" >/dev/null 2>&1; then
        printf '%s\n' "$img"
        return 0
    fi
    container build --arch amd64 -t "$img" \
        -f "$repo/scripts/release/$os.Dockerfile" "$repo/scripts/release" >&2
    container image tag "$img" "ns-release-$os:latest" >/dev/null 2>&1 || true
    printf '%s\n' "$img"
}

build() {
    platform=$1
    work=$out/.cache/$platform
    if [ "${NS_CLEAN_RELEASE:-0}" = 1 ]; then
        rm -rf "$work"
    fi
    rm -rf "$work/home"
    sync_source "$work/src"
    makefile_hash=$(cat "$repo/Makefile" "$repo/lib/Makefile" | shasum -a 256 | awk '{print $1}')
    if [ ! -f "$work/.makefile-hash" ] || [ "$(cat "$work/.makefile-hash" 2>/dev/null || true)" != "$makefile_hash" ]; then
        rm -rf "$work/src/bin"
        printf '%s\n' "$makefile_hash" >"$work/.makefile-hash"
    fi
    echo "release: building $version for $platform"
    case "$platform" in
    darwin-arm64)
        [ "$(uname -s)-$(uname -m)" = Darwin-arm64 ] || {
            echo "release: darwin-arm64 builds on an arm64 Mac" >&2
            exit 1
        }
        export MACOSX_DEPLOYMENT_TARGET=${MACOSX_DEPLOYMENT_TARGET:-14.0}
        jobs=$(sysctl -n hw.ncpu 2>/dev/null || echo 8)
        (cd "$work/src" && make -j"$jobs" NS_DEBUG=0 NS_VERSION="$version" install NS_HOME="$work/home" NS_APP_INSTALL_DIR="$work/home/.ns/bin")
        ;;
    linux-x86_64 | windows-x86_64)
        os=${platform%-*}
        img=$(builder_image "$os")
        cpus=${NS_CONTAINER_CPUS:-6}
        mem=${NS_CONTAINER_MEMORY:-6g}
        container run --rm --arch amd64 --cpus "$cpus" --memory "$mem" -e "NS_VERSION=$version" -v "$work:/work" "$img" \
            sh /work/src/scripts/release/build_in_container.sh "$os"
        ;;
    esac

    stage=$work/home/.ns
    case "$platform" in
    windows-*)
        archive=ns-$platform.zip
        rm -f "$out/$version/$archive"
        (cd "$stage" && zip -qr -X "$out/$version/$archive" .)
        ;;
    *)
        archive=ns-$platform.tar.zst
        rm -f "$out/$version/$archive"
        # Darwin tar would otherwise add AppleDouble files and xattrs.
        # zstd:threads=0 uses every core; the frame is still level 19.
        COPYFILE_DISABLE=1 tar --zstd --options 'zstd:compression-level=19,zstd:threads=0' \
            -cf "$out/$version/$archive" -C "$stage" .
        ;;
    esac
    (cd "$out/$version" && shasum -a 256 "$archive" >"$archive.sha256")
    echo "release: packaged $out/$version/$archive"
    if [ "$dry_run" = 0 ]; then
        scp -q $ssh_opts "$out/$version/$archive" "$out/$version/$archive.sha256" "$host:$dir/$version/"
    fi
}

if [ "$dry_run" = 0 ]; then
    ssh $ssh_opts "$host" "mkdir -p '$dir/$version'"
fi

logdir=$(mktemp -d "${TMPDIR:-/tmp}/ns-release-logs.XXXXXX")
pids=""
logs=""
for platform in $platforms; do
    logfile="$logdir/$platform.log"
    build "$platform" >"$logfile" 2>&1 &
    pids="$pids $!"
    logs="$logs $logfile"
done

failed=0
for pid in $pids; do
    if ! wait "$pid"; then
        failed=1
    fi
done
for logfile in $logs; do
    [ -f "$logfile" ] && cat "$logfile"
done
[ "$failed" -eq 0 ] || exit 1

stage_installers
printf '%s\n' "$version" >"$out/latest"

[ "$dry_run" = 1 ] && exit 0

# A release must carry every platform the installers point at.
for platform in darwin-arm64 linux-x86_64 windows-x86_64; do
    case "$platform" in windows-*) archive=ns-$platform.zip ;; *) archive=ns-$platform.tar.zst ;; esac
    [ -f "$out/$version/$archive" ] || {
        echo "release: $version has no $archive; build it before publishing" >&2
        exit 1
    }
done

upload_installers "$out/latest"
echo "release: published $version to $host:$dir"
