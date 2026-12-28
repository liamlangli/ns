#!/bin/sh
# Launcher for nsc (the GPU-accelerated Nanoscript compiler in ns-core).
set -eu
case $0 in
    */*) here=${0%/*} ;;
    *) here=. ;;
esac
here=$(CDPATH= cd -- "${here:-/}" && pwd -P)
NS_ARGC=$#
export NS_ARGC
# Keep build logs parseable when stdout is redirected. Match make's
# colour overrides, including a plain terminal when NO_COLOR is set.
NS_NSC_CONSOLE=log
if [ -t 1 ] || [ "${NS_COLOR:-}" = 1 ]; then
    NS_NSC_CONSOLE=plain
    if [ -z "${NO_COLOR:-}" ] && [ "${NS_COLOR:-}" != 0 ] &&
       { [ "${TERM:-}" != dumb ] || [ "${NS_COLOR:-}" = 1 ]; }; then
        NS_NSC_CONSOLE=color
    fi
fi
export NS_NSC_CONSOLE
session=0
i=0
for arg in "$@"; do
    if [ "$1" = build ] && [ "$arg" = --session ]; then session=1; fi
    eval "NS_ARG$i=\$arg"
    export "NS_ARG$i"
    i=$((i + 1))
done
if [ -x "$here/.nsc" ]; then
    export NS_NSC_LAUNCHER="$here/nsc"
    if [ "$session" = 1 ]; then
        # The compiler requests a fresh arena only between build requests.
        export NS_NSC_SUPERVISED=1
        while :; do
            rc=0
            "$here/.nsc" "$@" || rc=$?
            if [ "$rc" != 75 ]; then exit "$rc"; fi
        done
    fi
    exec "$here/.nsc" "$@"
fi
if [ -f "$here/../share/nsc/ns.mod" ]; then
    exec "$here/ns" run "$here/../share/nsc" "$@"
fi
if [ -f "$here/../nsc/ns.mod" ]; then
    exec "$here/ns" run "$here/../nsc" "$@"
fi
echo "nsc: compiler binary and source tree not found near $here" >&2
exit 1
