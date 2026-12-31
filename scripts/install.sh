#!/bin/sh
# First download only. The verified SDK supplies the installer and its host.
set -eu
fetch() {
    if command -v curl >/dev/null 2>&1; then curl -fsSL --retry 3 "$1" -o "$2"
    else wget -q "$1" -O "$2"; fi
}
bootstrap() {
    case "$(uname -s)-$(uname -m)" in
        Darwin-arm64) platform=darwin-arm64 ;;
        Darwin-x86_64) [ "$(sysctl -n sysctl.proc_translated 2>/dev/null || :)" = 1 ] || return 1; platform=darwin-arm64 ;;
        Linux-x86_64|Linux-amd64) platform=linux-x86_64 ;;
        *) echo 'Build from the source checkout with make install on this platform.' >&2; return 1 ;;
    esac
    base=${NS_RELEASE_URL:-https://github.com/liamlangli/ns/releases}
    base=${base%/}
    case "$base" in
        */releases)
            latest_url="$base/latest/download/latest"
            dl_base="$base/download"
            ;;
        *)
            latest_url="$base/latest"
            dl_base="$base"
            ;;
    esac
    work=$(mktemp -d "${TMPDIR:-/tmp}/ns-bootstrap.XXXXXXXX")
    trap 'rm -rf -- "$work"' EXIT
    if [ -z "${NS_VERSION:-}" ]; then
        fetch "$latest_url" "$work/latest"
        NS_VERSION=$(cat "$work/latest")
    fi
    case "$NS_VERSION" in ''|*[!a-zA-Z0-9._+-]*) return 1 ;; esac
    archive="$dl_base/$NS_VERSION/ns-core-$platform.tar.zst"
    fetch "$archive.sha256" "$work/hash"
    fetch "$archive" "$work/core.tar.zst"
    if command -v sha256sum >/dev/null 2>&1; then actual=$(sha256sum "$work/core.tar.zst")
    else actual=$(shasum -a 256 "$work/core.tar.zst"); fi
    [ "${actual%% *}" = "$(cut -d' ' -f1 <"$work/hash")" ] || { echo 'SDK checksum mismatch' >&2; return 1; }
    mkdir "$work/sdk"
    tar --zstd -xf "$work/core.tar.zst" -C "$work/sdk" || tar -xf "$work/core.tar.zst" -C "$work/sdk"
    NS_VERSION="$NS_VERSION" "$work/sdk/bin/ns" run --cpu "$work/sdk/share/install.ns" --bootstrap "$work/sdk"
}
bootstrap
