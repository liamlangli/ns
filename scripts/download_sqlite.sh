#!/bin/sh

set -eu

sqlite_version=3550000
sqlite_year=2026
sqlite_sha256=c3408626159420e3096ff78825648787eb92e3e1250ecbae1ea096cfeb1fd782
sqlite_url="https://www.sqlite.org/${sqlite_year}/sqlite-amalgamation-${sqlite_version}.zip"

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_dir=$(CDPATH= cd -- "${script_dir}/.." && pwd)
third_party_dir="${project_dir}/third_party"
sqlite_dir="${third_party_dir}/sqlite"
marker="${sqlite_dir}/.ns-sqlite-version"

if test -f "$marker" &&
    test "$(cat "$marker")" = "$sqlite_version" &&
    test -f "${sqlite_dir}/sqlite3.c" &&
    test -f "${sqlite_dir}/sqlite3.h"; then
    printf 'sqlite %s is already downloaded.\n' "$sqlite_version"
    exit 0
fi

command -v curl >/dev/null 2>&1 || {
    printf 'error: curl is required to download sqlite\n' >&2
    exit 1
}
command -v unzip >/dev/null 2>&1 || {
    printf 'error: unzip is required to unpack sqlite\n' >&2
    exit 1
}

mkdir -p "$third_party_dir"
temporary_dir=$(mktemp -d "${TMPDIR:-/tmp}/ns-sqlite.XXXXXX")
archive="${temporary_dir}/sqlite.zip"
unpacked_dir="${temporary_dir}/unpacked"

cleanup() {
    rm -rf -- "$temporary_dir"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

printf 'Downloading SQLite amalgamation %s...\n' "$sqlite_version"
curl -fL --retry 3 --output "$archive" "$sqlite_url"

if command -v sha256sum >/dev/null 2>&1; then
    actual_sha256=$(sha256sum "$archive" | awk '{print $1}')
elif command -v shasum >/dev/null 2>&1; then
    actual_sha256=$(shasum -a 256 "$archive" | awk '{print $1}')
else
    printf 'error: sha256sum or shasum is required to verify sqlite\n' >&2
    exit 1
fi

if test "$actual_sha256" != "$sqlite_sha256"; then
    printf 'error: sqlite archive checksum mismatch\n' >&2
    printf 'expected: %s\nactual:   %s\n' "$sqlite_sha256" "$actual_sha256" >&2
    exit 1
fi

mkdir -p "$unpacked_dir"
unzip -q "$archive" -d "$unpacked_dir"
inner="${unpacked_dir}/sqlite-amalgamation-${sqlite_version}"

if ! test -f "${inner}/sqlite3.c" || ! test -f "${inner}/sqlite3.h"; then
    printf 'error: downloaded sqlite archive is incomplete\n' >&2
    exit 1
fi

rm -rf -- "$sqlite_dir"
mkdir -p "$sqlite_dir"
cp "${inner}/sqlite3.c" "${inner}/sqlite3.h" "$sqlite_dir/"
printf '%s\n' "$sqlite_version" > "$marker"
printf 'Downloaded sqlite to %s\n' "$sqlite_dir"
