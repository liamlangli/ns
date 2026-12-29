#!/bin/sh
# Run after npm run build && npm test. The nginx include is installed once.
set -eu
cd "$(dirname "$0")/../dist"
host=${NS_RELEASE_HOST:-lang}
tmp=$(mktemp -d "${TMPDIR:-/tmp}/ns-deploy.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT

# Ship only the five public files and their compressed representations.
mkdir -p "$tmp/assets"
cp index.html index.html.br index.html.gz favicon.*.png \
    Nanoscript.*.wasm Nanoscript.*.wasm.br Nanoscript.*.wasm.gz \
    ns-wasm.*.js ns-wasm.*.js.br ns-wasm.*.js.gz "$tmp/"
cp assets/plate.*.bin assets/plate.*.bin.br assets/plate.*.bin.gz "$tmp/assets/"
cd "$tmp"
set -- *.* assets/*.bin*
test "$#" -eq 13
shasum -a 256 "$@" > SHA256SUMS
id=$(shasum -a 256 SHA256SUMS | cut -c1-16)
echo "Staging Nanoscript $id"
COPYFILE_DISABLE=1 tar --format ustar -cf - SHA256SUMS "$@" |
    ssh -o BatchMode=yes "$host" "set -eu
        test -f /etc/nginx/ns-location.conf
        umask 022
        mkdir -p /var/www/ns-site/releases
        cd /var/www/ns-site/releases
        stage=\$(mktemp -d .stage.XXXXXXXX)
        trap 'rm -rf \"\$stage\"' EXIT
        tar -xf - -C \"\$stage\"
        (cd \"\$stage\" && sha256sum --quiet -c SHA256SUMS)
        test \"\$(sha256sum \"\$stage/SHA256SUMS\" | cut -c1-16)\" = '$id'
        chmod -R a+rX \"\$stage\"
        if ! mv -T \"\$stage\" '$id' 2>/dev/null; then
            cmp \"\$stage/SHA256SUMS\" '$id/SHA256SUMS'
        fi"

ssh -o BatchMode=yes "$host" "sh -s -- $id" <<'REMOTE'
set -eu
cd /var/www/ns-site
umask 022
exec 9>.publish.lock
flock 9
release=releases/$1
(cd "$release" && sha256sum --quiet -c SHA256SUMS)
probe=$(mktemp .probe.XXXXXXXX)
trap 'rm -f "$probe"' EXIT
check() {
    curl -fsS --max-time 10 --noproxy '*' --resolve liamlangli.com:443:127.0.0.1 \
        -H 'Accept-Encoding: br' "https://liamlangli.com/ns/$1" -o "$probe"
    cmp "$probe" "$2"
}
mkdir -p static/assets
for file in "$release"/Nanoscript.* "$release"/ns-wasm.* "$release"/favicon.* "$release"/assets/plate.*; do
    name=${file#"$release"/}
    path=static/$name
    if [ -e "$path" ]; then cmp "$file" "$path"; else ln "$file" "$path"; fi
    case "$name" in
        *.br) check "${name%.br}" "$file" ;;
        *.png) check "$name" "$file" ;;
    esac
done

old=$(readlink current || true)
echo "Previous site: ${old:-installer page}"
rollback() {
    if [ -n "$old" ]; then
        ln -s "$old" "restore-$$"
        mv -Tf "restore-$$" current
    else
        unlink current
    fi
    echo "Restored previous site" >&2
}
ln -s "$release" "next-$$"
mv -Tf "next-$$" current
trap 'rm -f "$probe"; rollback' EXIT
check "" "$release/index.html.br"
trap 'rm -f "$probe"' EXIT
echo "Serving https://liamlangli.com/ns/ from $release"
REMOTE
