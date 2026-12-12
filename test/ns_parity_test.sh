#!/bin/sh

# Run the same .ns sources through the interpreter and the native compile path
# (AArch64 mach-o on Darwin, AMD64 ELF on Linux). Exit status (and stdout, when
# the compiled program prints) must match. The ns_cpu interpreter (`ns run
# --cpu`) lowers the same SSA and calls the same runtime as the native build,
# so it must match the native executable too.

set -eu

if [ "$#" -ne 1 ]; then
    echo "usage: $0 /absolute/path/to/ns" >&2
    exit 2
fi

ns=$1
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

case "$(uname -s)-$(uname -m)" in
Darwin-arm64) object_flag=--macho-o ;;
Linux-x86_64) object_flag=--elf-o ;;
*)
    printf '%s\n' 'SKIP: compile/interpret parity requires Darwin arm64 or Linux x86_64.'
    exit 0
    ;;
esac

tmp=$(mktemp -d "${TMPDIR:-/tmp}/ns-parity.XXXXXX")
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

fail=0
run_one() {
    src=$1
    name=$(basename "$src" .ns)
    set +e
    "$ns" run "$src" >"$tmp/$name.int.out" 2>"$tmp/$name.int.err"
    int_status=$?
    set -e
    "$ns" build --exe "$src" -o "$tmp/$name.bin" >/dev/null
    set +e
    "$tmp/$name.bin" >"$tmp/$name.cmp.out" 2>"$tmp/$name.cmp.err"
    cmp_status=$?
    set -e
    if [ "$int_status" -ne "$cmp_status" ]; then
        printf '%s\n' "FAIL: $name interpret exit $int_status, compile exit $cmp_status." >&2
        fail=1
        return
    fi
    if ! cmp -s "$tmp/$name.int.out" "$tmp/$name.cmp.out"; then
        printf '%s\n' "FAIL: $name stdout differs between interpret and compile." >&2
        fail=1
        return
    fi
    set +e
    "$ns" run --cpu "$src" >"$tmp/$name.cpu.out" 2>"$tmp/$name.cpu.err"
    cpu_status=$?
    set -e
    if [ "$cpu_status" -ne "$cmp_status" ]; then
        printf '%s\n' "FAIL: $name ns_cpu exit $cpu_status, compile exit $cmp_status." >&2
        cat "$tmp/$name.cpu.err" >&2
        fail=1
        return
    fi
    if ! cmp -s "$tmp/$name.cmp.out" "$tmp/$name.cpu.out"; then
        printf '%s\n' "FAIL: $name stdout differs between ns_cpu and compile." >&2
        fail=1
        return
    fi
    printf '%s\n' "PASS: $name interpret/compile/ns_cpu exit $int_status."
}

run_one "$root/test/parity_core.ns"
run_one "$root/test/parity_p1.ns"
run_one "$root/test/container_test.ns"
run_one "$root/test/fn_ret_test.ns"
run_one "$root/test/gen_expr_test.ns"
run_one "$root/test/parity_fnval.ns"
run_one "$root/test/parity_union.ns"
run_one "$root/test/parity_ref.ns"
run_one "$root/test/parity_task.ns"
run_one "$root/test/parity_task_records.ns"
run_one "$root/test/parity_ffi.ns"
run_one "$root/test/parity_ffi_str.ns"
run_one "$root/test/parity_scope.ns"
run_one "$root/test/parity_global.ns"
run_one "$root/test/arg_copy_test.ns"
"$ns" run "$root/test/compiler_properties_test.ns"
run_one "$root/test/compiler_properties_test.ns"
python3 "$root/test/overload_properties.py" "$ns"
run_one "$root/test/parity_compound.ns"
run_one "$root/test/parity_format.ns"
run_one "$root/test/to_str_test.ns"
run_one "$root/test/parity_literal.ns"
run_one "$root/test/parity_coerce.ns"
run_one "$root/test/parity_ref_alias.ns"
run_one "$root/test/parity_wrap.ns"
run_one "$root/test/lang_test.ns"

# UTF-8 and control bytes must round-trip before every ASCII hex digit.
# Repeating the same values with different spellings exercises reused IDs
# after the table grows. Suffixes after NUL must still distinguish strings.
python3 - "$tmp" <<'PYTHON'
from pathlib import Path
import sys

out = Path(sys.argv[1])
literals = [('""', b"")]
for digit in "0123456789abcdefABCDEF":
    literals.append((fr'"prefix\0{digit}"', b"prefix\0" + digit.encode()))
    for value in ("é", "中", "😀", "\n", "\t", "\r"):
        escaped = "\\u{" + format(ord(value), "x") + "}"
        source = escaped if ord(value) < 32 else value
        expected = (value + digit).encode("utf-8")
        literals.extend([(f'"{source}{digit}"', expected), (f'"{escaped}{digit}"', expected)])
for suffix in "=/'()!<>-":
    value = f"??{suffix}n"
    literals.append((f'"{value}"', value.encode()))
literals += list(reversed(literals))
(out / "native_strings.ns").write_text(
    "use std\nfn show(piece: str) { print(piece) }\nfn main() {\n"
    + "".join(f"    show({source})\n" for source, _ in literals) + "}\n",
    encoding="utf-8",
)
(out / "native_strings.expected").write_bytes(b"".join(expected for _, expected in literals))
PYTHON
"$ns" build --exe "$tmp/native_strings.ns" -o "$tmp/native_strings.bin" >/dev/null
"$tmp/native_strings.bin" > "$tmp/native_strings.out"
if ! cmp -s "$tmp/native_strings.expected" "$tmp/native_strings.out"; then
    printf '%s\n' 'FAIL: generated native string literals did not round-trip byte for byte.' >&2
    exit 1
fi
"$ns" "$object_flag" --strtab "$tmp/native_strings.c" -o "$tmp/native_strings.o" "$tmp/native_strings.ns" >/dev/null
cc -std=c17 -Werror=trigraphs -fsyntax-only "$tmp/native_strings.c"
printf '%s\n' 'PASS: generated native string literals round-trip byte for byte and compile as C17.'

# Image structs contain array handles in SSA; both compiled backends must
# translate them to C pixel pointers at the FFI boundary, preserving bytes.
"$ns" build --exe "$root/test/native_image_test.ns" -o "$tmp/native-image.bin" >/dev/null
"$tmp/native-image.bin"
"$ns" run --cpu "$root/test/native_image_test.ns"

if [ "$fail" -ne 0 ]; then
    exit 1
fi
printf '%s\n' 'PASS: compile/interpret parity for the current whitelist.'
