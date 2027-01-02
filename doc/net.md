# Networking, HTTP and static file serving

For a game with 2–8 players, start with [net_mesh](net_mesh.md). Its Nanoscript
code uses the native datagram and OS crypto functions in `net`, or the browser
WebRTC adapter. Games can still use the original low-level modules directly.

- **`net`** — TCP / UDP socket primitives.
- **`http`** — minimal HTTP/1.1 helpers built on `net`, including a complete
  static file server.

Both are implemented in C (`lib/src/net.c`, `lib/src/http.c`, plus
`lib/src/http.apple.m` on macOS for async `NSURLSession` fetches) and built as
shared libraries (`net.dylib`/`.so`/`.dll`, `http.dylib`/`.so`/`.dll`) and
static archives (`libnet.a`, `libhttp.a`), resolved at runtime through FFI.
The ns bindings live in `lib/net.ns` and `lib/http.ns`.

## FFI shape

The interface is restricted to the FFI
subset that marshals reliably from inside an ns function body:

- scalar `i32` arguments and return values, and
- `str` and `[u8]` arguments for text and binary payloads.

It never returns a `ref struct` (`http_fetch_body` is the one call that returns
a `str`). Received bytes are staged in a thread-local (`ns_thread_local`)
receive buffer and read back one byte at a time with `net_buf_byte()`, or
copied out in bulk into a `[u8]` with `net_buf_read()` when a payload is large;
payloads are sent with an explicit length (pass `s.len`) so binary data is
handled correctly, and `net_send_bytes()` sends a `[u8]` for protocol frames
that contain NUL bytes. Blocking `net_*` socket calls yield the VM lock while
waiting so servers and clients can run concurrently in worker tasks (`use task`).
A server calls `net_tcp_listen()` once and then loops over `net_tcp_accept()`.
A program with its own frame loop instead sets `net_set_nonblocking()` and polls
with `net_recv_try()`, which separates "nothing ready" from a closed peer.

## Static file server

The headline feature is a one-call static file server:

```ns
use http

fn main() {
    let r = http_serve_static(18080, "sample/ns")
}
```

`http_serve_static` binds the port, accepts connections, maps each request path
to a file beneath the root (rejecting `../` traversal), serves it with a
`Content-Type` inferred from the extension, maps directory requests to
`index.html`, and answers 404 for anything missing. The
[HTTP sample](../sample/ns/http_server.ns) serves `sample/ns/` on all interfaces.

## TCP echo server

A custom server runs the accept loop in ns on top of the primitives:

```ns
use net

fn main() {
    let server = net_tcp_listen_local(17000)
    if server >= 0 {
        for i in 0 ..< 16 {
            let client = net_tcp_accept(server)
            if client >= 0 {
                let n = net_recv(client)          // read into the shared buffer
                if n > 0 {
                    let w = net_send_buf(client, n) // echo it straight back
                }
                let d = net_close(client)
            }
        }
        let d = net_close(server)
    }
}
```

The [echo sample](../sample/ns/tcp_echo.ns) listens on loopback only.
See the [client commands](../sample/README.md#networking) for both servers.

## Custom HTTP handling

For dynamic responses, run the loop yourself, parse each request with
`http_recv_request()`, route on the parsed path (`http_path_len()` /
`http_path_byte()`), and reply with `http_send_response()`,
`http_send_file()`, or `http_send_status()`:

```ns
use net
use http

fn path_is(s: str) bool {
    if http_path_len() != s.len { return false }
    for i in 0 ..< s.len {
        if http_path_byte(i) != (s[i] as i32) { return false }
    }
    return true
}

fn main() {
    let server = net_tcp_listen(8081)
    if server >= 0 {
        for i in 0 ..< 16 {
            let client = net_tcp_accept(server)
            if client >= 0 {
                let method = http_recv_request(client)
                if path_is("/hello") {
                    let body = "hello\n"
                    let r = http_send_response(client, 200, "text/plain", body, body.len)
                }
                if path_is("/hello") == false {
                    let r = http_send_status(client, 404)
                }
                let d = net_close(client)
            }
        }
        let d = net_close(server)
    }
}
```

## HTTP client

`http_get` connects, sends the request, and hands back a socket fd whose
response is read with `net_recv`:

```ns
use net
use http

let fd = http_get("example.com", 80, "/")
if fd >= 0 {
    let n = net_recv(fd)            // first chunk of the response
    let first = net_buf_byte(0)     // 'H'
    let d = net_close(fd)
}
```

## UDP

```ns
use net

let fd = net_udp_bind(9000)
let n = net_udp_recv(fd)            // receive one datagram (sender remembered)
let r = net_udp_reply(fd, "pong", 4) // answer that sender
let d = net_close(fd)
```

LAN discovery can bind a shared well-known port with
`net_udp_bind_reuse()`. A sending socket enables IPv4 broadcast with
`net_udp_set_broadcast()`, then sends a binary request with
`net_udp_send_bytes()`. After `net_udp_recv()`, the four
`net_udp_sender_address_byte()` values and `net_udp_sender_port()` identify the
advertising peer; `net_udp_reply_bytes()` returns a binary response without
encoding embedded NUL bytes as text.

## Dual-stack datagrams

`net_datagram_open(port, family, reuse)` opens a nonblocking UDP socket.
Family 4 and 6 select IPv4 and IPv6. Family 0 requests dual stack, with an
IPv4 fallback. Port 0 lets the OS pick a port. Read it with
`net_datagram_port(fd)` and close with `net_close(fd)`. The original
`net_udp_*` API retains its IPv4 behavior.

Use an 18-byte `[u8]` endpoint buffer with `net_endpoint(host, port, family, endpoint)`.
It stores the IPv6 address (IPv4 mapped when needed) and big-endian port.
The result is 4, 6, or -1. Resolve once before entering a frame loop.
`net_datagram_recv(fd, endpoint, data, data.len)` fills the sender endpoint and
returns a byte count, or zero when idle. `net_datagram_send(fd, endpoint, data, n)`
sends without a DNS query. The server blocks in `net_wait_read(fds, count,
ready, timeout_ms)` and reads the returned number of indices from `ready`.
Both integer arrays must have at least `count` elements, up to 512.
Native buffer calls receive raw pointers. Always supply valid offsets and
lengths within the backing arrays.

## Reference

### `net`

| Function | Description |
| --- | --- |
| `net_tcp_listen(port) i32` | Bind+listen on all interfaces; listening fd or -1. |
| `net_tcp_listen_local(port) i32` | Bind+listen on the loopback interface only; listening fd or -1. |
| `net_tcp_accept(server_fd) i32` | Block for a client; client fd or -1. |
| `net_set_nonblocking(fd, enabled) i32` | Enable or disable nonblocking I/O on a socket; 0 or -1. |
| `net_tcp_connect(host, port) i32` | Connect; socket fd or -1. |
| `net_udp_bind(port) i32` | UDP socket bound for receiving; fd or -1. |
| `net_udp_bind_reuse(port) i32` | UDP bind with `SO_REUSEADDR`, for shared discovery ports. |
| `net_udp_socket() i32` | Unbound UDP socket for sending; fd or -1. |
| `net_udp_set_broadcast(fd, enabled) i32` | Toggle IPv4 broadcast sends; 0 or -1. |
| `net_recv(fd) i32` | TCP read into thread-local receive buffer; byte count (0=closed) or -1. |
| `net_recv_try(fd) i32` | Nonblocking read; bytes, 0 = nothing ready, -1 = closed, -2 = error. |
| `net_udp_recv(fd) i32` | Receive one datagram (remembers sender); count or -1. |
| `net_buf_len() i32` | Bytes in the thread-local receive buffer. |
| `net_buf_byte(i) i32` | Byte `i` (0..255), or -1 out of range. |
| `net_buf_read(data, offset, max) i32` | Bulk copy of the thread-local receive buffer into a `[u8]`; bytes copied. |
| `net_buf_read_range(data, offset, start, size) i32` | Copy staged bytes starting at `start` into the given array. |
| `net_clock_ms() i64` | Monotonic milliseconds for network timers. |
| `net_udp_sender_address_byte(index) i32` | Octet 0..3 of the last UDP sender's IPv4 address. |
| `net_udp_sender_port() i32` | Port of the last UDP sender. |
| `net_send(fd, data, len) i32` | Send `len` bytes; pass `s.len`. Bytes sent or -1. |
| `net_send_str(fd, s) i32` | Send NUL-terminated text; bytes sent or -1. |
| `net_send_bytes(fd, data, len) i32` | Send raw `[u8]` bytes; use for payloads with NULs. |
| `net_send_buf(fd, len) i32` | Forward the first `len` bytes of the thread-local receive buffer. |
| `net_udp_reply(fd, data, len) i32` | Reply to the last datagram's sender. |
| `net_udp_reply_bytes(fd, data, len) i32` | Binary `[u8]` reply to the last datagram's sender. |
| `net_udp_send(fd, host, port, data, len) i32` | Send a datagram to host:port. |
| `net_udp_send_bytes(fd, host, port, data, len) i32` | Send a binary `[u8]` datagram. |
| `net_file_size(path) i32` | File size, or -1 if missing / not a regular file. |
| `net_send_file(fd, path) i32` | Stream a file over `fd`; bytes sent or -1. |
| `net_close(fd) i32` | Close the socket; 0 or -1. |

### `http`

| Function | Description |
| --- | --- |
| `http_recv_request(fd) i32` | Read+parse one request; method code (`HTTP_*`) or -1. |
| `http_method() i32` | Method code of the last parsed request. |
| `http_path_len() i32` | Length of the decoded request path. |
| `http_path_byte(i) i32` | Byte `i` of the decoded path, or -1. |
| `http_websocket_is_upgrade() bool` | True if the last parsed request is a WebSocket upgrade. |
| `http_websocket_accept(fd) i32` | Complete the RFC 6455 handshake on `fd`; 0 or -1. |
| `http_websocket_accept_bytes(fd, request, size) i32` | Complete the handshake from an already buffered GET request of at most 8,192 bytes. |
| `http_websocket_send_text(fd, text, len) i32` | Send a text WebSocket frame on `fd`; bytes sent or -1. |
| `http_send_response(fd, status, content_type, body, body_len) i32` | Full response; 0 or -1. |
| `http_send_file(fd, path) i32` | 200 with file body + inferred type; body bytes or -1. |
| `http_send_status(fd, status) i32` | Status-only response with a small HTML body. |
| `http_serve_static(port, root) i32` | Complete blocking static file server. |
| `http_get(host, port, path) i32` | Connect + send GET; fd to read with `net_recv`, or -1. |
| `http_fetch_start(method, url, headers, body, timeout_ms) i32` | Start an async HTTP/HTTPS request (`headers` newline-separated); returns handle or -1. |
| `http_fetch_status(handle) i32` | 0 pending, >0 HTTP status code, -1 error/timeout, -2 invalid handle. |
| `http_fetch_body(handle) str` | Response body of a completed async fetch. |
| `http_fetch_release(handle)` | Release an async fetch handle. |

Method codes: `HTTP_GET=0`, `HTTP_HEAD=1`, `HTTP_POST=2`, `HTTP_PUT=3`,
`HTTP_DELETE=4`, `HTTP_OTHER=5`.
