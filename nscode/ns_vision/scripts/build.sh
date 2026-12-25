#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
case "${1:-}" in
  "") deploy_after_build=1 ;;
  --local) deploy_after_build=0 ;;
  *) echo "Usage: $0 [--local]" >&2; exit 2 ;;
esac
ns_tool="${NS_BIN:-}"
if [ -z "$ns_tool" ]; then
  if [ -x "../../bin/ns" ]; then
    ns_tool="../../bin/ns"
  else
    ns_tool="ns"
  fi
fi
"$ns_tool" build wasm
"$ns_tool" lint
"$ns_tool" lint scripts/deploy.ns
"$ns_tool" test test/wasm_test.ns
NS_BIN="$ns_tool" node test/nsc_vm_test.mjs
node --check assets/site.js
node --check assets/nsc_vm.js
node scripts/package_site.mjs
node test/loading.mjs

# This repository publishes successful builds by default.
if [ "$deploy_after_build" = 1 ]; then
  DEPLOY_BUILT=1 "$ns_tool" scripts/deploy.ns
fi
