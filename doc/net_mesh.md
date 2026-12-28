# Multiplayer with net_mesh

Use `net_mesh` for a full mesh of 2–8 players. Each peer has at most seven
links. There is no host election or peer forwarding. Game code decides what
messages mean, how to simulate the game, and which player can change state.

## Start a room

```ns
use std
use net_mesh

let room = net_room {}
let message = [u8](NET_MAX_MESSAGE)

fn connect(code: str) {
    if code == "" {
        room = net_create("studio.my_game")
        print(`Invite {room.code}\n`)
    } else {
        room = net_join("studio.my_game", code)
    }
}

fn update() {
    if net_poll(ref room) < 0 { return }
    loop true {
        let size = net_receive(ref room, message)
        if size <= 0 { break }
        print(`{room.sender} sent {size} bytes in mode {room.mode}\n`)
    }
}

fn post_position(x: u8, y: u8) bool {
    message[0] = x
    message[1] = y
    return net_post(ref room, 0, NET_LATEST, message, 2)
}

fn shutdown() { net_leave(ref room) }
```

Connect once, run `update` every frame and call `shutdown` when done. Open
performs native DNS resolution once. Membership, probing, receive and send
work proceeds in `net_poll`. Keep one owner for each live `net_room` and pass
it by `ref`. Its arrays and OS handles share storage if copied. Poll even
when the game is idle. A suspended browser tab may stop polling.

The [Gate Run sample](../sample/mesh/README.md) has runnable native and
browser entry points. The [relay manual](../nscode/ns_relay/README.md)
covers self-hosting and maintenance. To investigate connectivity, compare
local path and receipt counters with the [public dashboard](https://relay.liamlangli.com/).
Its [event history](../nscode/ns_relay/activity.md) counts forwarded bytes.
Direct packets are visible only to the peers.

## Calls

| Call | Result |
| --- | --- |
| `net_create(game_id)` | Create an invitation on the default service, version 1. |
| `net_join(game_id, code)` | Join using a 20-character invitation. |
| `net_lan(game_id, code)` | Native LAN only. Empty code creates. No DNS or server needed. |
| `net_room_open(game_id, version, code, server, port)` | Explicit configuration. Empty code creates. Empty server selects LAN. |
| `net_poll(ref room)` | Advance timers, process a bounded batch and return `room.status`. |
| `net_count(ref room)` | Remote members, excluding self. Check each path for readiness. |
| `net_peer_at(ref room, slot)` | Snapshot for a slot from 0 through 6. An empty slot has ID zero. |
| `net_peer_index(ref room, id)` | Find the slot for a peer ID, or -1. |
| `net_path_name(path)` | Short label for telemetry. |
| `net_post(ref room, id, mode, bytes, size)` | Copy 1–16,000 bytes into the send queue. ID zero means all peers. |
| `net_receive(ref room, bytes)` | Return message size and set `room.sender` and `room.mode`. Zero means empty. A negative size means retry with that many bytes of capacity. |
| `net_leave(ref room)` | Best-effort leave and release resources. Safe to call again. |

A failed post returns false without modifying any destination queue. This
can mean no destination, an invalid mode or size, or a full queue. Retry
reliable messages on a later frame. A successful post means the library
accepted the bytes. Delivery still requires polling and a live session.

Use a distinct ASCII game ID of 1–64 letters, digits, dots, hyphens or
underscores. Increment the positive integer version for incompatible payload
formats. The default endpoint is `relay.liamlangli.com` with UDP 3478 and
`wss://relay.liamlangli.com/v1/mesh`. Supply a hostname and UDP port to
override it. For development use `127.0.0.1` on native and
`ws://127.0.0.1:8787` on the browser. Plain WebSocket is restricted to
loopback. The browser requires a secure context or localhost.

## Transport modes

| Mode | Use | Behavior |
| --- | --- | --- |
| `NET_ORDERED` | Commands, ordered events | Retain, retransmit and deliver once in sequence. A gap blocks this stream. |
| `NET_RELIABLE` | Independent events | Retransmit and deliver each complete message once, without waiting for earlier messages. |
| `NET_UNRELIABLE` | Transient effects | Send fragments once. Missing fragments can discard the message. |
| `NET_LATEST` | Positions or input snapshots | Coalesce queued state and ignore superseded sequences. One latest stream per pair. |

The transport has a separate eight-message window per mode and peer. A
1,000-byte fragment fits the encrypted packet below 1,200 bytes. Each
fragment has an ACK. The sender increases the flight window additively on
success and halves it on timeout. Retries use a smoothed RTT, deviation,
a frame scheduling margin and bounded backoff. Timeouts retire unreliable
fragments. Retained buffers grow on demand and are reused. There is no
server-side retransmission or game simulation.

`net_stats` exposes `id`, `path`, `rtt_ms`, `loss_per_mille`, `bytes_per_second`,
`sent`, `received` and `relayed` (outbound relay bytes). RTT starts at zero.
Loss estimates fragment timeouts per thousand outcomes, including lost ACKs
and late delivery. Divide by ten for percent. Bandwidth includes outgoing
and incoming mesh packets. It excludes IP, WebSocket, DTLS and TURN framing.

## Paths and reconnects

Native peers probe the observed UDP address from the same socket that
registered with the service. Authenticated LAN beacons can reveal a shorter
local path. IPv4 and IPv6 use separate sockets. The public deployment
currently advertises IPv4. Native LAN discovery uses IPv4 broadcast on UDP
41862. Firewalls and Wi-Fi client isolation can block discovery.

Browser peers use an unordered WebRTC data channel with browser retries
disabled. ICE tries direct candidates with STUN first. After two seconds
without a usable channel, the WebSocket carries fallback packets. On a
subsequent roster update, the offerer can add room-scoped TURN and restart
ICE. A direct browser pair needs no initial TURN allocation. Browser and
native pairs use the encrypted UDP-to-WebSocket bridge. Native clients
require outbound UDP to the service. Browser LAN-only discovery is unavailable.

Path values are `NET_PENDING`, `NET_UDP4`, `NET_UDP6`, `NET_WEBRTC`,
`NET_RELAY` and `NET_TURN`. Each outgoing packet uses one path. A verified
direct route stops game forwarding for that pair. Discovery, ICE checks
and membership heartbeats can continue. Losing the route resumes probing
and fallback. A changed NAT address with a valid credential preserves the
send window. After a lease expires or service state is lost, a new membership
generation resets the reliable windows even if an earlier leave was missed.
Delayed packets from the old windows are discarded. LAN peers keep suspended
windows while the original slot remains free. Games should refresh their own
state on membership changes.

Status values are `NET_CONNECTING`, `NET_ONLINE`, `NET_RECONNECTING`,
`NET_INVALID`, `NET_FULL`, `NET_MISSING`, `NET_IO_ERROR` and `NET_CLOSED`.
Negative results are terminal. Call `net_leave` before replacing the room.
LAN membership is local and best effort. Keep LAN groups at eight or fewer.

## Trust model

The invitation is a random 100-bit group secret. Share it privately. The
canonical scope is `ns1/<game_id>/<version>/<code>`. Distinct one-byte
prefixes 1, 2 and 3 select SHA-256 outputs for the 24-byte room identifier
and separate 32-byte encryption and authentication keys. The service sees
the identifier, addresses, packet sizes and timing. It never needs the code
or game plaintext.

Native OS crypto and Web Crypto perform AES-256-CTR with a fresh 96-bit
random nonce and a 32-bit block counter. HMAC-SHA-256 over header and
ciphertext is truncated to 16 bytes and verified before decryption. The
browser also uses WSS and WebRTC transport protection. Native UDP membership
control uses a source challenge and temporary bearer token. It is visible
on the network. Room membership and message authentication are capability
based. Anyone with the code can produce group-authenticated data. This
provides neither verified player accounts nor protection against cheating
by a member. Keep authoritative decisions in the game.
