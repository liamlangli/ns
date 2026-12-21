// net.c
// ---------------------------------------------------------------------------
// Native TCP / UDP socket primitives declared in lib/include/net.h. The whole
// interface is scalar (plus `str` arguments) so it marshals through the ns
// interpreter's FFI; see net.h for the rationale. All cross-FFI state -- the
// shared receive buffer and the remembered UDP sender -- lives in file-scope
// statics.
//
// One file serves both POSIX (Linux + macOS) and Windows; the platform-specific
// socket calls are bridged with a few macros so the bodies below stay shared.
#include "net.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#ifdef NS_WIN
    #include <winsock2.h>
    #include <ws2tcpip.h>
    typedef int socklen_t;
    #define NS_SOCK_ERR    SOCKET_ERROR
    #define ns_close_sock(fd) closesocket(fd)
#else
    #include <fcntl.h>
    #include <unistd.h>
    #include <arpa/inet.h>
    #include <netdb.h>
    #include <sys/socket.h>
    #include <sys/stat.h>
    #include <sys/types.h>
    #include <netinet/in.h>
    #define NS_SOCK_ERR    (-1)
    #define ns_close_sock(fd) close(fd)
#endif

#ifndef ns_thread_local
#if defined(_MSC_VER)
    #define ns_thread_local __declspec(thread)
#else
    #define ns_thread_local _Thread_local
#endif
#endif

// Per-thread staging keeps net_recv()/net_buf_byte() pairs independent when
// Nano Script dispatches blocking socket work to multiple worker tasks.
#define NS_NET_BUF_CAP 65536
static ns_thread_local char g_buf[NS_NET_BUF_CAP];
static ns_thread_local int g_buf_len = 0;

// Sender of the most recent net_udp_recv(), so net_udp_reply() can answer it.
#ifndef NS_WIN
static ns_thread_local struct sockaddr_in g_udp_from;
static ns_thread_local socklen_t g_udp_from_len = 0;
#else
static ns_thread_local struct sockaddr_in g_udp_from;
static ns_thread_local int g_udp_from_len = 0;
#endif

// One-time Winsock initialisation (no-op elsewhere).
static int net_startup(void) {
#ifdef NS_WIN
    static int started = 0;
    if (!started) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return -1;
        started = 1;
    }
#endif
    return 0;
}

// ---- TCP ------------------------------------------------------------------

static int net_tcp_listen_address(int port, unsigned long address) {
    if (net_startup() != 0) return -1;

    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof(yes));
#ifdef SO_NOSIGPIPE
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, (const char *)&yes, sizeof(yes));
#endif

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(address);
    addr.sin_port = htons((unsigned short)port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == NS_SOCK_ERR) {
        ns_close_sock(fd);
        return -1;
    }
    if (listen(fd, 128) == NS_SOCK_ERR) {
        ns_close_sock(fd);
        return -1;
    }
    return fd;
}

int net_tcp_listen(int port) { return net_tcp_listen_address(port, INADDR_ANY); }

int net_tcp_listen_local(int port) { return net_tcp_listen_address(port, INADDR_LOOPBACK); }

int net_tcp_accept(int server_fd) {
    struct sockaddr_in client;
    socklen_t len = sizeof(client);
    int fd = (int)accept(server_fd, (struct sockaddr *)&client, &len);
    if (fd < 0) return -1;
#ifdef SO_NOSIGPIPE
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, (const char *)&yes, sizeof(yes));
#endif
    return fd;
}

int net_set_nonblocking(int fd, int enabled) {
#ifdef NS_WIN
    u_long mode = enabled ? 1 : 0;
    return ioctlsocket((SOCKET)fd, FIONBIO, &mode) == 0 ? 0 : -1;
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    if (enabled) flags |= O_NONBLOCK;
    else flags &= ~O_NONBLOCK;
    return fcntl(fd, F_SETFL, flags) == 0 ? 0 : -1;
#endif
}

int net_tcp_connect(const char *host, int port) {
    if (net_startup() != 0) return -1;

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    struct addrinfo hints;
    struct addrinfo *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) return -1;

    int fd = (int)socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        return -1;
    }
    if (connect(fd, res->ai_addr, (socklen_t)res->ai_addrlen) == NS_SOCK_ERR) {
        ns_close_sock(fd);
        freeaddrinfo(res);
        return -1;
    }
    freeaddrinfo(res);
    return fd;
}

// ---- UDP ------------------------------------------------------------------

static int net_udp_bind_options(int port, int reuse) {
    if (net_startup() != 0) return -1;

    int fd = (int)socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;

    if (reuse) {
        int yes = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof(yes));
#ifdef SO_REUSEPORT
        setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, (const char *)&yes, sizeof(yes));
#endif
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((unsigned short)port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == NS_SOCK_ERR) {
        ns_close_sock(fd);
        return -1;
    }
    return fd;
}

int net_udp_bind(int port) { return net_udp_bind_options(port, 0); }

int net_udp_bind_reuse(int port) { return net_udp_bind_options(port, 1); }

int net_udp_socket(void) {
    if (net_startup() != 0) return -1;
    int fd = (int)socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    return fd;
}

int net_udp_set_broadcast(int fd, int enabled) {
    int value = enabled ? 1 : 0;
    return setsockopt(fd, SOL_SOCKET, SO_BROADCAST,
                      (const char *)&value, sizeof(value)) == 0 ? 0 : -1;
}

// ---- receive --------------------------------------------------------------

int net_recv(int fd) {
    int n = (int)recv(fd, g_buf, NS_NET_BUF_CAP, 0);
    if (n < 0) {
        g_buf_len = 0;
        return -1;
    }
    g_buf_len = n;
    return n;
}

int net_udp_recv(int fd) {
    g_udp_from_len = sizeof(g_udp_from);
    int n = (int)recvfrom(fd, g_buf, NS_NET_BUF_CAP, 0,
                          (struct sockaddr *)&g_udp_from, (socklen_t *)&g_udp_from_len);
    if (n < 0) {
        g_buf_len = 0;
        return -1;
    }
    g_buf_len = n;
    return n;
}

// Receive without blocking, distinguishing "nothing ready" from a closed peer.
// net_recv() collapses both into -1, which a poll loop cannot act on.
int net_recv_try(int fd) {
    int n = (int)recv(fd, g_buf, NS_NET_BUF_CAP, 0);
    if (n > 0) {
        g_buf_len = n;
        return n;
    }
    g_buf_len = 0;
    if (n == 0) return -1; // peer closed
#ifdef NS_WIN
    int err = WSAGetLastError();
    if (err == WSAEWOULDBLOCK) return 0;
#else
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
#endif
    return -2;
}

int net_buf_len(void) { return g_buf_len; }

// Bulk copy from the receive buffer into a caller-owned byte array. Reading a
// 64 KB payload one net_buf_byte() call at a time costs 65536 FFI calls; this
// is one. Returns the number of bytes copied.
int net_buf_read(unsigned char *dst, int dst_offset, int max) {
    if (!dst || dst_offset < 0 || max <= 0) return 0;
    int n = g_buf_len;
    if (n > max) n = max;
    if (n <= 0) return 0;
    memcpy(dst + dst_offset, g_buf, (size_t)n);
    return n;
}

int net_udp_sender_address_byte(int index) {
    if (g_udp_from_len == 0 || index < 0 || index > 3) return -1;
    const unsigned char *address = (const unsigned char *)&g_udp_from.sin_addr.s_addr;
    return (int)address[index];
}

int net_udp_sender_port(void) {
    if (g_udp_from_len == 0) return -1;
    return (int)ntohs(g_udp_from.sin_port);
}

int net_buf_byte(int i) {
    if (i < 0 || i >= g_buf_len) return -1;
    return (int)(unsigned char)g_buf[i];
}

// ---- send -----------------------------------------------------------------

// Send the whole buffer, looping over partial writes. A peer that closes mid
// write is an error: reporting the partial count as success made HTTP bodies
// look complete while their Content-Length promised more.
static int net_send_all(int fd, const char *data, int len) {
    int sent = 0;
    while (sent < len) {
#ifdef MSG_NOSIGNAL
        int n = (int)send(fd, data + sent, (size_t)(len - sent), MSG_NOSIGNAL);
#else
        int n = (int)send(fd, data + sent, (size_t)(len - sent), 0);
#endif
        if (n <= 0) return -1;
        sent += n;
    }
    return sent;
}

int net_send(int fd, const char *data, int len) {
    if (len < 0) return -1;
    return net_send_all(fd, data, len);
}

// Send raw bytes from a caller-owned array. `net_send` takes a `str`, which
// cannot carry an embedded NUL, so binary protocol frames use this instead.
int net_send_bytes(int fd, const unsigned char *data, int len) {
    if (!data || len <= 0) return 0;
    return net_send_all(fd, (const char *)data, len);
}

int net_send_str(int fd, const char *s) {
    if (!s) return -1;
    return net_send_all(fd, s, (int)strlen(s));
}

int net_send_buf(int fd, int len) {
    if (len < 0 || len > g_buf_len) len = g_buf_len;
    return net_send_all(fd, g_buf, len);
}

int net_udp_reply(int fd, const char *data, int len) {
    if (g_udp_from_len == 0 || len < 0) return -1;
    return (int)sendto(fd, data, (size_t)len, 0,
                       (struct sockaddr *)&g_udp_from, (socklen_t)g_udp_from_len);
}

int net_udp_reply_bytes(int fd, const unsigned char *data, int len) {
    if (g_udp_from_len == 0 || !data || len < 0) return -1;
    return (int)sendto(fd, (const char *)data, (size_t)len, 0,
                       (struct sockaddr *)&g_udp_from, (socklen_t)g_udp_from_len);
}

int net_udp_send(int fd, const char *host, int port, const char *data, int len) {
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    struct addrinfo hints;
    struct addrinfo *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;

    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) return -1;
    int n = (int)sendto(fd, data, (size_t)len, 0, res->ai_addr, (socklen_t)res->ai_addrlen);
    freeaddrinfo(res);
    return n;
}

int net_udp_send_bytes(int fd, const char *host, int port,
                       const unsigned char *data, int len) {
    if (!data || len < 0) return -1;

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    struct addrinfo hints;
    struct addrinfo *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;

    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) return -1;
    int n = (int)sendto(fd, (const char *)data, (size_t)len, 0, res->ai_addr, (socklen_t)res->ai_addrlen);
    freeaddrinfo(res);
    return n;
}

// ---- file helpers ---------------------------------------------------------

int net_file_size(const char *path) {
#ifdef NS_WIN
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long n = ftell(f);
    fclose(f);
    return (n < 0) ? -1 : (int)n;
#else
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    if (!S_ISREG(st.st_mode)) return -1;
    return (int)st.st_size;
#endif
}

int net_send_file(int fd, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;

    char chunk[8192];
    int total = 0;
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        if (net_send_all(fd, chunk, (int)n) != (int)n) {
            fclose(f);
            return -1;
        }
        total += (int)n;
    }
    fclose(f);
    return total;
}

// ---- lifecycle ------------------------------------------------------------

int net_close(int fd) {
#ifdef NS_WIN
    shutdown((SOCKET)fd, SD_BOTH);
#else
    shutdown(fd, SHUT_RDWR);
#endif
    return ns_close_sock(fd) == 0 ? 0 : -1;
}
