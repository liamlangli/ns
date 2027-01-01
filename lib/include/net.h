// net.h
// ---------------------------------------------------------------------------
// Native TCP / UDP socket primitives exposed through lib/net.ns. Array
// arguments point to their payload and callers supply the buffer lengths.
// net_recv and net_udp_recv use thread-local staging. The datagram API
// writes directly to a caller-owned endpoint and packet buffer.
//
// Sockets are identified by their integer file descriptor. Blocking calls
// release the Nanoscript interpreter lock, so they are suitable for worker
// tasks. Each worker has independent receive/UDP-reply staging state.
//
// Two implementations provide the same symbols:
//   * lib/src/net.c        -- Linux + macOS (BSD sockets)
//   * (Windows uses the same file, guarded with Winsock)
#ifndef NS_NET_H
#define NS_NET_H

#include <stdint.h>

// ---- TCP ------------------------------------------------------------------

// Create a TCP socket bound to `port` on all interfaces and start listening.
// Sets SO_REUSEADDR so a restarted server can re-bind immediately. Returns the
// listening socket fd, or -1 on error.
int net_tcp_listen(int port);
int net_tcp_listen_local(int port);

// Block until a client connects to the listening socket `server_fd`. Returns
// the connected client fd, or -1 on error.
int net_tcp_accept(int server_fd);
int net_set_nonblocking(int fd, int enabled);

// Open a TCP connection to `host` (a hostname or dotted-quad) on `port`.
// Returns the connected socket fd, or -1 on error.
int net_tcp_connect(const char *host, int port);

// ---- UDP ------------------------------------------------------------------

// Create a UDP socket bound to `port` on all interfaces (for receiving).
// Returns the socket fd, or -1 on error.
int net_udp_bind(int port);

// Bind with SO_REUSEADDR enabled. This is intended for fixed LAN discovery
// ports, where several local processes may listen for the same broadcast.
int net_udp_bind_reuse(int port);

// Create an unbound UDP socket (for sending with net_udp_send). Returns the
// socket fd, or -1 on error.
int net_udp_socket(void);

// Allow or refuse datagrams to IPv4 broadcast addresses on `fd`.
int net_udp_set_broadcast(int fd, int enabled);

// ---- receive (into the calling thread's buffer) ---------------------------

// Receive up to the buffer capacity from a connected TCP socket `fd` into the
// calling thread's receive buffer. Returns the number of bytes read (0 when
// the peer has closed the connection), or -1 on error.
int net_recv(int fd);

// Receive one UDP datagram on `fd` into the calling thread's receive buffer,
// remembering the sender so net_udp_reply() can answer it. Returns the byte
// count, or -1.
int net_udp_recv(int fd);

// Receive without blocking. Returns bytes read (>0), 0 when nothing is ready,
// -1 when the peer closed the connection, and -2 on error. Use on a socket put
// into nonblocking mode with net_set_nonblocking().
int net_recv_try(int fd);

// NUL-terminated text view, valid until the next receive on this thread.
const char *net_buf_text(void);
// Number of bytes currently held in the calling thread's receive buffer.
int net_buf_len(void);

// Byte `i` of the calling thread's receive buffer as 0..255, or -1.
int net_buf_byte(int i);

// Copy up to `max` staged bytes into `dst` at `dst_offset`. Returns the count.
int net_buf_read(unsigned char *dst, int dst_offset, int max);
int net_buf_read_range(unsigned char *dst, int offset, int start, int size);

// IPv4 address and UDP port of the sender remembered by net_udp_recv(). The
// address is exposed one octet at a time so the FFI surface remains scalar.
int net_udp_sender_address_byte(int index);
int net_udp_sender_port(void);

// ---- send -----------------------------------------------------------------

// Send `len` bytes of `data` over the connected socket `fd`. The length is
// explicit so binary payloads (with embedded NULs) are sent correctly. Returns
// the number of bytes sent, or -1 on error.
int net_send(int fd, const char *data, int len);

// Send the NUL-terminated text `s` over `fd` (convenience for header/text
// lines). Returns the number of bytes sent, or -1.
int net_send_str(int fd, const char *s);

// Send `len` raw bytes of `data`. Use for binary payloads: a `str` stops at the
// first NUL byte. Returns bytes sent, or -1.
int net_send_bytes(int fd, const unsigned char *data, int len);

// Send the first `len` bytes of the calling thread's receive buffer over `fd`.
// This lets a server forward exactly what net_recv() read without copying the
// bytes back out through the FFI (e.g. an echo server). Returns bytes sent, or
// -1.
int net_send_buf(int fd, int len);

// Reply to the sender of the most recent net_udp_recv() on `fd`. Returns the
// number of bytes sent, or -1.
int net_udp_reply(int fd, const char *data, int len);

// Binary forms of UDP reply/send for protocol frames containing NUL bytes.
int net_udp_reply_bytes(int fd, const unsigned char *data, int len);

// Send a UDP datagram from `fd` to `host`:`port`. Returns bytes sent, or -1.
int net_udp_send(int fd, const char *host, int port, const char *data, int len);
int net_udp_send_bytes(int fd, const char *host, int port, const unsigned char *data, int len);

// ---- file helpers ---------------------------------------------------------

// Size of the file at `path` in bytes, or -1 when it does not exist / is not a
// regular file.
int net_file_size(const char *path);

// Stream the contents of the file at `path` over the socket `fd`. Returns the
// number of body bytes sent, or -1 when the file cannot be opened.
int net_send_file(int fd, const char *path);

// ---- lifecycle ------------------------------------------------------------

// Close the socket `fd`. Returns 0 on success, -1 on error.
int net_close(int fd);

// Endpoints are 18 bytes. The last two hold the port in network byte order.
int net_endpoint(const char *host, int port, int family, unsigned char *endpoint);
int net_datagram_open(int port, int family, int reuse);
int net_datagram_port(int fd);
int net_datagram_recv(int fd, unsigned char *endpoint, unsigned char *data, int capacity);
int net_datagram_send(int fd, const unsigned char *endpoint, const unsigned char *data, int size);
int net_wait_read(const int *fds, int count, int *ready, int timeout_ms);
int64_t net_clock_ms(void);
int net_move(unsigned char *dst, int offset, const unsigned char *src, int start, int size);
int net_equal(const unsigned char *a, int start, const unsigned char *b, int offset, int size);
int net_browser(void);
int net_rtc_open(const char *url, const char *scope, int port, int local_id);
int net_rtc_ready(int handle, unsigned char *tag);
int net_rtc_peer(int handle, int id, int action, const unsigned char *credentials);
int net_rtc_send(int handle, int peer, const unsigned char *data, int size, int secure);
int net_rtc_recv(int handle, unsigned char *data, int capacity);
void net_rtc_close(int handle);
int net_random_bytes(unsigned char *dst, int size);
int net_digest(int algorithm, const unsigned char *key, int key_size, const unsigned char *data, int size, unsigned char *output);
int net_aes_ctr(const unsigned char *key, const unsigned char *counter, unsigned char *data, int offset, int size);

// ---- QoS & Bonjour LAN service discovery ----------------------------------

int net_udp_set_voice_qos(int fd);
int net_bonjour_publish(const char *name, const char *regtype, int port, const char *txt);
void net_bonjour_unpublish(int handle);
int net_bonjour_browse_start(const char *regtype);
void net_bonjour_browse_stop(int handle);
int net_bonjour_count(int handle);
const char *net_bonjour_name(int handle, int index);
const char *net_bonjour_ip(int handle, int index);
int net_bonjour_port(int handle, int index);
const char *net_bonjour_txt(int handle, int index);

#endif // NS_NET_H
