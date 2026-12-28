#!/bin/sh
# Follow PE imports from the compiler and dynamically loaded feature modules.
set -eu
root=${1:?install root}
runtime=/ucrt64/bin
if command -v llvm-objdump >/dev/null 2>&1; then
    dump=llvm-objdump
else
    dump=objdump
fi
export LC_ALL=C
seen=" "
set -- "$root/bin/ns.exe" "$root"/lib/*.dll
while [ "$#" -gt 0 ]; do
    imports=$("$dump" -p "$1")
    shift
    for dll in $(printf '%s\n' "$imports" | sed -n 's/^[[:space:]]*DLL Name:[[:space:]]*\([^[:space:]]*\).*/\1/p'); do
        [ -f "$runtime/$dll" ] || continue
        case "$seen" in *" $dll "*) continue ;; esac
        cp "$runtime/$dll" "$root/bin/$dll"
        seen="$seen$dll "
        set -- "$@" "$root/bin/$dll"
    done
done
for pkg in libffi readline dlfcn termcap libwebp libsharpyuv; do
    if [ -d "/ucrt64/share/licenses/$pkg" ]; then
        mkdir -p "$root/share/licenses/$pkg"
        cp -R "/ucrt64/share/licenses/$pkg/." "$root/share/licenses/$pkg/"
    fi
done
echo "bundled:$seen"
