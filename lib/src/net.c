// net.c
// ---------------------------------------------------------------------------
// Native socket and OS crypto primitives declared in lib/include/net.h.
// Caller-owned datagram buffers can coexist with the original staged API.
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
// Nanoscript dispatches blocking socket work to multiple worker tasks.
#define NS_NET_BUF_CAP 65536
static ns_thread_local char g_buf[NS_NET_BUF_CAP + 1];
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
const char *net_buf_text(void) {
    g_buf[g_buf_len] = 0;
    return g_buf;
}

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

// Endpoints use a portable wire representation, independent of sockaddr's
// platform-specific padding and address-family constants.
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#ifndef NS_WIN
#include <poll.h>
#endif

static int net_pack_address(const struct sockaddr *sa, unsigned char *out) {
    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in *v4 = (const struct sockaddr_in *)sa;
        memset(out, 0, 10);
        out[10] = out[11] = 255;
        memcpy(out + 12, &v4->sin_addr, 4);
        memcpy(out + 16, &v4->sin_port, 2);
        return 4;
    }
    if (sa->sa_family != AF_INET6) return -1;
    const struct sockaddr_in6 *v6 = (const struct sockaddr_in6 *)sa;
    memcpy(out, &v6->sin6_addr, 16);
    memcpy(out + 16, &v6->sin6_port, 2);
    return IN6_IS_ADDR_V4MAPPED(&v6->sin6_addr) ? 4 : 6;
}

int net_endpoint(const char *host, int port, int family, unsigned char *endpoint) {
    if (!host || !*host || !endpoint || port < 1 || port > 65535 || net_startup()) return -1;
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_family = family == 4 ? AF_INET : family == 6 ? AF_INET6 : AF_UNSPEC;
    char service[8];
    snprintf(service, sizeof(service), "%u", (unsigned)port);
    if (getaddrinfo(host, service, &hints, &res) || !res) return -1;
    int result = net_pack_address(res->ai_addr, endpoint);
    freeaddrinfo(res);
    return result;
}

int net_datagram_open(int port, int family, int reuse) {
    if (port < 0 || port > 65535 || net_startup()) return -1;
    int fd;
    if (family == 4) {
        fd = net_udp_bind_options(port, reuse);
    } else {
        fd = (int)socket(AF_INET6, SOCK_DGRAM, 0);
        if (fd < 0) return family == 0 ? net_datagram_open(port, 4, reuse) : -1;
        int only = family == 6;
        struct sockaddr_in6 addr = {0};
        addr.sin6_family = AF_INET6;
        addr.sin6_port = htons((uint16_t)port);
        if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&only, sizeof(only)) ||
            bind(fd, (struct sockaddr *)&addr, sizeof(addr))) {
            ns_close_sock(fd);
            return family == 0 ? net_datagram_open(port, 4, reuse) : -1;
        }
    }
    if (fd < 0) return -1;
    if (net_set_nonblocking(fd, 1)) { ns_close_sock(fd); return -1; }
    return fd;
}

int net_datagram_port(int fd) {
    struct sockaddr_storage local;
    socklen_t len = sizeof(local);
    unsigned char addr[18];
    if (getsockname(fd, (struct sockaddr *)&local, &len) ||
        net_pack_address((struct sockaddr *)&local, addr) < 0) return -1;
    return (addr[16] << 8) | addr[17];
}

int net_datagram_recv(int fd, unsigned char *endpoint, unsigned char *data, int capacity) {
    if (!endpoint || !data || capacity < 1) return -1;
    struct sockaddr_storage addr;
    socklen_t len = sizeof(addr);
    int n = (int)recvfrom(fd, (char *)data, capacity, 0, (struct sockaddr *)&addr, &len);
    if (n <= 0 || net_pack_address((struct sockaddr *)&addr, endpoint) < 0) return 0;
    return n;
}

int net_datagram_send(int fd, const unsigned char *endpoint, const unsigned char *data, int size) {
    if (!endpoint || !data || size < 1 || size > 65507) return -1;
    struct sockaddr_in6 addr = {0};
    addr.sin6_family = AF_INET6;
    memcpy(&addr.sin6_addr, endpoint, 16);
    memcpy(&addr.sin6_port, endpoint + 16, 2);
    if (IN6_IS_ADDR_V4MAPPED(&addr.sin6_addr)) {
        struct sockaddr_in v4 = {0};
        v4.sin_family = AF_INET;
        v4.sin_port = addr.sin6_port;
        memcpy(&v4.sin_addr, endpoint + 12, 4);
        int n = (int)sendto(fd, (const char *)data, size, 0, (struct sockaddr *)&v4, sizeof(v4));
        if (n >= 0) return n;
    }
    return (int)sendto(fd, (const char *)data, size, 0, (struct sockaddr *)&addr, sizeof(addr));
}

int net_wait_read(const int *fds, int count, int *ready, int timeout_ms) {
    if (!fds || !ready || count < 1 || count > 512) return -1;
    struct pollfd items[512];
    for (int i = 0; i < count; i++) {
        items[i].fd = fds[i]; items[i].events = POLLIN; items[i].revents = 0;
    }
#ifdef NS_WIN
    int n = WSAPoll(items, count, timeout_ms);
#else
    int n = poll(items, (nfds_t)count, timeout_ms);
#endif
    if (n > 0) {
        int next = 0;
        for (int i = 0; i < count; i++) if (items[i].revents) ready[next++] = i;
        return next;
    }
    return n;
}

int64_t net_clock_ms(void) {
#ifdef NS_WIN
    return (int64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

int net_move(unsigned char *dst, int offset, const unsigned char *src, int start, int size) {
    if (!dst || !src || offset < 0 || start < 0 || size <= 0) return 0;
    memmove(dst + offset, src + start, (size_t)size);
    return size;
}

int net_equal(const unsigned char *a, int start, const unsigned char *b, int offset, int size) {
    if (!a || !b || start < 0 || offset < 0 || size < 0) return 0;
    unsigned char diff = 0;
    for (int i = 0; i < size; i++) diff |= a[start+i] ^ b[offset+i];
    return diff == 0;
}

int net_browser(void) { return 0; }
int net_rtc_open(const char *url, const char *scope, int port, int local_id) {
    (void)url; (void)scope; (void)port; (void)local_id; return -1;
}
int net_rtc_ready(int handle, unsigned char *tag) { (void)handle; (void)tag; return -1; }
int net_rtc_peer(int handle, int id, int action, const unsigned char *credentials) {
    (void)handle; (void)id; (void)action; (void)credentials; return -1;
}
int net_rtc_send(int handle, int peer, const unsigned char *data, int size, int secure) {
    (void)handle; (void)peer; (void)data; (void)size; (void)secure; return -1;
}
int net_rtc_recv(int handle, unsigned char *data, int capacity) {
    (void)handle; (void)data; (void)capacity; return -1;
}
void net_rtc_close(int handle) { (void)handle; }

// Crypto adapters expose only OS primitives. All key selection, framing,
// authentication and replay policy live in Nanoscript.
#ifdef __APPLE__
#include <CommonCrypto/CommonCrypto.h>
#elif defined(NS_WIN)
#include <bcrypt.h>
#ifdef _MSC_VER
#pragma comment(lib, "bcrypt.lib")
#endif
#else
#include <linux/if_alg.h>
#include <sys/random.h>
static int net_algorithm(const char *type, const char *name, const unsigned char *key, int size) {
    struct sockaddr_alg sa = {0};
    sa.salg_family = AF_ALG;
    snprintf((char *)sa.salg_type, sizeof(sa.salg_type), "%s", type);
    snprintf((char *)sa.salg_name, sizeof(sa.salg_name), "%s", name);
    int alg = socket(AF_ALG, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (alg < 0) return -1;
    int op = -1;
    if (!bind(alg, (const struct sockaddr *)&sa, sizeof(sa)) &&
        (!size || !setsockopt(alg, SOL_ALG, ALG_SET_KEY, key, (socklen_t)size)))
        op = accept(alg, NULL, NULL);
    close(alg);
    return op;
}
#endif

int net_random_bytes(unsigned char *dst, int size) {
    if (!dst || size <= 0 || size > 65536) return -1;
#ifdef __APPLE__
    arc4random_buf(dst, (size_t)size);
    return size;
#elif defined(NS_WIN)
    return BCryptGenRandom(NULL, dst, size, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 ? size : -1;
#else
    int pos = 0;
    while (pos < size) {
        int n = (int)getrandom(dst + pos, (size_t)(size - pos), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        pos += n;
    }
    return size;
#endif
}

int net_digest(int algorithm, const unsigned char *key, int key_size, const unsigned char *data, int size, unsigned char *output) {
    if (algorithm < 1 || algorithm > 4 || !data || !output || size < 0) return -1;
    int mac = algorithm == 2 || algorithm == 3;
    if (mac && (!key || key_size <= 0)) return -1;
    if (!mac) key_size = 0;
    int length = algorithm == 3 ? 20 : algorithm == 4 ? 16 : 32;
#ifdef __APPLE__
    if (mac) CCHmac(algorithm == 2 ? kCCHmacAlgSHA256 : kCCHmacAlgSHA1,
                     key, key_size, data, size, output);
    else if (algorithm == 1) CC_SHA256(data, (CC_LONG)size, output);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    else CC_MD5(data, (CC_LONG)size, output);
#pragma clang diagnostic pop
#elif defined(NS_WIN)
    BCRYPT_ALG_HANDLE alg;
    const WCHAR *name = algorithm == 3 ? BCRYPT_SHA1_ALGORITHM :
                        algorithm == 4 ? BCRYPT_MD5_ALGORITHM : BCRYPT_SHA256_ALGORITHM;
    if (BCryptOpenAlgorithmProvider(&alg, name, NULL, mac ? BCRYPT_ALG_HANDLE_HMAC_FLAG : 0)) return -1;
    NTSTATUS status = BCryptHash(alg, mac ? (PUCHAR)key : NULL, key_size, (PUCHAR)data, size, output, length);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (status) return -1;
#else
    const char *names[] = {"", "sha256", "hmac(sha256)", "hmac(sha1)", "md5"};
    int op = net_algorithm("hash", names[algorithm], key, key_size);
    if (op < 0) return -1;
    int ok = send(op, data, size, MSG_NOSIGNAL) == size && read(op, output, length) == length;
    close(op);
    if (!ok) return -1;
#endif
    return length;
}

int net_aes_ctr(const unsigned char *key, const unsigned char *counter, unsigned char *data, int offset, int size) {
    if (!key || !counter || !data || offset < 0 || size < 1 || size > 16384) return -1;
    unsigned char *p = data + offset;
#ifdef __APPLE__
    CCCryptorRef ctx = NULL;
    if (CCCryptorCreateWithMode(kCCEncrypt, kCCModeCTR, kCCAlgorithmAES, ccNoPadding,
            counter, key, 32, NULL, 0, 0, kCCModeOptionCTR_BE, &ctx)) return -1;
    size_t written = 0;
    CCCryptorStatus status = CCCryptorUpdate(ctx, p, size, p, size, &written);
    CCCryptorRelease(ctx);
    if (status || written != (size_t)size) return -1;
#elif defined(NS_WIN)
    // CNG supplies the AES block operation. Encrypt successive big-endian
    // counters in batches. No plaintext block is passed to ECB.
    BCRYPT_ALG_HANDLE alg;
    BCRYPT_KEY_HANDLE k = NULL;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, NULL, 0)) return -1;
    int ok = !BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB,
                                sizeof(BCRYPT_CHAIN_MODE_ECB), 0) &&
             !BCryptGenerateSymmetricKey(alg, &k, NULL, 0, (PUCHAR)key, 32, 0);
    unsigned char block[16], stream[256];
    memcpy(block, counter, 16);
    for (int pos = 0; ok && pos < size; pos += 256) {
        int n = size - pos < 256 ? size - pos : 256;
        int padded = (n + 15) & ~15;
        for (int i = 0; i < padded; i += 16) {
            memcpy(stream+i, block, 16);
            for (int j = 15; j >= 0 && ++block[j] == 0; j--) {}
        }
        ULONG wrote = 0;
        ok = !BCryptEncrypt(k, stream, padded, NULL, NULL, 0, stream, padded, &wrote, 0);
        if (ok) for (int i = 0; i < n; i++) p[pos+i] ^= stream[i];
    }
    SecureZeroMemory(stream, sizeof(stream));
    if (k) BCryptDestroyKey(k);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!ok) return -1;
#else
    int op = net_algorithm("skcipher", "ctr(aes)", key, 32);
    if (op < 0) return -1;
    struct iovec iov = { p, (size_t)size };
    union { struct cmsghdr align; unsigned char bytes[CMSG_SPACE(4)+CMSG_SPACE(20)]; } control;
    memset(&control, 0, sizeof(control));
    struct msghdr msg = {0};
    msg.msg_iov = &iov; msg.msg_iovlen = 1;
    msg.msg_control = control.bytes; msg.msg_controllen = sizeof(control.bytes);
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_ALG; c->cmsg_type = ALG_SET_OP; c->cmsg_len = CMSG_LEN(4);
    uint32_t operation = ALG_OP_ENCRYPT;
    memcpy(CMSG_DATA(c), &operation, 4);
    c = CMSG_NXTHDR(&msg, c);
    c->cmsg_level = SOL_ALG; c->cmsg_type = ALG_SET_IV; c->cmsg_len = CMSG_LEN(20);
    struct af_alg_iv *iv = (struct af_alg_iv *)CMSG_DATA(c);
    iv->ivlen = 16;
    memcpy(iv->iv, counter, 16);
    int ok = sendmsg(op, &msg, MSG_NOSIGNAL) == size && read(op, p, size) == size;
    close(op);
    if (!ok) return -1;
#endif
    return size;
}

int net_buf_read_range(unsigned char *dst, int offset, int start, int size) {
    if (start < 0 || start >= g_buf_len) return 0;
    if (size > g_buf_len - start) size = g_buf_len - start;
    return net_move(dst, offset, (const unsigned char *)g_buf, start, size);
}

// ---- QoS & Bonjour LAN service discovery ----------------------------------

int net_udp_set_voice_qos(int fd) {
    if (fd < 0) return -1;
#ifdef __APPLE__
#ifdef SO_NET_SERVICE_TYPE
    int svc = NET_SERVICE_TYPE_VO;
    (void)setsockopt(fd, SOL_SOCKET, SO_NET_SERVICE_TYPE, &svc, sizeof(svc));
#endif
    int tos = 0xB8;
    (void)setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
#elif !defined(NS_WIN)
    int tos = 0xB8;
    (void)setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
#endif
    return 0;
}

#ifdef __APPLE__
#include <dns_sd.h>
#include <dispatch/dispatch.h>
#include <pthread.h>

#define NS_BJ_MAX_PUB 4
#define NS_BJ_MAX_BROWSE 4
#define NS_BJ_MAX_PEERS 32
#define NS_BJ_MAX_RESOLVE 16

typedef struct ns_bj_peer {
    int active;
    char name[128];
    char regtype[64];
    char domain[64];
    char host[256];
    char ip[64];
    int ip_is_v4;
    int ip_is_loopback;
    int port;
    char txt[256];
    uint32_t if_index;
} ns_bj_peer;

typedef struct ns_bj_resolve_ctx {
    int active;
    int browse_idx;
    DNSServiceRef resolve_ref;
    DNSServiceRef addr_ref;
    char name[128];
    char regtype[64];
    char domain[64];
    char host[256];
    char txt[256];
    int port;
    uint32_t if_index;
} ns_bj_resolve_ctx;

typedef struct ns_bj_browse {
    int active;
    DNSServiceRef browse_ref;
    ns_bj_peer peers[NS_BJ_MAX_PEERS];
    ns_bj_resolve_ctx resolves[NS_BJ_MAX_RESOLVE];
} ns_bj_browse;

static pthread_mutex_t g_bj_lock = PTHREAD_MUTEX_INITIALIZER;
static dispatch_queue_t g_bj_queue = NULL;
static DNSServiceRef g_bj_pub[NS_BJ_MAX_PUB];
static ns_bj_browse g_bj_browse[NS_BJ_MAX_BROWSE];

static ns_thread_local char g_bj_ret_name[128];
static ns_thread_local char g_bj_ret_ip[64];
static ns_thread_local char g_bj_ret_txt[256];

static dispatch_queue_t ns_bj_queue_get(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        g_bj_queue = dispatch_queue_create("ns.net.bonjour", DISPATCH_QUEUE_SERIAL);
    });
    return g_bj_queue;
}

static void ns_bj_decode_txt(const unsigned char *txt, uint16_t txt_len, char *out, size_t cap) {
    size_t pos = 0;
    uint16_t i = 0;
    out[0] = '\0';
    while (i < txt_len) {
        uint8_t item_len = txt[i++];
        if (item_len == 0) continue;
        if ((uint32_t)i + item_len > txt_len) break;
        if (pos > 0 && pos + 1 < cap) out[pos++] = ';';
        size_t copy = item_len;
        if (pos + copy >= cap) copy = (cap > pos + 1) ? (cap - pos - 1) : 0;
        if (copy > 0) {
            memcpy(out + pos, txt + i, copy);
            pos += copy;
        }
        i = (uint16_t)(i + item_len);
    }
    out[pos] = '\0';
}

static int ns_bj_find_or_alloc_peer(ns_bj_browse *b, const char *name, const char *regtype,
                                    const char *domain, uint32_t if_index) {
    int free_idx = -1;
    for (int i = 0; i < NS_BJ_MAX_PEERS; ++i) {
        if (b->peers[i].active) {
            if (strcmp(b->peers[i].name, name) == 0 &&
                strcmp(b->peers[i].domain, domain) == 0) {
                return i;
            }
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }
    if (free_idx >= 0) {
        memset(&b->peers[free_idx], 0, sizeof(ns_bj_peer));
        b->peers[free_idx].active = 1;
        b->peers[free_idx].if_index = if_index;
        snprintf(b->peers[free_idx].name, sizeof(b->peers[free_idx].name), "%s", name);
        snprintf(b->peers[free_idx].regtype, sizeof(b->peers[free_idx].regtype), "%s", regtype);
        snprintf(b->peers[free_idx].domain, sizeof(b->peers[free_idx].domain), "%s", domain);
    }
    return free_idx;
}

static void DNSSD_API ns_bj_reg_cb(DNSServiceRef sd_ref, DNSServiceFlags flags, DNSServiceErrorType err,
                                   const char *name, const char *regtype, const char *domain, void *ctx) {
    (void)sd_ref; (void)flags; (void)err; (void)name; (void)regtype; (void)domain; (void)ctx;
}

static void DNSSD_API ns_bj_addr_cb(DNSServiceRef sd_ref, DNSServiceFlags flags, uint32_t if_index,
                                    DNSServiceErrorType err, const char *hostname,
                                    const struct sockaddr *addr, uint32_t ttl, void *ctx) {
    (void)sd_ref; (void)if_index; (void)hostname; (void)ttl;
    if (err != kDNSServiceErr_NoError || !(flags & kDNSServiceFlagsAdd) || !addr || !ctx) return;
    ns_bj_resolve_ctx *rc = (ns_bj_resolve_ctx *)ctx;
    char ip_buf[64];
    ip_buf[0] = '\0';
    int is_v4 = 0;
    int is_loopback = 0;
    if (addr->sa_family == AF_INET) {
        const struct sockaddr_in *v4 = (const struct sockaddr_in *)addr;
        if (!inet_ntop(AF_INET, &v4->sin_addr, ip_buf, sizeof(ip_buf))) return;
        is_v4 = 1;
        is_loopback = (ntohl(v4->sin_addr.s_addr) >> 24) == 127;
    } else if (addr->sa_family == AF_INET6) {
        const struct sockaddr_in6 *v6 = (const struct sockaddr_in6 *)addr;
        if (IN6_IS_ADDR_LINKLOCAL(&v6->sin6_addr)) return;
        if (!inet_ntop(AF_INET6, &v6->sin6_addr, ip_buf, sizeof(ip_buf))) return;
        is_v4 = 0;
        is_loopback = IN6_IS_ADDR_LOOPBACK(&v6->sin6_addr) ? 1 : 0;
    } else {
        return;
    }

    pthread_mutex_lock(&g_bj_lock);
    if (rc->active && rc->browse_idx >= 0 && rc->browse_idx < NS_BJ_MAX_BROWSE) {
        ns_bj_browse *b = &g_bj_browse[rc->browse_idx];
        if (b->active) {
            int idx = ns_bj_find_or_alloc_peer(b, rc->name, rc->regtype, rc->domain, rc->if_index);
            if (idx >= 0) {
                ns_bj_peer *p = &b->peers[idx];
                int replace = 0;
                if (p->ip[0] == '\0') replace = 1;
                else if (p->ip_is_loopback && !is_loopback) replace = 1;
                else if (!p->ip_is_v4 && is_v4 && !is_loopback) replace = 1;
                else if (p->ip_is_v4 && is_v4 && p->ip_is_loopback == is_loopback) replace = 1;
                if (replace) {
                    snprintf(p->ip, sizeof(p->ip), "%s", ip_buf);
                    p->ip_is_v4 = is_v4;
                    p->ip_is_loopback = is_loopback;
                }
                snprintf(p->host, sizeof(p->host), "%s", rc->host);
                snprintf(p->txt, sizeof(p->txt), "%s", rc->txt);
                p->port = rc->port;
            }
        }
    }
    pthread_mutex_unlock(&g_bj_lock);
}

static void DNSSD_API ns_bj_resolve_cb(DNSServiceRef sd_ref, DNSServiceFlags flags, uint32_t if_index,
                                       DNSServiceErrorType err, const char *fullname, const char *hosttarget,
                                       uint16_t port, uint16_t txt_len, const unsigned char *txt_record, void *ctx) {
    (void)sd_ref; (void)flags; (void)fullname;
    if (err != kDNSServiceErr_NoError || !ctx) return;
    ns_bj_resolve_ctx *rc = (ns_bj_resolve_ctx *)ctx;
    pthread_mutex_lock(&g_bj_lock);
    if (!rc->active) {
        pthread_mutex_unlock(&g_bj_lock);
        return;
    }
    snprintf(rc->host, sizeof(rc->host), "%s", hosttarget ? hosttarget : "");
    rc->port = (int)ntohs(port);
    rc->if_index = if_index;
    ns_bj_decode_txt(txt_record, txt_len, rc->txt, sizeof(rc->txt));
    if (rc->browse_idx >= 0 && rc->browse_idx < NS_BJ_MAX_BROWSE) {
        ns_bj_browse *b = &g_bj_browse[rc->browse_idx];
        if (b->active) {
            int idx = ns_bj_find_or_alloc_peer(b, rc->name, rc->regtype, rc->domain, if_index);
            if (idx >= 0) {
                snprintf(b->peers[idx].host, sizeof(b->peers[idx].host), "%s", rc->host);
                snprintf(b->peers[idx].txt, sizeof(b->peers[idx].txt), "%s", rc->txt);
                b->peers[idx].port = rc->port;
            }
        }
    }
    if (rc->addr_ref) {
        DNSServiceRefDeallocate(rc->addr_ref);
        rc->addr_ref = NULL;
    }
    DNSServiceRef addr_ref = NULL;
    DNSServiceErrorType ae = DNSServiceGetAddrInfo(
        &addr_ref, 0, if_index, kDNSServiceProtocol_IPv4 | kDNSServiceProtocol_IPv6,
        hosttarget, ns_bj_addr_cb, rc);
    if (ae == kDNSServiceErr_NoError && addr_ref) {
        DNSServiceSetDispatchQueue(addr_ref, ns_bj_queue_get());
        rc->addr_ref = addr_ref;
    }
    pthread_mutex_unlock(&g_bj_lock);
}

static void DNSSD_API ns_bj_browse_cb(DNSServiceRef sd_ref, DNSServiceFlags flags, uint32_t if_index,
                                      DNSServiceErrorType err, const char *name, const char *regtype,
                                      const char *domain, void *ctx) {
    (void)sd_ref;
    if (err != kDNSServiceErr_NoError || !ctx) return;
    int bidx = (int)(uintptr_t)ctx - 1;
    if (bidx < 0 || bidx >= NS_BJ_MAX_BROWSE) return;

    pthread_mutex_lock(&g_bj_lock);
    ns_bj_browse *b = &g_bj_browse[bidx];
    if (!b->active) {
        pthread_mutex_unlock(&g_bj_lock);
        return;
    }
    if (!(flags & kDNSServiceFlagsAdd)) {
        for (int i = 0; i < NS_BJ_MAX_PEERS; ++i) {
            if (b->peers[i].active &&
                strcmp(b->peers[i].name, name) == 0 &&
                strcmp(b->peers[i].domain, domain) == 0) {
                b->peers[i].active = 0;
            }
        }
        for (int i = 0; i < NS_BJ_MAX_RESOLVE; ++i) {
            ns_bj_resolve_ctx *rc = &b->resolves[i];
            if (rc->active && strcmp(rc->name, name) == 0 && strcmp(rc->domain, domain) == 0) {
                if (rc->resolve_ref) { DNSServiceRefDeallocate(rc->resolve_ref); rc->resolve_ref = NULL; }
                if (rc->addr_ref) { DNSServiceRefDeallocate(rc->addr_ref); rc->addr_ref = NULL; }
                rc->active = 0;
            }
        }
        pthread_mutex_unlock(&g_bj_lock);
        return;
    }

    int slot = -1;
    for (int i = 0; i < NS_BJ_MAX_RESOLVE; ++i) {
        if (b->resolves[i].active &&
            strcmp(b->resolves[i].name, name) == 0 &&
            strcmp(b->resolves[i].domain, domain) == 0) {
            slot = i;
            break;
        }
        if (!b->resolves[i].active && slot < 0) slot = i;
    }
    if (slot >= 0) {
        ns_bj_resolve_ctx *rc = &b->resolves[slot];
        if (rc->resolve_ref) { DNSServiceRefDeallocate(rc->resolve_ref); rc->resolve_ref = NULL; }
        if (rc->addr_ref) { DNSServiceRefDeallocate(rc->addr_ref); rc->addr_ref = NULL; }
        memset(rc, 0, sizeof(*rc));
        rc->active = 1;
        rc->browse_idx = bidx;
        rc->if_index = if_index;
        snprintf(rc->name, sizeof(rc->name), "%s", name ? name : "");
        snprintf(rc->regtype, sizeof(rc->regtype), "%s", regtype ? regtype : "");
        snprintf(rc->domain, sizeof(rc->domain), "%s", domain ? domain : "");
        DNSServiceRef rref = NULL;
        DNSServiceErrorType re = DNSServiceResolve(&rref, 0, if_index, name, regtype, domain, ns_bj_resolve_cb, rc);
        if (re == kDNSServiceErr_NoError && rref) {
            DNSServiceSetDispatchQueue(rref, ns_bj_queue_get());
            rc->resolve_ref = rref;
        } else {
            rc->active = 0;
        }
    }
    pthread_mutex_unlock(&g_bj_lock);
}

int net_bonjour_publish(const char *name, const char *regtype, int port, const char *txt) {
    if (!regtype || !regtype[0] || port < 1 || port > 65535) return -1;
    int slot = -1;
    pthread_mutex_lock(&g_bj_lock);
    for (int i = 0; i < NS_BJ_MAX_PUB; ++i) {
        if (!g_bj_pub[i]) { slot = i; break; }
    }
    pthread_mutex_unlock(&g_bj_lock);
    if (slot < 0) return -1;

    TXTRecordRef tr;
    unsigned char tr_buf[512];
    TXTRecordCreate(&tr, sizeof(tr_buf), tr_buf);
    if (txt && txt[0]) {
        const char *p = txt;
        while (*p) {
            const char *semi = strchr(p, ';');
            size_t len = semi ? (size_t)(semi - p) : strlen(p);
            const char *eq = memchr(p, '=', len);
            if (eq && eq > p) {
                char key[64];
                size_t klen = (size_t)(eq - p);
                if (klen < sizeof(key)) {
                    memcpy(key, p, klen);
                    key[klen] = '\0';
                    uint8_t vlen = (uint8_t)((len - klen - 1) > 200 ? 200 : (len - klen - 1));
                    TXTRecordSetValue(&tr, key, vlen, eq + 1);
                }
            }
            if (!semi) break;
            p = semi + 1;
        }
    }

    DNSServiceRef sd = NULL;
    DNSServiceErrorType err = DNSServiceRegister(
        &sd, 0, kDNSServiceInterfaceIndexAny,
        (name && name[0]) ? name : NULL,
        regtype, NULL, NULL, htons((uint16_t)port),
        TXTRecordGetLength(&tr), TXTRecordGetBytesPtr(&tr),
        ns_bj_reg_cb, NULL);
    TXTRecordDeallocate(&tr);
    if (err != kDNSServiceErr_NoError || !sd) return -1;

    DNSServiceSetDispatchQueue(sd, ns_bj_queue_get());
    pthread_mutex_lock(&g_bj_lock);
    if (g_bj_pub[slot]) {
        DNSServiceRefDeallocate(sd);
        pthread_mutex_unlock(&g_bj_lock);
        return -1;
    }
    g_bj_pub[slot] = sd;
    pthread_mutex_unlock(&g_bj_lock);
    return slot + 1;
}

void net_bonjour_unpublish(int handle) {
    if (handle < 1 || handle > NS_BJ_MAX_PUB) return;
    int slot = handle - 1;
    dispatch_sync(ns_bj_queue_get(), ^{
        pthread_mutex_lock(&g_bj_lock);
        DNSServiceRef sd = g_bj_pub[slot];
        g_bj_pub[slot] = NULL;
        pthread_mutex_unlock(&g_bj_lock);
        if (sd) DNSServiceRefDeallocate(sd);
    });
}

int net_bonjour_browse_start(const char *regtype) {
    if (!regtype || !regtype[0]) return -1;
    int slot = -1;
    pthread_mutex_lock(&g_bj_lock);
    for (int i = 0; i < NS_BJ_MAX_BROWSE; ++i) {
        if (!g_bj_browse[i].active) {
            memset(&g_bj_browse[i], 0, sizeof(ns_bj_browse));
            g_bj_browse[i].active = 1;
            slot = i;
            break;
        }
    }
    pthread_mutex_unlock(&g_bj_lock);
    if (slot < 0) return -1;

    DNSServiceRef sd = NULL;
    DNSServiceErrorType err = DNSServiceBrowse(
        &sd, 0, kDNSServiceInterfaceIndexAny, regtype, NULL,
        ns_bj_browse_cb, (void *)(uintptr_t)(slot + 1));
    if (err != kDNSServiceErr_NoError || !sd) {
        pthread_mutex_lock(&g_bj_lock);
        g_bj_browse[slot].active = 0;
        pthread_mutex_unlock(&g_bj_lock);
        return -1;
    }
    DNSServiceSetDispatchQueue(sd, ns_bj_queue_get());
    pthread_mutex_lock(&g_bj_lock);
    g_bj_browse[slot].browse_ref = sd;
    pthread_mutex_unlock(&g_bj_lock);
    return slot + 1;
}

void net_bonjour_browse_stop(int handle) {
    if (handle < 1 || handle > NS_BJ_MAX_BROWSE) return;
    int slot = handle - 1;
    dispatch_sync(ns_bj_queue_get(), ^{
        pthread_mutex_lock(&g_bj_lock);
        ns_bj_browse *b = &g_bj_browse[slot];
        if (b->active) {
            b->active = 0;
            if (b->browse_ref) { DNSServiceRefDeallocate(b->browse_ref); b->browse_ref = NULL; }
            for (int i = 0; i < NS_BJ_MAX_RESOLVE; ++i) {
                if (b->resolves[i].resolve_ref) { DNSServiceRefDeallocate(b->resolves[i].resolve_ref); b->resolves[i].resolve_ref = NULL; }
                if (b->resolves[i].addr_ref) { DNSServiceRefDeallocate(b->resolves[i].addr_ref); b->resolves[i].addr_ref = NULL; }
                b->resolves[i].active = 0;
            }
            memset(b->peers, 0, sizeof(b->peers));
        }
        pthread_mutex_unlock(&g_bj_lock);
    });
}

static ns_bj_peer *ns_bj_peer_at(int handle, int index) {
    if (handle < 1 || handle > NS_BJ_MAX_BROWSE || index < 0) return NULL;
    ns_bj_browse *b = &g_bj_browse[handle - 1];
    if (!b->active) return NULL;
    int seen = 0;
    for (int i = 0; i < NS_BJ_MAX_PEERS; ++i) {
        if (!b->peers[i].active || b->peers[i].ip[0] == '\0' || b->peers[i].port <= 0) continue;
        if (seen == index) return &b->peers[i];
        seen++;
    }
    return NULL;
}

int net_bonjour_count(int handle) {
    if (handle < 1 || handle > NS_BJ_MAX_BROWSE) return 0;
    int count = 0;
    pthread_mutex_lock(&g_bj_lock);
    ns_bj_browse *b = &g_bj_browse[handle - 1];
    if (b->active) {
        for (int i = 0; i < NS_BJ_MAX_PEERS; ++i) {
            if (b->peers[i].active && b->peers[i].ip[0] != '\0' && b->peers[i].port > 0) count++;
        }
    }
    pthread_mutex_unlock(&g_bj_lock);
    return count;
}

const char *net_bonjour_name(int handle, int index) {
    g_bj_ret_name[0] = '\0';
    pthread_mutex_lock(&g_bj_lock);
    ns_bj_peer *p = ns_bj_peer_at(handle, index);
    if (p) snprintf(g_bj_ret_name, sizeof(g_bj_ret_name), "%s", p->name);
    pthread_mutex_unlock(&g_bj_lock);
    return g_bj_ret_name;
}

const char *net_bonjour_ip(int handle, int index) {
    g_bj_ret_ip[0] = '\0';
    pthread_mutex_lock(&g_bj_lock);
    ns_bj_peer *p = ns_bj_peer_at(handle, index);
    if (p) snprintf(g_bj_ret_ip, sizeof(g_bj_ret_ip), "%s", p->ip);
    pthread_mutex_unlock(&g_bj_lock);
    return g_bj_ret_ip;
}

int net_bonjour_port(int handle, int index) {
    int port = 0;
    pthread_mutex_lock(&g_bj_lock);
    ns_bj_peer *p = ns_bj_peer_at(handle, index);
    if (p) port = p->port;
    pthread_mutex_unlock(&g_bj_lock);
    return port;
}

const char *net_bonjour_txt(int handle, int index) {
    g_bj_ret_txt[0] = '\0';
    pthread_mutex_lock(&g_bj_lock);
    ns_bj_peer *p = ns_bj_peer_at(handle, index);
    if (p) snprintf(g_bj_ret_txt, sizeof(g_bj_ret_txt), "%s", p->txt);
    pthread_mutex_unlock(&g_bj_lock);
    return g_bj_ret_txt;
}
#else
int net_bonjour_publish(const char *name, const char *regtype, int port, const char *txt) {
    (void)name; (void)regtype; (void)port; (void)txt; return -1;
}
void net_bonjour_unpublish(int handle) { (void)handle; }
int net_bonjour_browse_start(const char *regtype) { (void)regtype; return -1; }
void net_bonjour_browse_stop(int handle) { (void)handle; }
int net_bonjour_count(int handle) { (void)handle; return 0; }
const char *net_bonjour_name(int handle, int index) { (void)handle; (void)index; return ""; }
const char *net_bonjour_ip(int handle, int index) { (void)handle; (void)index; return ""; }
int net_bonjour_port(int handle, int index) { (void)handle; (void)index; return 0; }
const char *net_bonjour_txt(int handle, int index) { (void)handle; (void)index; return ""; }
#endif
