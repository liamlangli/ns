#!/bin/sh
# Exercise real debugger sessions through the same file protocol as Lens.
set -eu
NS=$(CDPATH= cd -- "$(dirname -- "$1")" && pwd)/$(basename -- "$1")
root=$(mktemp -d "${TMPDIR:-/tmp}/ns-debug.XXXXXX")
root=$(CDPATH= cd -- "$root" && pwd -P)
child=""
cleanup() {
    if [ -n "$child" ] && kill -0 "$child" 2>/dev/null; then
        kill "$child" 2>/dev/null || true
        wait "$child" 2>/dev/null || true
    fi
    rm -rf "$root"
}
trap cleanup EXIT
mkdir -p "$root/src"

write_main() {
    cat >"$root/src/main.ns" <<'NS'
use std
fn add(a: i32, b: i32): i32 {
    return a + b
}
fn main() {
    let x = add(19, 23)
    print(`value {x}\n`)
    assert x == 42
    let count = 0
    loop count < 3 {
        count = count + 1
    }
    assert count == 3
}
NS
}

write_main

atomic_write() {
    printf '%s' "$2" >"$1.tmp"
    mv "$1.tmp" "$1"
}

state_line() {
    printf '%s\n' "$1" | sed -n "$2p"
}

frame_text() {
    printf '%s\n' "$1" | awk 'BEGIN{p=0} /^#frame$/{p=1; next} /^#registers$/{p=0} p{print}'
}

section_text() {
    printf '%s\n' "$1" | awk -v start="$2" -v stop="$3" '
        $0 == start {p=1; next}
        stop != "" && index($0, stop) == 1 {p=0}
        p {print}
    '
}

wait_stop() {
    session=$1
    previous=$2
    log=$3
    deadline=$(( $(date +%s) + 60 ))
    while [ "$(date +%s)" -lt "$deadline" ]; do
        atomic_write "$session/alive" "$(date +%s)"
        if [ -f "$session/state" ]; then
            state=$(cat "$session/state")
            if [ -n "$state" ] && [ "$state" != "$previous" ]; then
                printf '%s' "$state"
                return 0
            fi
        fi
        if ! kill -0 "$child" 2>/dev/null; then
            echo "FAIL: exited early" >&2
            cat "$log" >&2
            exit 1
        fi
        sleep 0.01
    done
    echo "FAIL: timed out waiting for debugger" >&2
    cat "$log" >&2
    exit 1
}

modes="eval emu"
host=$(uname -s)
machine=$(uname -m)
if [ "$host" = Darwin ] && [ "$machine" = arm64 ]; then modes="$modes exec"; fi
if [ "$host" = Linux ] && [ "$machine" = x86_64 ]; then modes="$modes exec"; fi

for mode in $modes; do
    cat >"$root/ns.mod" <<EOF
schema = "ns.mod/v2"
name = "debug_test"
type = "cli"
source = "src"
[[targets]]
name = "default"
entry = "main.ns"
target = "eval"
default = true
[[targets]]
name = "selected"
entry = "main.ns"
target = "$mode"
EOF
    session=$root/bin/$mode
    mkdir -p "$session"
    atomic_write "$session/alive" "$(date +%s)"
    alias=$root/alias
    if [ ! -e "$alias" ]; then
        ln -s "$root" "$alias" 2>/dev/null || alias=$root
    fi
    atomic_write "$session/root" "$alias"
    printf '%s\n' "$alias/src/main.ns:3" "$alias/src/main.ns:7" >"$session/breakpoints"
    (
        cd "$root"
        "$NS" run --debug-session "$session" selected
    ) >"$root/$mode.log" 2>&1 &
    child=$!
    previous=""
    sequence=0
    command() {
        sequence=$((sequence + 1))
        atomic_write "$session/command" "$sequence $1"
    }
    entry=$(wait_stop "$session" "$previous" "$root/$mode.log")
    previous=$entry
    state_line "$entry" 1 | grep -q "^$mode"
    test "$(state_line "$entry" 2)" = "$alias/src/main.ns"
    command continue
    nested=$(wait_stop "$session" "$previous" "$root/$mode.log")
    previous=$nested
    test "$(state_line "$nested" 3)" = 3
    printf '%s\n' "$nested" | grep -q '^#registers$'
    printf '%s\n' "$nested" | grep -q '^#stack$'
    nested_context=$(frame_text "$nested")
    test -n "$(printf '%s' "$nested_context" | tr -d '[:space:]')"
    registers=$(section_text "$nested" "#registers" "#stack")
    stack=$(section_text "$nested" "#stack" "#stop ")
    if [ "$mode" = eval ]; then
        printf '%s\n' "$registers" | grep -q 'no register file'
        printf '%s\n' "$stack" | grep -q '#0 add'
        printf '%s\n' "$stack" | grep -q '#1 main'
        printf '%s\n' "$stack" | grep -Eq 'a (@[0-9]+|\[immediate\]) = 0x0000000000000013'
        printf '%s\n' "$stack" | grep -Eq 'b (@[0-9]+|\[immediate\]) = 0x0000000000000017'
    elif [ "$mode" = emu ]; then
        printf '%s\n' "$registers" | grep -q 'r0 = 0x0000000000000013 (19)'
        printf '%s\n' "$registers" | grep -q 'r1 = 0x0000000000000017 (23)'
        printf '%s\n' "$stack" | grep -q '#0 add'
        printf '%s\n' "$stack" | grep -q '#1 main'
        printf '%s\n' "$stack" | grep -q 'Active register-stack window'
    else
        printf '%s\n' "$stack" | grep -q 'Current native frame'
        printf '%s\n' "$stack" | grep -q 'Native call stack'
        printf '%s\n' "$stack" | grep -Eq '0x[0-9a-f]+  0x[0-9a-f]{16}'
        if [ "$machine" = arm64 ]; then
            printf '%s\n' "$registers" | grep -Eq 'x0[[:space:]]+= 0x0000000000000013'
            printf '%s\n' "$registers" | grep -Eq 'x1[[:space:]]+= 0x0000000000000017'
            printf '%s\n' "$registers" | grep -q 'q31 ='
            printf '%s\n' "$registers" | grep -q 'nzcv ='
        else
            printf '%s\n' "$registers" | grep -q 'rdi = 0x0000000000000013'
            printf '%s\n' "$registers" | grep -q 'rsi = 0x0000000000000017'
            printf '%s\n' "$registers" | grep -q 'xmm15 ='
            printf '%s\n' "$registers" | grep -q 'rflags ='
        fi
    fi
    command continue
    stopped=$(wait_stop "$session" "$previous" "$root/$mode.log")
    previous=$stopped
    test "$(state_line "$stopped" 3)" = 7
    main_context=$(frame_text "$stopped")
    if [ "$mode" = emu ]; then
        test "$nested_context" != "$main_context"
        entry_context=$(frame_text "$entry")
        test "$main_context" = "$entry_context"
        printf '%s\n' "$stopped" | grep -q 'ns_rt_'
    fi
    if [ "$mode" = exec ]; then
        test "$main_context" = "$nested_context"
        state_line "$stopped" 4 | grep -q '^0x'
    fi
    command step
    stepped=$(wait_stop "$session" "$previous" "$root/$mode.log")
    test "$(state_line "$stepped" 3)" = 8
    command continue
    wait "$child"
    child=""
    grep -q 'value 42' "$root/$mode.log"
    (
        cd "$root"
        "$NS" run selected
    ) >"$root/$mode.normal" 2>&1
    grep -q 'value 42' "$root/$mode.normal"
    echo "PASS: $mode entry, symlinked source breakpoint, step, continue, loop, register/stack snapshots and ordinary run"

    cat >"$root/src/main.ns" <<'NS'
fn add(a: i32, b: i32): i32 {
    return a + b
}
fn main() {
    let first = add(1, 2)
    let second = add(first, 3)
    assert second == 6
}
NS
    session=$session/activations
    mkdir -p "$session"
    atomic_write "$session/alive" "$(date +%s)"
    printf '%s\n' "$root/src/main.ns:2" >"$session/breakpoints"
    (
        cd "$root"
        "$NS" run --debug-session "$session" selected
    ) >>"$root/$mode.log" 2>&1 &
    child=$!
    previous=""
    sequence=0
    wait_stop "$session" "$previous" "$root/$mode.log" >/dev/null
    previous=$(cat "$session/state")
    command continue
    first_call=$(wait_stop "$session" "$previous" "$root/$mode.log")
    previous=$first_call
    test "$(state_line "$first_call" 3)" = 2
    first_identity=$(frame_text "$first_call")
    command continue
    second_call=$(wait_stop "$session" "$previous" "$root/$mode.log")
    previous=$second_call
    test "$(state_line "$second_call" 3)" = 2
    second_identity=$(frame_text "$second_call")
    if [ "$mode" = emu ]; then
        test "$first_identity" != "$second_identity"
    else
        test "$first_identity" = "$second_identity"
    fi
    command continue
    wait "$child"
    child=""
    write_main
    echo "PASS: $mode register identity across repeated calls"

    cat >"$root/src/main.ns" <<'NS'
fn main() {
    let count = 0
    loop true {
        count = count + 1
    }
}
NS
    pause_session=$session/pause
    mkdir -p "$pause_session"
    atomic_write "$pause_session/alive" "$(date +%s)"
    (
        cd "$root"
        "$NS" run --debug-session "$pause_session" selected
    ) >"$root/$mode-pause.log" 2>&1 &
    child=$!
    first=""
    deadline=$(( $(date +%s) + 60 ))
    while [ "$(date +%s)" -lt "$deadline" ]; do
        atomic_write "$pause_session/alive" "$(date +%s)"
        if [ -f "$pause_session/state" ]; then
            first=$(cat "$pause_session/state")
            break
        fi
        if ! kill -0 "$child" 2>/dev/null; then
            echo "FAIL: $mode pause session exited early" >&2
            cat "$root/$mode-pause.log" >&2
            exit 1
        fi
        sleep 0.01
    done
    test -n "$first"
    atomic_write "$pause_session/command" "1 continue"
    sleep 0.1
    atomic_write "$pause_session/command" "2 pause"
    deadline=$(( $(date +%s) + 10 ))
    paused=""
    while [ "$(date +%s)" -lt "$deadline" ]; do
        if [ -f "$pause_session/state" ]; then
            now=$(cat "$pause_session/state")
            if [ "$now" != "$first" ]; then paused=$now; break; fi
        fi
        sleep 0.01
    done
    test -n "$paused"
    atomic_write "$pause_session/command" "3 stop"
    wait "$child"
    child=""
    write_main
    echo "PASS: $mode pause and stop a running loop"
done

cat >"$root/ns.mod" <<'EOF'
schema = "ns.mod/v2"
name = "browser"
type = "app"
source = "src"
entry = "main.ns"
target = "wasm"
EOF
if (
    cd "$root"
    "$NS" run --debug-session "$session"
) >"$root/wasm.log" 2>&1; then
    echo "FAIL: browser debug should fail" >&2
    exit 1
fi
grep -q 'browser targets do not yet support Lens breakpoints' "$root/wasm.log"
echo 'PASS: browser debug fails explicitly before starting the development server'
