#!/bin/sh
# Launcher for nsc (the GPU-accelerated Nano Script compiler in ns-core).
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
NS_ARGC=$#
export NS_ARGC
i=0
for arg in "$@"; do
    eval "NS_ARG$i=\$arg"
    export "NS_ARG$i"
    i=$((i + 1))
done
if [ -x "$here/.nsc" ]; then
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
