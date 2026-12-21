#!/bin/sh
set -eu

REPO=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd -P)
NS="${NS_BIN:-$REPO/bin/ns}"
REF_DIR="${FONT_REF_DIR:-$HOME/os/font}"
TMP=$(mktemp -d "${TMPDIR:-/tmp}/ns_font_parity.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

if [ ! -d "$REF_DIR" ] || [ ! -f "$REF_DIR/cli.js" ]; then
    echo "parity_test: reference $REF_DIR not found; skipping external parity checks"
    exit 0
fi

echo "=== ns_font parity & speedup benchmark ==="

check_font() {
    name=$1
    font=$2
    extra=${3:-}
    max_med_mae=${4:-0.5}
    mkdir -p "$TMP/ref_$name" "$TMP/gpu_$name" "$TMP/cpu_$name"

    node "$REF_DIR/cli.js" -f json --image-type png $extra -o "$TMP/ref_$name/$name" "$font" >/dev/null
    "$NS" font -f json --image-type png --gpu $extra -o "$TMP/gpu_$name/$name" "$font"
    "$NS" font -f json --image-type webp --gpu $extra -o "$TMP/gpu_$name/${name}_w" "$font" >/dev/null
    "$NS" font -f json --image-type png --cpu $extra -o "$TMP/cpu_$name/$name" "$font"

    node -e '
const fs = require("fs");
const sharp = require(process.argv[1] + "/node_modules/sharp");
const [refDir, name, refJson, gpuJson, refPng, gpuPng, gpuWebp, cpuPng, maxMedMaeStr] = process.argv.slice(1);
const maxRefMedMae = Number(maxMedMaeStr || "0.5");
const r = JSON.parse(fs.readFileSync(refJson, "utf8"));
const g = JSON.parse(fs.readFileSync(gpuJson, "utf8"));
// Normalize page filename before strict equality check
const gNorm = Object.assign({}, g, { pages: r.pages });
if (JSON.stringify(r) !== JSON.stringify(gNorm)) {
    console.error("FAIL JSON mismatch for " + name);
    process.exit(1);
}
console.log("PASS JSON exact match: " + name + " (" + r.chars.length + " chars, " + r.width + "x" + r.height + ")");

function med(a, b, c) { return Math.max(Math.min(a, b), Math.min(Math.max(a, b), c)); }
async function compare(label, pA, pB, minIou, maxMedMae, exactAll) {
    const a = await sharp(pA).raw().toBuffer({ resolveWithObject: true });
    const b = await sharp(pB).raw().toBuffer({ resolveWithObject: true });
    if (a.info.width !== b.info.width || a.info.height !== b.info.height) {
        console.error("FAIL dim mismatch " + label, a.info, b.info);
        process.exit(1);
    }
    const w = a.info.width, ch = a.info.channels;
    let sMed = 0, sRgb = 0, maxD = 0, cnt = 0, inter = 0, union = 0;
    for (const c of r.chars) {
        const [, cw, chh, , , , cx, cy] = c;
        for (let y = 0; y < chh; y++) for (let x = 0; x < cw; x++) {
            const i = ((cy + y) * w + (cx + x)) * ch;
            const dr = Math.abs(a.data[i] - b.data[i]);
            const dg = Math.abs(a.data[i+1] - b.data[i+1]);
            const db = Math.abs(a.data[i+2] - b.data[i+2]);
            sRgb += dr + dg + db;
            maxD = Math.max(maxD, dr, dg, db);
            const am = med(a.data[i], a.data[i+1], a.data[i+2]);
            const bm = med(b.data[i], b.data[i+1], b.data[i+2]);
            sMed += Math.abs(am - bm);
            if (am >= 128 && bm >= 128) inter++;
            if (am >= 128 || bm >= 128) union++;
            cnt++;
        }
    }
    const iou = union ? (inter / union * 100) : 100;
    const medMae = sMed / cnt;
    const rgbMae = sRgb / (cnt * 3);
    console.log(`  ${label}: med_mae=${medMae.toFixed(4)} rgb_mae=${rgbMae.toFixed(4)} max_rgb=${maxD} iou=${iou.toFixed(4)}%`);
    if (exactAll && maxD !== 0) { console.error("FAIL expected exact 0 diff for " + label); process.exit(1); }
    if (iou < minIou) { console.error("FAIL IoU below " + minIou + "% for " + label); process.exit(1); }
    if (medMae > maxMedMae) { console.error("FAIL med_mae above " + maxMedMae + " for " + label); process.exit(1); }
}
(async () => {
    await compare("WEBP vs PNG (gpu) ", gpuWebp, gpuPng, 100.0, 0.0, true);
    await compare("GPU  vs CPU (msdf)", gpuPng, cpuPng, 99.9, 0.1, false);
    await compare("GPU  vs REF (msdf)", gpuPng, refPng, 99.5, maxRefMedMae, false);
})().catch(e => { console.error(e); process.exit(1); });
' "$REF_DIR" "$name" \
      "$TMP/ref_$name/$name.json" "$TMP/gpu_$name/$name.json" \
      "$TMP/ref_$name/$name.png" "$TMP/gpu_$name/$name.png" \
      "$TMP/gpu_$name/${name}_w.webp" "$TMP/cpu_$name/$name.png" "$max_med_mae"
}

check_font "Lato" "$REF_DIR/public/font/Lato.ttf"
# GoogleSansCode-Regular.otf is a CFF OTTO font with overlapping contours;
# silhouette IoU matches msdfgen at ~99.97% (7 1-LSB boundary flips) while
# interior overlapping stroke distances differ slightly (med_mae ~0.64).
if [ -f "$REPO/nscode/ns_font/test/fixtures/GoogleSansCode-Regular.otf" ]; then
    check_font "GoogleSansCode-Regular" "$REPO/nscode/ns_font/test/fixtures/GoogleSansCode-Regular.otf" "" "0.8"
fi

# Check SDF and PSDF exactness on Lato
node "$REF_DIR/cli.js" -f json --image-type png -t sdf -o "$TMP/ref_Lato/Lato_sdf" "$REF_DIR/public/font/Lato.ttf" >/dev/null
"$NS" font -f json --image-type png -t sdf --gpu -o "$TMP/gpu_Lato/Lato_sdf" "$REF_DIR/public/font/Lato.ttf" >/dev/null
node "$REF_DIR/cli.js" -f json --image-type png -t psdf -o "$TMP/ref_Lato/Lato_psdf" "$REF_DIR/public/font/Lato.ttf" >/dev/null
"$NS" font -f json --image-type png -t psdf --gpu -o "$TMP/gpu_Lato/Lato_psdf" "$REF_DIR/public/font/Lato.ttf" >/dev/null

node -e '
const fs = require("fs");
const sharp = require(process.argv[1] + "/node_modules/sharp");
const [refDir, refSdf, gpuSdf, refPsdf, gpuPsdf, metaPath] = process.argv.slice(1);
const r = JSON.parse(fs.readFileSync(metaPath, "utf8"));
async function cmp(label, aP, bP) {
    const a = await sharp(aP).raw().toBuffer({ resolveWithObject: true });
    const b = await sharp(bP).raw().toBuffer({ resolveWithObject: true });
    const w = a.info.width, ch = a.info.channels;
    let s = 0, cnt = 0, inter = 0, union = 0;
    for (const c of r.chars) {
        const [, cw, chh, , , , cx, cy] = c;
        for (let y = 0; y < chh; y++) for (let x = 0; x < cw; x++) {
            const i = ((cy + y) * w + (cx + x)) * ch;
            s += Math.abs(a.data[i] - b.data[i]);
            if (a.data[i] >= 128 && b.data[i] >= 128) inter++;
            if (a.data[i] >= 128 || b.data[i] >= 128) union++;
            cnt++;
        }
    }
    const mae = s / cnt, iou = inter / union * 100;
    console.log(`  ${label}: mae=${mae.toFixed(4)} iou=${iou.toFixed(4)}%`);
    if (iou < 99.5 || mae > 0.5) process.exit(1);
}
(async () => {
    await cmp("GPU vs REF (sdf) ", gpuSdf, refSdf);
    await cmp("GPU vs REF (psdf)", gpuPsdf, refPsdf);
})().catch(e => { console.error(e); process.exit(1); });
' "$REF_DIR" "$TMP/ref_Lato/Lato_sdf.png" "$TMP/gpu_Lato/Lato_sdf.png" \
  "$TMP/ref_Lato/Lato_psdf.png" "$TMP/gpu_Lato/Lato_psdf.png" "$TMP/ref_Lato/Lato.json"

# Check zh_cn preset if Arial Unicode.ttf is available
if [ -f "/System/Library/Fonts/Supplemental/Arial Unicode.ttf" ]; then
    mkdir -p "$TMP/zh_r" "$TMP/zh_g"
    node "$REF_DIR/cli.js" -f json --image-type png -c zh_cn -o "$TMP/zh_r/Arial" "/System/Library/Fonts/Supplemental/Arial Unicode.ttf" >/dev/null
    "$NS" font -f json --image-type png -c zh_cn --gpu -o "$TMP/zh_g/Arial" "/System/Library/Fonts/Supplemental/Arial Unicode.ttf"
    python3 - <<PY
import json, sys
r = json.load(open("$TMP/zh_r/Arial Unicode.json"))
g = json.load(open("$TMP/zh_g/Arial Unicode.json"))
g["pages"] = r["pages"]
if r != g:
    print("FAIL zh_cn JSON mismatch", len(r["chars"]), len(g["chars"]), r["width"], r["height"], g["width"], g["height"])
    sys.exit(1)
print(f"PASS zh_cn JSON exact match: {len(r['chars'])} glyphs, {r['width']}x{r['height']}")
PY
fi

echo "ALL PARITY CHECKS PASSED"
