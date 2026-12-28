#!/bin/sh
# Run from the repository root after building ns and its feature libraries.
set -eu
ns="$PWD/bin/ns"
mkdir -p bin/mesh
for file in test/net_udp_test.ns test/task_net_test.ns test/net_wire_test.ns test/net_rudp_test.ns test/ui_controls_test.ns; do
    "$ns" run "$file"
    "$ns" run --cpu "$file"
done
"$ns" test nscode/ns_relay
"$ns" test --cpu nscode/ns_relay
"$ns" test nscode/ns_relay/dashboard
"$ns" test --cpu nscode/ns_relay/dashboard
"$ns" build nscode/ns_relay
"$ns" build nscode/ns_relay/dashboard
"$ns" run --cpu tools/pack_relay_font.ns
"$ns" build test/mesh/players.ns -o bin/mesh/players
"$ns" build test/mesh/peer.ns -o bin/mesh/probe
"$ns" build test/mesh/wan.ns -o bin/mesh/wan
"$ns" --wasm test/mesh/peer.ns -o bin/mesh/probe.wasm

NS_RELAY_IP=127.0.0.1 NS_RELAY_HTTP=8787 NS_RELAY_UDP=3478 nscode/ns_relay/bin/ns_relay &
pid=$!
trap 'kill "$pid" 2>/dev/null || true; wait "$pid" 2>/dev/null || true' EXIT
sleep 1
kill -0 "$pid"
NS_LONG_TEST=1 bin/mesh/players
if [ -n "${CHROME:-}" ]; then
    NS_SERVER=127.0.0.1 node test/mesh/browser.mjs
    node test/mesh/dashboard.mjs
    node test/mesh/archive.mjs
fi
kill -0 "$pid"
