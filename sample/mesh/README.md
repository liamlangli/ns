# Gate Run

Steer the white dot with the pointer through the highlighted ring. Six gates
make a lap. Play with 2–8 people, each running one native window or browser
page. The table shows the other players' gates, connection path, round-trip
time, estimated packet loss and bidirectional bytes per second.

## Native

Build with this checkout's SDK from the repository root.

```sh
make bin/ns shared
bin/ns run sample/mesh
```

The first player creates a room. Click the code at the top right to copy it.
The other players copy the invitation, then click **Join Room**. In a browser,
paste with Ctrl+V or Cmd+V on the page before clicking. A native player can
also start directly in the room.

```sh
NS_CODE=REPLACE_WITH_INVITE bin/ns run sample/mesh
```

Set `NS_LAN=1` on every native machine for an offline LAN session. Share
the code the same way. Allow local network access and UDP broadcast.

## Browser

```sh
(cd sample/mesh && ../../bin/ns run wasm)
```

Open the printed localhost address. Append `#` and the invitation to that
URL to join directly. The fragment stays in the browser. To serve the
built files from `sample/mesh/.bin/wasm/` on another host, use HTTPS.

The [game](src/race.ns) owns movement and scoring. It encodes two normalized
16-bit coordinates and a 32-bit gate count and sends the latest eight bytes
at up to 25 Hz. See [net_mesh](../../doc/net_mesh.md) for API details and
[ns_relay](../../nscode/ns_relay/README.md) for network tests.
