#!/bin/sh
# Build from the Mac without invoking the release publisher or modifying its SDK.
set -eu
cd "$(dirname "$0")/../../.."
repo=$PWD
out=$repo/bin/vision-benchmark
mkdir -p "$out"
work=$(mktemp -d "$out/build.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
hash=$(cat scripts/release/windows.Dockerfile scripts/win_coff_tools.py | shasum -a 256 | cut -c1-16)
image="ns-release-windows:$hash"
container system status >/dev/null 2>&1 || container system start >/dev/null
if ! container image inspect "$image" >/dev/null 2>&1; then
    container build --arch amd64 -t "$image" -f scripts/release/windows.Dockerfile .
fi
mkdir -p "$work/src/bin"
git ls-files -z --cached --others --exclude-standard -- AGENTS.md src include lib scripts nsc \
    nscode/ns_cook nscode/ns_vision sample/ns.svg > "$work/files"
COPYFILE_DISABLE=1 tar -cf - --null -T "$work/files" | tar -xf - -C "$work/src"
if [ -d third_party/zlib ]; then
    mkdir -p "$work/src/third_party"
    cp -R third_party/zlib "$work/src/third_party/"
fi
if [ -f bin/libwebp-1.6.0.tar.gz ]; then cp bin/libwebp-1.6.0.tar.gz "$work/src/bin/"; fi
container run --rm --arch amd64 --cpus 6 --memory 6g -v "$work:/work" "$image" sh -ec '
    cd /work/src
    NS_VERSION=benchmark sh scripts/build_windows_msvc.sh
    scripts=nscode/ns_vision/scripts
    sh "$scripts/stage_benchmark.sh" portable_vision
    wine /work/home/.ns/bin/ns.exe build --force portable_vision
    sh "$scripts/link_benchmark.sh"
    python3 "$scripts/package_benchmark.py"
'
mv "$work/ns_vision_windows_x64.zip" "$out/"
shasum -a 256 "$out/ns_vision_windows_x64.zip"
