# ns_relay

A single Nanoscript process for 2–8 player full meshes. Memberships, sockets
and TURN allocations live in memory. Only anonymous service events and
hourly totals can persist. The service never advances a simulation, assigns
authority or elects a host.

Open the [live dashboard](https://relay.liamlangli.com/) for current gauges,
traffic by UTC hour and recent events. The [dashboard](dashboard/src/main.ns)
is a separate Nanoscript app compiled to Wasm. It requires WebGPU and
opens in English. Choose **中文** or **EN** in the upper right. The
[activity guide](activity.md) covers filters, CSV, the read-only API,
retention and recovery.

## Running locally

From the repository root, use the compiler and native modules built together.

```sh
make bin/ns bin/net.dylib bin/http.dylib bin/os.dylib   # macOS
bin/ns build nscode/ns_relay
bin/ns build nscode/ns_relay/dashboard
nscode/ns_relay/.bin/ns_relay
```

Use the corresponding `.so` targets on Linux. Linux needs the kernel
AF_ALG hash and skcipher interfaces. Apple clients use CommonCrypto and
Windows clients use CNG. There is no database or third-party networking
or crypto dependency. The HTTP listener is loopback-only. The UDP socket
listens on all interfaces, so use a firewall on a shared test machine.

| Setting | Local default | Meaning |
| --- | --- | --- |
| `NS_RELAY_IP` | `127.0.0.1` | IPv4 address advertised for browser TURN candidates |
| `NS_RELAY_UDP` | `3478` | One UDP port for registration, STUN, TURN and native fallback |
| `NS_RELAY_HTTP` | `8787` | Loopback WebSocket, health, metrics and activity listener |
| `NS_RELAY_RATE` | `262144` | Aggregate application output budget in bytes per second |
| `NS_RELAY_LOG_DIR` | empty | Private archive directory. An empty setting keeps the event ring in memory only |

Use `net_room_open("my.game", 1, code, "127.0.0.1", 3478)` locally.
The equivalent browser host is `ws://127.0.0.1:8787`. Production defaults
are in [net_mesh.ns](../../lib/net_mesh.ns).

## Isolation and limits

- Membership uses a 192-bit digest of the game ID, protocol version and
  secret invitation. The client generates the code. The server only sees
  the digest. An empty room disappears with its last member.
- Native registration needs a return-routability cookie tied to the source
  endpoint, client ID and time bucket. A fresh 128-bit credential binds
  reconnects, UDP forwarding MACs and browser TURN credentials to a live
  membership. WebSocket forwarding also checks the sending connection.
  The public service allows anonymous room creation. Credentials establish
  session possession. They do not verify personal identity.
- Every destination must be another active member of the same scope. All
  game packets carry encrypted payloads. The [wire format](../../lib/net_wire.ns)
  uses one authenticated envelope across direct and relayed paths.
- The service has 128 member slots, 64 browser connections and 256 TURN
  allocations. Each member can allocate at most 16 TURN endpoints. The
  membership heartbeat interval is five seconds and the lease is 20 seconds.
  A one-second sweep clears expired state.
- Each member can forward at most 512 packets and 65,536 bytes per second.
  UDP source buckets cap total requests and admissions. At most 32 native
  memberships share an IP address. The reverse proxy limits WebSocket
  upgrades and connections per source. Each socket accepts at most
  1,024 frames per second, including control frames. The aggregate
  limit counts application bytes, including signaling. IP, TLS and transport
  overhead still count toward provider usage.
- [STUN](https://www.rfc-editor.org/rfc/rfc8489.html) supports IPv4 and IPv6
  XOR-MAPPED-ADDRESS. The [TURN](https://www.rfc-editor.org/rfc/rfc8656.html)
  UDP subset supports long-term authentication, Allocate, Refresh,
  CreatePermission, ChannelBind, Send/Data indications and ChannelData.
  It is deliberately limited to relay-to-relay pairs on this instance.
  Logical ports 49152–49407 only index in-memory allocations. Never open
  that range. A browser has one peer connection per remote player.
  The service provides neither general TURN egress nor TURN over TCP/TLS.

## Production deployment

The live endpoint uses `relay.liamlangli.com` on the existing Debian VM.
DNS has an A record for `35.230.33.147`. The relay shares Nginx using a
separate server name and certificate. It uses no database, load balancer,
new VM or managed DNS zone. There is no public IPv6 address on this VM.
Check the address after a VM stop/start and update DNS and `NS_RELAY_IP`
together if it changes.

1. Build an x86-64 Linux executable from this checkout. On Linux run
   `bin/ns build nscode/ns_relay`. For a cross build use
   `bin/ns build --target x86_64-linux-gnu nscode/ns_relay -o bin/mesh/ns_relay`
   with `NS_CROSS_CC` set to a Linux cross-linker and `NS_LINUX_LIB` pointing
   to the matching Linux feature modules. Copy the executable, `net.so`,
   `http.so` and `os.so` to a fresh root-owned release directory under
   `/opt/ns_relay`. Verify with `ldd` and point `/opt/ns_relay/current`
   at that release. Keep socket libraries and executable versions compatible.
   [Publish the dashboard](#dashboard-releases) separately before enabling
   the HTTPS site.
2. Install [ns_relay.service](deploy/ns_relay.service) in
   `/etc/systemd/system/`. Set the environment in `/etc/ns_relay.conf`.
   The current production values are shown below. The dynamic service
   account has no capabilities. Memory is capped at 64 MiB, CPU at 20%
   of one core and file descriptors at 256. The unit creates the private
   state directory `/var/lib/ns_relay` and flushes pending events on stop.
3. Install only the port 80 block from [relay.conf](deploy/relay.conf)
   into a new Nginx site. Create `/var/lib/ns-relay-acme`, enable the site
   and run `nginx -t && systemctl reload nginx`. Issue a separate certificate
   with the webroot command below. Install the full site after issuance,
   validate again and gracefully reload Nginx. Keep the site's existing
   default virtual host untouched. The relay site redirects HTTP to HTTPS,
   preserves the ACME route and applies independent limits to dashboard
   reads and WebSocket upgrades.
4. Allow ingress only for UDP 3478 on the game service's VM. The current
   GCP rule `ns-relay-udp` targets the `ns-relay` instance tag. The existing
   website already permits TCP 80 and 443. Keep TCP 8787 private. Do not
   expose `/metrics` in the reverse proxy.
5. Enable the unit and confirm DNS, certificate renewal, the health route
   and a real UDP session. No new paid infrastructure is required. Relay
   traffic can still consume the existing provider's bandwidth allowance.

```ini
NS_RELAY_IP=35.230.33.147
NS_RELAY_RATE=131072
```

```sh
sudo certbot certonly --webroot -w /var/lib/ns-relay-acme \
    --cert-name relay.liamlangli.com -d relay.liamlangli.com \
    --deploy-hook 'nginx -t && systemctl reload nginx'
sudo systemctl daemon-reload
sudo systemctl enable --now ns_relay
sudo nginx -t && sudo systemctl reload nginx
systemctl is-enabled certbot.timer
sudo certbot renew --cert-name relay.liamlangli.com --dry-run
curl -fsS https://relay.liamlangli.com/health
curl -fsS 'https://relay.liamlangli.com/v1/activity?size=10'
curl -fsS http://127.0.0.1:8787/metrics
journalctl -u ns_relay -n 50 --no-pager
```

## Dashboard releases

Build from the repository root. The second command repacks the SDK Chinese
atlas using the characters found in the dashboard sources. It only changes
the packaged copy. Run it after each build so the release stays small.

```sh
bin/ns build nscode/ns_relay/dashboard
bin/ns run --cpu tools/pack_relay_font.ns
```

Copy the seven files in the install commands below from
`nscode/ns_relay/dashboard/.bin/` to a private staging directory on the VM,
preserving the paths under `assets/`. Run the following in that directory
with a fresh release name.

```sh
set -eu
base=/opt/ns_relay
release=dashboard-$(date -u +%Y%m%dT%H%M%SZ)
readlink "$base/dashboard-current" || true
sudo install -d -m 0755 "$base/$release/assets/ns-fonts"
sudo install -m 0644 index.html favicon.svg ns-wasm.js relay_dashboard.wasm "$base/$release/"
sudo install -m 0644 assets/page.css "$base/$release/assets/"
sudo install -m 0644 assets/ns-fonts/latin_mono.nsfont assets/ns-fonts/pingfang_sc.nsfont "$base/$release/assets/ns-fonts/"
sudo ln -s "$release" "$base/dashboard-next"
sudo mv -Tf "$base/dashboard-next" "$base/dashboard-current"
```

The [Nginx site](deploy/relay.conf) serves that symlink, maps the binary
to `application/wasm`, compresses scripts and Wasm, and allows Wasm
compilation under the site's same-origin content security policy. Its
font route allows just the two MSDF atlases as `application/octet-stream`.
When upgrading an older site, enable that route before switching the bundle. Keep
debug maps, sources, configuration and archives outside the public root.
The existing `/v1/activity` route supplies data. Opening `index.html`
from the filesystem or a standalone static file server lacks this route.

For a frontend-only update, leave the service and `current` symlink alone.
Record the old target printed by `readlink`. To roll back, repeat the last
two commands with `release` set to that old target. A compatible static
update needs no reload. If the asset names or policy change, save the
previous relay site, update only that site, then run `sudo nginx -t` and
`sudo systemctl reload nginx`. Restore both the site and its matching
bundle for a rollback across formats.

Verify the deployment from the checkout with
`bin/ns run --cpu test/mesh/dashboard.ns https://relay.liamlangli.com/` after a mesh
session has produced traffic. Compare the served files with the build using
`curl -fsS --compressed` and `cmp`. Check the relay's `MainPID`, start
time and archive counters before and after a frontend update.

## Maintenance

The system journal rate-limits service messages. The public activity log
contains no codes or packet contents. Nginx access logging is disabled for this virtual host and its
error log at `/var/log/nginx/ns_relay.error.log` is covered by the existing
daily Nginx logrotate rule with 14 rotations. The certificate renewal hook
reloads Nginx only after a successful configuration test.

For a server update, verify the release on alternate local ports, check the
live `peers` gauge and prefer a quiet interval. Switch the release symlink
atomically and restart just `ns_relay`. Switching the symlink back and
restarting the same unit rolls back a compatible update. When crossing
versions with different shutdown or dashboard support, stop the current
unit first and restore the matching unit and Nginx configuration with the
release. Run `systemctl daemon-reload` and `nginx -t` before starting the
unit and reloading Nginx. Preserve the state directory. A restart clears
memberships, TURN allocations and process counters. The activity archive
survives. Clients reconnect and should resynchronize
application state. To retire this deployment, disable only this unit and
its dedicated Nginx site, validate and reload Nginx, then remove only the
relay firewall rule, tag, DNS record and separate certificate.

## Verification

Run `make check-mesh` on macOS or Linux with local UDP 3478 and TCP 8787
free. It exercises the original socket API, weak-network simulation, relay
authorization, cross-room isolation, eight-player IPv4, four-player IPv6,
LAN, fallback, port rebinding and a disconnect beyond the lease. Include
an installed Chromium browser for actual Wasm interoperability,
single-canvas WebGPU controls, bilingual CSV export, bounded redraw memory and an
isolated archive restart test. The
archive test uses UDP 18489 and loopback TCP 18789.

```sh
make check-mesh CHROME="/Applications/Google Chrome.app/Contents/MacOS/Google Chrome"
NS_SERVER=relay.liamlangli.com bin/ns run --cpu test/mesh/browser.ns
bin/ns run --cpu test/mesh/dashboard.ns https://relay.liamlangli.com/
```

The browser test runs a direct pair, a forced TURN pair, a browser paired
with a native process and two browsers with direct candidates withheld.
The last pair exercises automatic TURN negotiation using an
[ICE configuration change](https://developer.mozilla.org/en-US/docs/Web/API/RTCPeerConnection/setConfiguration)
and [ICE restart](https://developer.mozilla.org/en-US/docs/Web/API/RTCPeerConnection/createOffer).
The test checks that all four modes arrived on the final path. It also
closes the mixed pair's browser socket mid-session and verifies delivery
after the automatic WebSocket reconnect.

For a public path-switch test, use the [same Nanoscript probe](../../test/mesh/peer.ns)
on two machines. Build it for each host and set the same fresh 20-character
invitation as `NS_CODE` in each shell. Run the following concurrently.
`NS_CREATE` and `NS_SWITCH` are test controls, separate from the game API.
Set `NS_CODE` with `export` so both probes can read it.

```sh
bin/ns build test/mesh/peer.ns -o bin/mesh/probe
NS_CREATE=1 NS_SWITCH=1 bin/mesh/probe
```

The probe disables LAN discovery, forces relay for five seconds and then
enables direct probing. It sends for 16 seconds. Sample the server's local
`/metrics` while both processes run. With a quiet service `game_bytes` must
increase initially, then stay flat while client `rx` continues increasing
and the paths show `UDP4` or `UDP6`. `control` counts roster responses and
signaling. `turn_bytes` counts TURN payload including any ICE checks.
`dropped` counts budget drops. `peers` and `allocations` are live gauges.
Verify the counters together with client delivery, since a stopped sender
would also leave a flat server counter.

For an eight-player check, build [wan.ns](../../test/mesh/wan.ns) on both
machines. Run these commands concurrently using another shared `NS_CODE`.
Each process opens four independent peers and checks four delivery modes
in each of its 28 incoming directions. The probe requires all eight players
to reach direct paths for at least three samples.

```sh
bin/ns build test/mesh/wan.ns -o bin/mesh/wan
bin/mesh/wan
```

### Public verification on 2026-12-28 UTC

Both hosts used the default hostname. The Linux clients were on the
existing relay VM. The other clients ran on a Mac on a different network.

| Test | Observed result |
| --- | --- |
| Two native clients, forced fallback then automatic UDP4 | `game_bytes` rose from 0 to 55,248 and stayed there from 09:08:28 to 09:08:36. Over the corresponding client samples, Linux delivery rose from 88 to 222 messages and macOS from 92 to 225. Control responses increased from 5 to 7. |
| Four clients per host | All 28 pairs reached UDP4. Both hosts received all four modes from every peer. At the 15-second sample they had received 3,860 and 3,937 messages. Both reported zero relayed bytes. Server `game_bytes` stayed at 55,248 and `turn_bytes` at 0. |
| Chromium and macOS | Direct WebRTC, forced TURN, automatic TURN after withholding direct candidates and a browser paired with native UDP all received every mode. |
| Eight Gate Run browser windows on one Mac | From 09:11:04 to 09:11:17 the service reported eight memberships, zero TURN allocations and no change in either forwarding counter. |
| One packaged macOS app and seven browser windows | The observed browser showed six RTC links and one encrypted bridge to the Mac. The native app showed the seven browser players and their scores. |
| Deployment | The dedicated certificate passed a Certbot renewal dry run. Public health returned 200 and public metrics returned 404. Membership and TURN counts returned to zero after the clients closed. |
| Dashboard and storage | The production restart preserved all 40 previous records and all hourly buckets. The worker upgrade preserved all 65 previous records. Public Chrome checks passed at 1440, 390 and 320 px, including date, hour, pagination, room, size and CSV controls. Raw archive files and the loopback metrics route both returned 404 publicly. |
| Path switch with the archive enabled | From 09:46:37 to 09:46:47, game forwarding held at 57,783 bytes. Linux and macOS UDP4 delivery increased from 88 and 92 to 243 each. In the following eight-player run, both hosts reported 28 direct directions, all four modes, 3,776 and 3,948 received messages and zero relayed bytes. |
| Single-canvas dashboard | Chrome and WebKit opened the HTTPS page with one WebGPU context and switched between English and Chinese. Chrome verified keyboard, touch, scroll, filters, paging and both CSV exports. Wasm memory stayed at 192 KiB across 150 redraws. The update kept the relay process running and preserved the 126 events in the active archive. |

These tests cover two host networks. IPv6 was exercised on loopback.
The Windows networking DLL was cross-compiled without a Windows runtime test.
