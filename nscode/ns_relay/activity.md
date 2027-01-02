# Relay activity and diagnostics

Open [relay.liamlangli.com](https://relay.liamlangli.com/) without signing
in. The [dashboard](dashboard/src/main.ns) runs Nanoscript compiled to
WebAssembly and reads the same-origin [activity API](src/dashboard.ns).
The relay handles indexing, pagination, sorting and compressed archives.
The browser handles the view, queries, formatting and CSV generation.
Use a WebGPU-enabled browser over HTTPS or localhost. WebAssembly and
JavaScript must be enabled. A startup error appears if WebGPU is unavailable.

## Reading the dashboard

The dashboard starts in English on every load. Select **中文** at the
top right for Chinese and **EN** to switch back. The language toggle
preserves the current data, day, page, filters and scroll offset.
Use Tab and Shift+Tab to focus controls. Enter and Space activate the
focused control. Navigate an open menu with the arrow keys, Page Up,
Page Down, Home and End. Escape closes the menu. The wheel, scrollbar
and touch gestures scroll the active menu or the page inside the canvas.

- **Overview** shows the running process. Rooms and members count live
  leases, including the 20-second reconnect window. TURN allocations are
  temporary. Byte, signaling and quota-drop counters reset on restart.
- **Activity** uses UTC days. When today is empty, the initial view
  selects the most recent populated day. Select **Today** to inspect today
  explicitly. Click an hour or an anonymous room tag to narrow the event
  list. Clear filters with **Reset**. The chart always covers the selected
  day, including hours whose details have rotated out.
- Choose 10, 25 or 50 events per page. Filter by event type or minimum
  bytes and sort by newest or largest. The visible live page refreshes
  every 15 seconds. Browsing earlier pages or past dates pauses refresh.
  **Export CSV** saves the current page as UTF-8 CSV with UTC timestamps
  and exact byte counts. Column names are stable. Event names follow the
  display language. The download stays on the device.
- A traffic row covers a sender's forwarded traffic during a UTC minute
  or until departure. The duration column is the age of the session at
  that event. Counts are forwarded packets for traffic rows and occurrences
  for summaries. Successful STUN replies, signaling, invalid targets,
  rejected credentials and quota drops are aggregated per minute.
- The service only measures bytes it forwards. Game traffic includes the
  encrypted envelope sent via UDP or WebSocket. TURN counts the forwarded
  payload, including ICE checks. Direct traffic, TLS overhead and dashboard
  responses are outside these counters. A TURN allocation alone does not
  imply game traffic used TURN.

For connectivity issues, pick the UTC date, click the room tag and compare
joins, channel changes, traffic and departure times. A late TURN request can
arrive after its WebSocket membership disappears. It is counted separately
from invalid credentials. To verify a switch to direct UDP, confirm that
the client's direct path still delivers messages while the relay's game
byte counter stays flat. A quiet counter alone cannot distinguish a direct
path from a stopped sender.

The dashboard is public. A random tag links a room's members and another
links a member's reconnects. Neither tag grants access. The archive has
no IP addresses, game IDs, room codes, scope digests, wire IDs, tokens,
SDP, candidates or packet contents. It does not track dashboard visitors.
Operational errors remain in the private journal and Nginx error log.

## Building and testing the page

From the repository root run

```sh
bin/nsc test nscode/ns_relay/dashboard
bin/nsc test --cpu nscode/ns_relay/dashboard
bin/nsc build nscode/ns_relay/dashboard
bin/nsc run --cpu tools/pack_relay_font.ns
make check-mesh CHROME="/Applications/Google Chrome.app/Contents/MacOS/Google Chrome"
```

The last command starts a local test relay, generates mesh traffic and
serves the built page with the same origin for the API. On Linux supply
the path to Chromium. With an already running local relay on port 8787
and recent mesh traffic, run `bin/nsc run --cpu test/mesh/dashboard.ns` by itself.
Set `NS_SCREENSHOT_DIR` to an existing directory to keep viewport captures.
For deployment, follow [dashboard releases](README.md#dashboard-releases).

The [page controller](dashboard/src/activity.ns) cancels superseded
requests. It checks the [numeric response](dashboard/src/data.ns) in a
second buffer before changing the displayed page. A failed request shows
an error and disables export. A successful retry restores the table.
The [controls](dashboard/src/controls.ns) and [chart](dashboard/src/chart.ns)
use [NS UI](../../lib/ui.ns) and `ui_icons`. The single WebGPU surface
renders text from MSDF atlases. The SDK forwards raw input, visibility,
fetches and file downloads. NS handles focus, control hit testing, dropdowns
and touch scrolling. The page has no DOM controls or Canvas 2D fallback.
The page label and keyboard navigation remain available, but screen readers
cannot traverse individual canvas controls as native form elements.
The browser sends no game traffic and opens no signaling connection.

## Querying a page

```sh
curl -fsS --compressed 'https://relay.liamlangli.com/v1/activity'
curl -fsS --compressed 'https://relay.liamlangli.com/v1/activity?size=25&kind=91&min=1024&order=1'
```

`GET /v1/activity` returns JSON. Parameters are decimal integers. Omit
unused parameters. Invalid, duplicate or unknown parameters return
HTTP 400. Requests above the Nginx rate limits return 429. Use the
loopback URL `http://127.0.0.1:8787/v1/activity` for local checks.

| Query | Default | Meaning |
| --- | --- | --- |
| `day` | today | UTC days since 1970-01-01. Use a value from `days` |
| `hour` | 0 | 0 for all, 1 for 00:00 through 00:59, up to 24 for 23:00 through 23:59 |
| `page` | 1 | One-based, clamped to the last matching page |
| `size` | 10 | 10, 25 or 50 rows |
| `order` | 0 | 0 for newest, 1 for largest byte count with newest first on ties |
| `min` | 0 | Inclusive minimum forwarded bytes |
| `kind` | 0 | 0 for all, 90 for interruption and error events, 91 for traffic, or one event code below |
| `room` | 0 | Numeric random tag from the fourth row field. The UI displays it in base 36 |
| `anchor` | 0 | Pass the first response's `anchor` with the same day and filters on subsequent pages to exclude newer arrivals |

`now` and `started` are Unix seconds. Each `days` entry contains
`[day, total_events, compressed_bytes]`. Each of the 24 `hours` entries
contains `[game_bytes, turn_bytes]`. The live totals are `game` and `turn`.
`count` counts matching retained records. `page`, `pages`, `size` and `anchor`
describe the returned page. Each `rows` element is a numeric tuple.

```text
[second_of_day, kind, path, room_tag, session_tag, bytes, count, session_age_seconds]
```

Path 0 means service-wide, 1 UDP, 2 WebSocket and 3 TURN. Zero is used for
inapplicable fields. UTC event time equals `day * 86400 + second_of_day`.

| Kind | Event | Kind | Event |
| --- | --- | --- | --- |
| 1 | Start | 2 | Room created |
| 3 | Member joined | 4 | Reconnected or rebound |
| 5 | WebSocket lost | 6 | Left |
| 7 | Lease expired | 8 | TURN allocation |
| 9 | Game forwarding | 10 | TURN forwarding |
| 11 | Room absent | 12 | Admission capacity reached |
| 13 | Credential failure | 14 | Quota drop |
| 15 | Signaling | 16 | Pre-upgrade counter snapshot |
| 17 | Destination absent | 18 | Invalid destination or room mismatch |
| 19 | STUN binding replies | 20 | Graceful shutdown |
| 21 | TURN request without live membership | | |

The initial deployment preserved the old process's final game, TURN and
signaling counters as three kind 16 rows. Path 1 combines UDP and WebSocket
for that snapshot. Their original timestamps and sessions were unavailable,
so these rows are excluded from hourly totals.

## Storage and recovery

`NS_RELAY_LOG_DIR` enables persistence. Give each process a separate private
directory. The [systemd unit](deploy/ns_relay.service) uses
`/var/lib/ns_relay` with mode 0700 and files with mode 0600. Keep this
directory separate from the Nginx document root. For a local persistence
test, use a private directory and run the stop command from another shell.

```sh
umask 077
export NS_RELAY_LOG_DIR="$PWD/bin/relay-local-state"
nscode/ns_relay/.bin/ns_relay

# In a second shell from the repository root
NS_RELAY_LOG_DIR="$PWD/bin/relay-local-state" NS_RELAY_STOP=1 nscode/ns_relay/.bin/ns_relay
```

- [activity.ns](src/activity.ns) retains 30 UTC days including today. Each
  day holds the latest 4,096 events. Overwrites preserve hourly totals.
  The UI shows a warning when earlier details have rotated out. Anchors
  cannot recover overwritten events.
- [archive.ns](src/archive.ns) maps each UTC day to `relay-<day % 30>.nsl`.
  The `NSL1` header stores the day and total event count. The body uses
  event codes, time deltas and unsigned base-128 integers, followed by
  16 bytes of a SHA-256 checksum. Normal snapshots are bounded below
  5 MiB across all 30 slots. Only fixed file names are used. Queries
  read bounded memory and never open files.
- A single worker atomically replaces a changed snapshot, normally at
  most once per five seconds. Clean minutes generate no disk writes.
  `systemctl stop` or `restart` requests a final flush through a private
  marker and waits for it. A crash, forced kill or disk failure can lose
  pending events and the current unfinished minute. Live memberships and
  temporary credentials never return from disk.
- `storage` is 0 for memory only, 1 for enabled storage and 2 for an
  archive warning. A failed write is retried after 30 seconds. A damaged
  snapshot is isolated as `.nsl.bad`. The service can persist new events
  in its place. A second unreadable file for that slot blocks writes to
  the slot while the previous damaged copy exists.

For a warning, check the private files, free space and service journal.
Keep a private copy of damaged files before moving them aside. During an
idle period, stop the service, move the affected `.bad` out of the state
directory, restore a known-good snapshot if needed, and start the service.
Do not replace a newer healthy snapshot with older data. Verify `storage`
and the selected day's record count after startup.

```sh
sudo journalctl -u ns_relay -n 50 --no-pager
sudo ls -l /var/lib/ns_relay/
sudo du -sh /var/lib/ns_relay/
df -h /var/lib
curl -fsS 'http://127.0.0.1:8787/v1/activity?size=10'
```
