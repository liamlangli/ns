#!/bin/sh
set -eu

tmp=$(mktemp -d "${TMPDIR:-/tmp}/ns-install-test.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
sed '/^main "\$@"/d' scripts/install.sh > "$tmp/functions.sh"
HOME=$tmp/home
NS_ROOT=$tmp/sdk
. "$tmp/functions.sh"

# Fail after backing up lib, with bin already replaced.
mkdir -p "$NS_ROOT/bin" "$NS_ROOT/lib" "$tmp/new/bin" "$tmp/new/lib"
touch "$NS_ROOT/bin/old" "$NS_ROOT/lib/old" "$tmp/new/bin/new"
mv() {
    case "$1" in */.install-stage.*/lib) return 1 ;; esac
    command mv "$@"
}
if (install_tree "$tmp/new") 2>"$tmp/error"; then exit 1; fi
grep -q 'failed to replace' "$tmp/error"
test -f "$NS_ROOT/bin/old"
test -f "$NS_ROOT/lib/old"
test ! -e "$NS_ROOT/bin/new"
# A failed restore must leave the original available for manual recovery.
mv() {
    case "$1" in */.install-stage.*/lib|*/.install-backup.*/lib) return 1 ;; esac
    command mv "$@"
}
if (install_tree "$tmp/new") 2>"$tmp/error"; then exit 1; fi
grep -q 'backup retained' "$tmp/error"
test -f "$NS_ROOT/.install-backup.$$/lib/old"
test -f "$NS_ROOT/bin/old"
unset -f mv

# Keep the source checkout and build local to this test.
git() { mkdir -p "$tmp/src"; }
uname() { echo Darwin; }
make() {
    for arg do
        case "$arg" in NS_INSTALL_ROOT=*) printf '%s\n' "${arg#*=}" > "$tmp/root" ;; esac
    done
}
NS_ROOT="custom sdk"
install_from_source "$tmp"
test "$(cat "$tmp/root")" = "$PWD/custom sdk"
echo 'PASS: installer rollback and custom source destination'
