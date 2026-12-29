#!/bin/sh
# Build and install native nscode apps and launchers.
#
#   nscode_apps.sh build   NS BINDIR           build each app and copy it beside NS
#   nscode_apps.sh install NS ROOT [APPDIR]   install binaries into ROOT/bin,
#                                             .app bundles into APPDIR (and remove
#                                             any legacy .app in ROOT/bin), and
#                                             source under ROOT/share/nscode/<project>
#
# A named target adds its own directory under bin/ before the app bundle
# on Darwin or executable elsewhere. NS_LINUX_SHARED_APP=1 (the Linux
# release) writes a plain ELF; install then hides it as bin/.<name> and puts a
# wrapper at bin/<name> that runs it from share/nscode/<project>, so the app
# uses the SDK's lib/ and the project's own assets. A project that keeps an
# executable launcher named after its manifest at its root (ns_cook) installs
# that launcher instead of building. `ns <word>` finds either one by the name
# ns_<word> or <word> beside ns or in APPDIR (/Applications on Darwin).
# NS_SKIP_APPS lists space-separated project directory names. Leave both
# build outputs and previously installed copies of those projects alone.
set -eu
mode=${1:?mode}
ns=${2:?ns executable}
dest=${3:?destination}
appdir=${4:-}
repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)

case "$mode" in
build) bindir=$dest ;;
install) bindir=$dest/bin ;;
*) echo "nscode_apps: unknown mode $mode" >&2; exit 2 ;;
esac
mkdir -p "$bindir"
if [ "$mode" = install ] && [ -n "$appdir" ]; then
    mkdir -p "$appdir"
fi

manifest_name() {
    sed -n 's/^name[[:space:]]*=[[:space:]]*"\([^"]*\)".*/\1/p' "$1" | head -n 1
}

# A browser bundle has no native executable to install. Named targets inherit
# the project mode, and mixed projects such as Vision still ship a desktop app.
skip_app() {
    case " ${NS_SKIP_APPS:-} " in *" $1 "*) return 0 ;; esac
    awk -F '"' '
        BEGIN { section = 0 }
        /^[[:space:]]*\[\[targets?\]\]/ { section = ++count; next }
        /^[[:space:]]*\[/ { section = -1; next }
        section >= 0 && /^[[:space:]]*(target|platform)[[:space:]]*=/ { mode[section] = $2 }
        END {
            if (!count) exit (mode[0] != "wasm")
            for (i = 1; i <= count; i++)
                if ((mode[i] ? mode[i] : mode[0]) != "wasm") exit 1
        }
    ' "$2"
}

# Replace $2 with a copy of $1, through a temporary name so a running copy is
# never left half written.
replace() {
    rm -rf "$2.new"
    cp -R "$1" "$2.new"
    rm -rf "$2"
    mv "$2.new" "$2"
}

hash_tool() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$@"
    else
        shasum -a 256 "$@"
    fi
}

ns_bindir=$(dirname "$ns")
runtime_stamp=$(
    {
        for f in "$ns_bindir"/ns_native_rt.o \
                 "$ns_bindir"/*.dylib "$ns_bindir"/*.so "$ns_bindir"/lib*.a; do
            [ -f "$f" ] && hash_tool "$f"
        done
    } | LC_ALL=C sort | hash_tool | awk '{print $1}'
)

copy_share() {
    project=$1
    dir=$2
    if [ "$mode" = install ]; then
        # The source too, for `ns <word>` on a host without the compiled app
        # and for tools that locate their project (ns_cook).
        share=$dest/share/nscode/$dir
        rm -rf "$share"
        mkdir -p "$share"
        (cd "$project" && tar -cf - --exclude ./bin --exclude ./dist --exclude ./node_modules --exclude ./test .) | (cd "$share" && tar -xf -)
    fi
}

build_one() {
    project=$1
    dir=$2
    name=$3
    printf '  BUILD   nscode/%s\n' "$dir"
    stamp_file=$project/bin/.ns-runtime-stamp
    old_stamp=
    if [ -f "$stamp_file" ]; then
        old_stamp=$(cat "$stamp_file" 2>/dev/null || true)
    fi
    if [ "$old_stamp" != "$runtime_stamp" ]; then
        "$ns" build --force "$project" >/dev/null
    else
        "$ns" build "$project" >/dev/null
    fi
    mkdir -p "$project/bin"
    printf '%s\n' "$runtime_stamp" > "$stamp_file"
    found=0
    # Desktop targets can use the project name or "native" as their directory.
    for artifact in "$project/bin/$name/$name.app" "$project/bin/$name/$name" \
                    "$project/bin/native/$name.app" "$project/bin/native/$name" \
                    "$project/bin/$name.app" "$project/bin/$name"; do
        # bin/<name> may instead be a directory the app keeps state in.
        if [ -d "$artifact" ] && [ "${artifact%.app}" = "$artifact" ]; then
            continue
        fi
        if [ -e "$artifact" ]; then
            base=$(basename "$artifact")
            if [ "$mode" = install ]; then
                case "$base" in
                *.app)
                    rm -rf "$bindir/$base"
                    if [ -n "$appdir" ]; then
                        replace "$artifact" "$appdir/$base"
                        printf '  INSTALL %s/%s\n' "$appdir" "$base"
                    fi
                    ;;
                *)
                    replace "$artifact" "$bindir/$base"
                    if [ "$mode" = install ] && [ "${NS_LINUX_SHARED_APP:-}" = 1 ]; then
                        mv "$bindir/$base" "$bindir/.$base"
                        printf '%s\n' \
                            '#!/bin/sh' \
                            'here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)' \
                            'export NS_APP_LAUNCH_DIR="$PWD"' \
                            "cd \"\$here/../share/nscode/$dir\" || exit 1" \
                            "exec \"\$here/.$base\" \"\$@\"" \
                            >"$bindir/$base"
                        chmod 0755 "$bindir/$base"
                    fi
                    ;;
                esac
            else
                replace "$artifact" "$bindir/$base"
            fi
            found=1
            break
        fi
    done
    if [ "$found" -eq 0 ]; then
        echo "nscode_apps: nscode/$dir built no bin/$name app" >&2
        exit 1
    fi
    copy_share "$project" "$dir"
    # Lens treats a directory containing this marker as the app's own folder
    # and opens the last project instead of the tool source.
    if [ "$mode" = install ] && [ "${NS_LINUX_SHARED_APP:-}" = 1 ]; then
        : >"$dest/share/nscode/$dir/.ns-resources"
    fi
}

# Pass 1: launcher-only tools (such as ns_cook) must land beside $ns before
# compiled apps invoke them.
for manifest in "$repo"/nscode/*/ns.mod; do
    [ -f "$manifest" ] || continue
    project=$(dirname "$manifest")
    dir=$(basename "$project")
    if skip_app "$dir" "$manifest"; then continue; fi
    name=$(manifest_name "$manifest")
    [ -n "$name" ] || name=$dir
    if [ -f "$project/$name" ] && [ -x "$project/$name" ]; then
        replace "$project/$name" "$bindir/$name"
        copy_share "$project" "$dir"
    fi
done

# Pass 2: build all compiled apps concurrently, replaying logs in order.
logdir=$(mktemp -d "${TMPDIR:-/tmp}/nscode_apps.XXXXXX")
trap 'rm -rf "$logdir"' EXIT
pids=
logs=
for manifest in "$repo"/nscode/*/ns.mod; do
    [ -f "$manifest" ] || continue
    project=$(dirname "$manifest")
    dir=$(basename "$project")
    if skip_app "$dir" "$manifest"; then continue; fi
    name=$(manifest_name "$manifest")
    [ -n "$name" ] || name=$dir
    if [ -f "$project/$name" ] && [ -x "$project/$name" ]; then
        continue
    fi
    logfile="$logdir/$dir.log"
    build_one "$project" "$dir" "$name" >"$logfile" 2>&1 &
    pids="$pids $!"
    logs="$logs $logfile"
done

failed=0
for pid in $pids; do
    if ! wait "$pid"; then
        failed=1
    fi
done
for logfile in $logs; do
    [ -f "$logfile" ] && cat "$logfile"
done
exit "$failed"
