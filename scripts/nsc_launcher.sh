#!/bin/sh
# Launcher for nsc (the GPU-accelerated Nanoscript compiler in ns-core).
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
NS_ARGC=$#
export NS_ARGC
session=0
i=0
for arg in "$@"; do
    if [ "$arg" = --session ]; then session=1; fi
    eval "NS_ARG$i=\$arg"
    export "NS_ARG$i"
    i=$((i + 1))
done
if [ -x "$here/.nsc" ]; then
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
