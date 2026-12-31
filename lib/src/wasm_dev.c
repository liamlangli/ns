#include "wasm_dev.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef NS_WIN
#include <strings.h>
#endif
#include <sys/stat.h>
#include <time.h>

#ifdef NS_WIN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef int socklen_t;
#define close_socket closesocket
#define strcasecmp _stricmp
#define strncasecmp _strnicmp
#ifndef S_ISREG
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#endif
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
#else
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#define close_socket close
#endif

#define REQUEST_CAP 16384
#define PATH_CAP 4096
#define BUILD_OUTPUT_CAP 16384
#define FRAME_CAP 32768
static char request_buf[REQUEST_CAP];
static char request_path[PATH_CAP];
static char websocket_key[256];
static int request_head;
static int request_reload;
static char last_build_output[BUILD_OUTPUT_CAP];
static char last_build_kind[32];
static char last_updated[16];
static int last_rendered_status = -1;
static int last_rendered_build = -1;
static int non_tty_announced;
#if !defined(NS_WIN) && defined(SIGWINCH)
static volatile sig_atomic_t term_resized;
static int sigwinch_installed;
static void handle_sigwinch(int sig) {
    (void)sig;
    term_resized = 1;
}
static void ensure_sigwinch(void) {
    if (sigwinch_installed) return;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sigwinch;
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGWINCH, &sa, NULL);
    sigwinch_installed = 1;
}
#endif
#ifdef NS_WIN
static int vt_initialized;
static int last_win_cols = -1;
static int last_win_rows = -1;
#endif

static int socket_startup(void) {
#ifdef NS_WIN
    static int started;
    if (!started) { WSADATA data; if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return -1; started = 1; }
#endif
    return 0;
}

static int safe_send(int fd, const void *data, size_t len) {
    const char *bytes = (const char *)data;
    size_t sent = 0;
    while (sent < len) {
#ifdef NS_WIN
        int n = send(fd, bytes + sent, (int)(len - sent), 0);
#elif defined(MSG_NOSIGNAL)
        ssize_t n = send(fd, bytes + sent, len - sent, MSG_NOSIGNAL);
#else
        ssize_t n = send(fd, bytes + sent, len - sent, 0);
#endif
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

int wasm_dev_listen(int port) {
    if (socket_startup() != 0) return -1;
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof(yes));
#ifdef SO_NOSIGPIPE
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, (const char *)&yes, sizeof(yes));
#endif
    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons((unsigned short)port);
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0 || listen(fd, 64) != 0) {
        close_socket(fd); return -1;
    }
#ifdef NS_WIN
    SetHandleInformation((HANDLE)(intptr_t)fd, HANDLE_FLAG_INHERIT, 0);
    u_long nonblocking = 1; ioctlsocket(fd, FIONBIO, &nonblocking);
#else
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
#endif
    return fd;
}

int wasm_dev_bound_port(int fd) {
    struct sockaddr_in address; socklen_t len = sizeof(address);
    return getsockname(fd, (struct sockaddr *)&address, &len) == 0 ? ntohs(address.sin_port) : -1;
}

int wasm_dev_accept(int server) {
    struct sockaddr_in address; socklen_t len = sizeof(address);
    int fd = (int)accept(server, (struct sockaddr *)&address, &len);
    if (fd < 0) return -1;
#ifdef NS_WIN
    SetHandleInformation((HANDLE)(intptr_t)fd, HANDLE_FLAG_INHERIT, 0);
    u_long blocking = 0; ioctlsocket(fd, FIONBIO, &blocking);
    DWORD timeout = 1000; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout, sizeof(timeout));
#else
    int flags = fcntl(fd, F_GETFL, 0); if (flags >= 0) fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    struct timeval timeout = {.tv_sec = 1}; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#ifdef SO_NOSIGPIPE
    int yes = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
#endif
    return fd;
}

static int header_value(const char *name, char *output, size_t capacity) {
    size_t name_len = strlen(name);
    char *line = strstr(request_buf, "\r\n") + 2;
    while (line && *line && strncmp(line, "\r\n", 2) != 0) {
        char *end = strstr(line, "\r\n");
        if (!end) break;
        if ((size_t)(end - line) > name_len && strncasecmp(line, name, name_len) == 0 && line[name_len] == ':') {
            char *value = line + name_len + 1; while (value < end && isspace((unsigned char)*value)) value++;
            size_t length = (size_t)(end - value); if (length >= capacity) length = capacity - 1;
            memcpy(output, value, length); output[length] = '\0'; return 1;
        }
        line = end + 2;
    }
    return 0;
}

static int header_has_token(const char *value, const char *token) {
    size_t token_len = strlen(token);
    const char *p = value;
    while (*p) {
        while (*p == ',' || isspace((unsigned char)*p)) p++;
        const char *end = p;
        while (*end && *end != ',') end++;
        const char *trim = end;
        while (trim > p && isspace((unsigned char)trim[-1])) trim--;
        if ((size_t)(trim - p) == token_len && strncasecmp(p, token, token_len) == 0) return 1;
        p = end;
    }
    return 0;
}

static int decode_path(const char *source, int length) {
    int out = 0;
    for (int i = 0; i < length && out < PATH_CAP - 1; ++i) {
        if (source[i] == '?') break;
        if (source[i] == '%' && i + 2 < length && isxdigit((unsigned char)source[i + 1]) && isxdigit((unsigned char)source[i + 2])) {
            char hex[3] = {source[i + 1], source[i + 2], 0};
            request_path[out++] = (char)strtol(hex, NULL, 16); i += 2;
        } else request_path[out++] = source[i];
    }
    request_path[out] = '\0';
    return out;
}

int wasm_dev_recv_request(int fd) {
    int total = 0;
    memset(request_buf, 0, sizeof(request_buf));
    request_path[0] = websocket_key[0] = '\0'; request_head = request_reload = 0;
    while (total < REQUEST_CAP - 1) {
        int n = (int)recv(fd, request_buf + total, REQUEST_CAP - 1 - total, 0);
        if (n <= 0) return -1;
        total += n; request_buf[total] = '\0';
        if (strstr(request_buf, "\r\n\r\n")) break;
    }
    if (!strstr(request_buf, "\r\n\r\n")) return -1;
    char *space = strchr(request_buf, ' '); if (!space) return -1;
    request_head = (space - request_buf == 4 && memcmp(request_buf, "HEAD", 4) == 0);
    if (!request_head && !(space - request_buf == 3 && memcmp(request_buf, "GET", 3) == 0)) return -1;
    char *target = space + 1, *target_end = strchr(target, ' '); if (!target_end) return -1;
    decode_path(target, (int)(target_end - target));
    char upgrade[64], connection[128], version[16];
    int has_upgrade = header_value("Upgrade", upgrade, sizeof(upgrade));
    int has_connection = header_value("Connection", connection, sizeof(connection));
    int has_version = header_value("Sec-WebSocket-Version", version, sizeof(version));
    int has_key = header_value("Sec-WebSocket-Key", websocket_key, sizeof(websocket_key));
    request_reload = !request_head && strcmp(request_path, "/__ns/reload") == 0 && has_upgrade &&
        strcasecmp(upgrade, "websocket") == 0 && has_connection && header_has_token(connection, "upgrade") &&
        has_version && strcmp(version, "13") == 0 && has_key;
    return 0;
}

int wasm_dev_is_reload(void) { return request_reload; }

static const char *mime_type(const char *path) {
    const char *dot = strrchr(path, '.');
    if (!dot) return "application/octet-stream";
    if (strcmp(dot, ".html") == 0) return "text/html; charset=utf-8";
    if (strcmp(dot, ".js") == 0) return "text/javascript; charset=utf-8";
    if (strcmp(dot, ".css") == 0) return "text/css; charset=utf-8";
    if (strcmp(dot, ".wasm") == 0) return "application/wasm";
    if (strcmp(dot, ".map") == 0) return "application/json; charset=utf-8";
    if (strcmp(dot, ".json") == 0) return "application/json; charset=utf-8";
    if (strcmp(dot, ".png") == 0) return "image/png";
    if (strcmp(dot, ".jpg") == 0 || strcmp(dot, ".jpeg") == 0) return "image/jpeg";
    if (strcmp(dot, ".gif") == 0) return "image/gif";
    if (strcmp(dot, ".ico") == 0) return "image/x-icon";
    if (strcmp(dot, ".svg") == 0) return "image/svg+xml";
    if (strcmp(dot, ".mp3") == 0) return "audio/mpeg";
    if (strcmp(dot, ".m4a") == 0) return "audio/mp4";
    return "application/octet-stream";
}

static int send_status(int fd, int status, const char *reason) {
    char header[512];
    int n = snprintf(header, sizeof(header), "HTTP/1.1 %d %s\r\nContent-Length: 0\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n", status, reason);
    return safe_send(fd, header, (size_t)n);
}

int wasm_dev_serve_static(int fd, const char *root) {
    if (strstr(request_path, "..") || strchr(request_path, '\\') || request_path[0] != '/') return send_status(fd, 403, "Forbidden");
    const char *relative = strcmp(request_path, "/") == 0 ? "/index.html" : request_path;
    char path[PATH_CAP * 2];
    if (snprintf(path, sizeof(path), "%s%s", root, relative) >= (int)sizeof(path)) return send_status(fd, 414, "URI Too Long");
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return send_status(fd, 404, "Not Found");
    FILE *file = fopen(path, "rb"); if (!file) return send_status(fd, 404, "Not Found");
    char header[1024];
    int n = snprintf(header, sizeof(header), "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %lld\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n", mime_type(path), (long long)st.st_size);
    int result = safe_send(fd, header, (size_t)n);
    if (!request_head && result == 0) {
        char bytes[32768]; size_t count;
        while ((count = fread(bytes, 1, sizeof(bytes), file)) > 0) if (safe_send(fd, bytes, count) != 0) { result = -1; break; }
    }
    fclose(file); return result;
}

typedef struct { unsigned int h[5]; unsigned long long bytes; unsigned char block[64]; unsigned int used; } sha1_ctx;
static unsigned int rol(unsigned int x, int n) { return (x << n) | (x >> (32 - n)); }
static void sha1_block(sha1_ctx *c) {
    unsigned int w[80];
    for (int i = 0; i < 16; ++i) w[i] = ((unsigned)c->block[i*4]<<24)|((unsigned)c->block[i*4+1]<<16)|((unsigned)c->block[i*4+2]<<8)|c->block[i*4+3];
    for (int i = 16; i < 80; ++i) w[i] = rol(w[i-3]^w[i-8]^w[i-14]^w[i-16],1);
    unsigned int a=c->h[0],b=c->h[1],d=c->h[3],e=c->h[4],f,k,t,cc=c->h[2];
    for(int i=0;i<80;++i){if(i<20){f=(b&cc)|((~b)&d);k=0x5a827999;}else if(i<40){f=b^cc^d;k=0x6ed9eba1;}else if(i<60){f=(b&cc)|(b&d)|(cc&d);k=0x8f1bbcdc;}else{f=b^cc^d;k=0xca62c1d6;}t=rol(a,5)+f+e+k+w[i];e=d;d=cc;cc=rol(b,30);b=a;a=t;}
    c->h[0]+=a;c->h[1]+=b;c->h[2]+=cc;c->h[3]+=d;c->h[4]+=e;c->used=0;
}
static void sha1_update(sha1_ctx *c,const unsigned char *p,size_t n){c->bytes+=n;while(n--){c->block[c->used++]=*p++;if(c->used==64)sha1_block(c);}}
static void sha1_final(sha1_ctx *c,unsigned char out[20]){unsigned long long bits=c->bytes*8;c->block[c->used++]=0x80;if(c->used>56){while(c->used<64)c->block[c->used++]=0;sha1_block(c);}while(c->used<56)c->block[c->used++]=0;for(int i=7;i>=0;--i)c->block[c->used++]=(unsigned char)(bits>>(i*8));sha1_block(c);for(int i=0;i<5;++i){out[i*4]=c->h[i]>>24;out[i*4+1]=c->h[i]>>16;out[i*4+2]=c->h[i]>>8;out[i*4+3]=c->h[i];}}
static void base64(const unsigned char *in, int len, char *out) { static const char table[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"; int o=0; for(int i=0;i<len;i+=3){unsigned v=(unsigned)in[i]<<16;int n=len-i;if(n>1)v|=(unsigned)in[i+1]<<8;if(n>2)v|=in[i+2];out[o++]=table[(v>>18)&63];out[o++]=table[(v>>12)&63];out[o++]=n>1?table[(v>>6)&63]:'=';out[o++]=n>2?table[v&63]:'=';}out[o]=0; }

int wasm_dev_upgrade(int fd) {
    char source[512], accept[64], response[512]; unsigned char digest[20];
    snprintf(source, sizeof(source), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", websocket_key);
    sha1_ctx c={{0x67452301,0xefcdab89,0x98badcfe,0x10325476,0xc3d2e1f0},0,{0},0}; sha1_update(&c,(unsigned char*)source,strlen(source));sha1_final(&c,digest);base64(digest,20,accept);
    int n=snprintf(response,sizeof(response),"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n",accept);
    return safe_send(fd,response,(size_t)n);
}

int wasm_dev_send_text(int fd, const char *text) {
    size_t len = strlen(text); unsigned char head[10]; int h = 0; head[h++] = 0x81;
    if (len < 126) head[h++] = (unsigned char)len;
    else if (len <= 65535) { head[h++] = 126; head[h++] = (unsigned char)(len >> 8); head[h++] = (unsigned char)len; }
    else return -1;
    return safe_send(fd, head, (size_t)h) == 0 ? safe_send(fd, text, len) : -1;
}

int wasm_dev_close(int fd) { return close_socket(fd); }

int wasm_dev_client_alive(int fd) {
    if (fd < 0) return 0;
#ifndef NS_WIN
    if (fd >= FD_SETSIZE) return 1;
#endif
    fd_set rfds;
    FD_ZERO(&rfds);
#ifdef NS_WIN
    FD_SET((SOCKET)fd, &rfds);
#else
    FD_SET(fd, &rfds);
#endif
    struct timeval tv = {0, 0};
    int ready = select(fd + 1, &rfds, NULL, NULL, &tv);
    if (ready == 0) return 1;
    if (ready < 0) {
#ifndef NS_WIN
        if (errno == EINTR) return 1;
#endif
        return 0;
    }
    unsigned char buf[64];
    int n = (int)recv(fd, (char *)buf, sizeof(buf), 0);
    if (n <= 0) return 0;
    if ((buf[0] & 0x0f) == 0x08) return 0;
    return 1;
}

typedef struct { char *path; uint64_t size; uint64_t mtime; } fingerprint_file;
static int fingerprint_cmp(const void *a,const void *b){return strcmp(((const fingerprint_file*)a)->path,((const fingerprint_file*)b)->path);}
static int ignored_name(const char *name){return strcmp(name,".bin")==0||strcmp(name,"bin")==0||strcmp(name,".git")==0||strcmp(name,".hg")==0||strcmp(name,".svn")==0;}
static void collect_files(const char *root,const char *relative,fingerprint_file **files,int *count,int *cap){
    size_t root_len=strlen(root);
    int root_has_sep=root_len>0&&(root[root_len-1]=='/'||root[root_len-1]=='\\');
    char dirpath[PATH_CAP*2];snprintf(dirpath,sizeof(dirpath),"%s%s%s",root,(relative[0]&&!root_has_sep)?"/":"",relative);
#ifdef NS_WIN
    size_t dir_len=strlen(dirpath);
    int dir_has_sep=dir_len>0&&(dirpath[dir_len-1]=='\\'||dirpath[dir_len-1]=='/');
    char pattern[PATH_CAP*2+4];snprintf(pattern,sizeof(pattern),"%s%s*",dirpath,dir_has_sep?"":"\\");
    WIN32_FIND_DATAA d;HANDLE h=FindFirstFileA(pattern,&d);if(h==INVALID_HANDLE_VALUE)return;
    do{
        const char*n=d.cFileName;if(strcmp(n,".")==0||strcmp(n,"..")==0||ignored_name(n))continue;
        char rel[PATH_CAP];snprintf(rel,sizeof(rel),"%s%s%s",relative,relative[0]?"/":"",n);
        if(d.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)collect_files(root,rel,files,count,cap);
        else{
            if(*count==*cap){*cap=*cap?*cap*2:128;*files=realloc(*files,(size_t)*cap*sizeof(**files));}
            uint64_t size=((uint64_t)d.nFileSizeHigh<<32)|(uint64_t)d.nFileSizeLow;
            uint64_t mtime=((uint64_t)d.ftLastWriteTime.dwHighDateTime<<32)|(uint64_t)d.ftLastWriteTime.dwLowDateTime;
            (*files)[*count]=(fingerprint_file){_strdup(rel),size,mtime};(*count)++;
        }
    }while(FindNextFileA(h,&d));
    FindClose(h);
#else
    DIR *dir=opendir(dirpath);if(!dir)return;struct dirent *d;
    while((d=readdir(dir))){
        const char*n=d->d_name;if(strcmp(n,".")==0||strcmp(n,"..")==0||ignored_name(n))continue;
        char rel[PATH_CAP];snprintf(rel,sizeof(rel),"%s%s%s",relative,relative[0]?"/":"",n);
        char full[PATH_CAP*2];snprintf(full,sizeof(full),"%s%s%s",root,root_has_sep?"":"/",rel);
        struct stat st;if(stat(full,&st)!=0)continue;
        if(S_ISDIR(st.st_mode))collect_files(root,rel,files,count,cap);
        else if(S_ISREG(st.st_mode)){
            if(*count==*cap){*cap=*cap?*cap*2:128;*files=realloc(*files,(size_t)*cap*sizeof(**files));}
            uint64_t mt=(uint64_t)st.st_mtime*1000000000ull;
#if defined(__APPLE__)
            mt+=(uint64_t)st.st_mtimespec.tv_nsec;
#elif defined(__linux__)
            mt+=(uint64_t)st.st_mtim.tv_nsec;
#endif
            (*files)[*count]=(fingerprint_file){strdup(rel),(uint64_t)st.st_size,mt};(*count)++;
        }
    }
    closedir(dir);
#endif
}

uint64_t wasm_dev_fingerprint(const char *root) { fingerprint_file *files=NULL;int count=0,cap=0;collect_files(root,"",&files,&count,&cap);qsort(files,(size_t)count,sizeof(*files),fingerprint_cmp);uint64_t h=1469598103934665603ull;for(int i=0;i<count;++i){for(const unsigned char*p=(unsigned char*)files[i].path;*p;++p){h^=*p;h*=1099511628211ull;}h^=(uint64_t)files[i].size;h*=1099511628211ull;h^=(uint64_t)files[i].mtime;h*=1099511628211ull;free(files[i].path);}free(files);return h; }

#ifdef NS_WIN
static int win_append_char(char *out, size_t cap, size_t *len, char c) {
    if (*len + 1 >= cap) return 0;
    out[(*len)++] = c;
    out[*len] = '\0';
    return 1;
}

static int win_append_str(char *out, size_t cap, size_t *len, const char *s) {
    for (; *s; ++s) {
        if (!win_append_char(out, cap, len, *s)) return 0;
    }
    return 1;
}

static int win_append_arg(char *out, size_t cap, size_t *len, const char *arg) {
    if (!win_append_char(out, cap, len, '"')) return 0;
    size_t bs = 0;
    for (const char *p = arg; *p; ++p) {
        if (*p == '\\') {
            bs++;
        } else if (*p == '"') {
            for (size_t i = 0; i < bs * 2 + 1; ++i) {
                if (!win_append_char(out, cap, len, '\\')) return 0;
            }
            if (!win_append_char(out, cap, len, '"')) return 0;
            bs = 0;
        } else {
            for (size_t i = 0; i < bs; ++i) {
                if (!win_append_char(out, cap, len, '\\')) return 0;
            }
            if (!win_append_char(out, cap, len, *p)) return 0;
            bs = 0;
        }
    }
    for (size_t i = 0; i < bs * 2; ++i) {
        if (!win_append_char(out, cap, len, '\\')) return 0;
    }
    return win_append_char(out, cap, len, '"');
}
#endif

static void classify_build_output(void) {
    last_build_kind[0] = '\0';
    if (strstr(last_build_output, "wasm bundle")) {
        snprintf(last_build_kind, sizeof(last_build_kind), "compiled");
    } else if (strstr(last_build_output, "packaged")) {
        snprintf(last_build_kind, sizeof(last_build_kind), "packaged");
    } else if (strstr(last_build_output, "up to date")) {
        snprintf(last_build_kind, sizeof(last_build_kind), "up to date");
    }
}

int wasm_dev_rebuild(const char *root) {
    last_build_output[0] = '\0';
    last_build_kind[0] = '\0';
    const char *executable = getenv("NS_WASM_BUILDER");
    if (!executable || !*executable) executable = getenv("NS_EXECUTABLE");
    if (!executable || !*executable || !root) return 0;
    const char *target = getenv("NS_WASM_TARGET");
    int has_target = target && target[0] != '\0';
#ifdef NS_WIN
    char command[32768];
    size_t len = 0;
    command[0] = '\0';
    if (!win_append_arg(command, sizeof(command), &len, executable) ||
        !win_append_str(command, sizeof(command), &len, " build ") ||
        !win_append_arg(command, sizeof(command), &len, has_target ? target : root)) {
        return 0;
    }
    fflush(NULL);
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = TRUE;
    HANDLE read_pipe = NULL;
    HANDLE write_pipe = NULL;
    if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) {
        return 0;
    }
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA startup;
    PROCESS_INFORMATION process;
    ZeroMemory(&startup, sizeof(startup));
    ZeroMemory(&process, sizeof(process));
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = write_pipe;
    startup.hStdError = write_pipe;
    if (!CreateProcessA(executable, command, NULL, NULL, TRUE, 0, NULL, has_target ? root : NULL, &startup, &process)) {
        CloseHandle(read_pipe);
        CloseHandle(write_pipe);
        return 0;
    }
    CloseHandle(write_pipe);
    size_t used = 0;
    char tmp[2048];
    DWORD read_n = 0;
    while (ReadFile(read_pipe, tmp, sizeof(tmp), &read_n, NULL) && read_n > 0) {
        if (used < BUILD_OUTPUT_CAP - 1) {
            size_t copy = (size_t)read_n;
            if (copy > (BUILD_OUTPUT_CAP - 1) - used) copy = (BUILD_OUTPUT_CAP - 1) - used;
            memcpy(last_build_output + used, tmp, copy);
            used += copy;
            last_build_output[used] = '\0';
        }
    }
    CloseHandle(read_pipe);
    DWORD wait_result = WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exit_code = 1;
    BOOL ok = (wait_result == WAIT_OBJECT_0) && GetExitCodeProcess(process.hProcess, &exit_code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    classify_build_output();
    return ok && exit_code == 0;
#else
    int pipefd[2];
    if (pipe(pipefd) != 0) return 0;
    fflush(NULL);
    pid_t child = fork();
    if (child < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return 0;
    }
    if (child == 0) {
        close(pipefd[0]);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            close(devnull);
        }
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        if (has_target) {
            if (chdir(root) == 0) {
                execl(executable, executable, "build", target, (char *)NULL);
            }
        } else {
            execl(executable, executable, "build", root, (char *)NULL);
        }
        _exit(127);
    }
    close(pipefd[1]);
    size_t used = 0;
    char tmp[2048];
    for (;;) {
        ssize_t n = read(pipefd[0], tmp, sizeof(tmp));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        if (used < BUILD_OUTPUT_CAP - 1) {
            size_t copy = (size_t)n;
            if (copy > (BUILD_OUTPUT_CAP - 1) - used) copy = (BUILD_OUTPUT_CAP - 1) - used;
            memcpy(last_build_output + used, tmp, copy);
            used += copy;
            last_build_output[used] = '\0';
        }
    }
    close(pipefd[0]);
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    classify_build_output();
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
}

static int wasm_dev_is_tty(void) {
    const char *forced = getenv("NS_WASM_TTY");
    if (forced && forced[0] != '\0') {
        return strcmp(forced, "0") != 0 && strcmp(forced, "false") != 0;
    }
#ifdef NS_WIN
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out == INVALID_HANDLE_VALUE) return 0;
    DWORD mode = 0;
    return GetConsoleMode(out, &mode) != 0;
#else
    const char *term = getenv("TERM");
    if (term && strcmp(term, "dumb") == 0) return 0;
    return isatty(STDOUT_FILENO) != 0;
#endif
}

static int wasm_dev_term_height(void) {
#ifdef NS_WIN
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &csbi)) {
        int h = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
        if (h > 0) return h;
    }
    return 24;
#else
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0) {
        return (int)ws.ws_row;
    }
    return 24;
#endif
}

int wasm_dev_resized(void) {
#ifdef NS_WIN
    if (!wasm_dev_is_tty()) return 0;
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (!GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &csbi)) return 0;
    int cols = csbi.srWindow.Right - csbi.srWindow.Left + 1;
    int rows = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
    if (last_win_cols < 0) {
        last_win_cols = cols;
        last_win_rows = rows;
        return 0;
    }
    if (cols != last_win_cols || rows != last_win_rows) {
        last_win_cols = cols;
        last_win_rows = rows;
        return 1;
    }
    return 0;
#else
#ifdef SIGWINCH
    if (term_resized) {
        term_resized = 0;
        return 1;
    }
#endif
    return 0;
#endif
}

static void frame_appendf(char *buf, size_t cap, size_t *len, const char *fmt, ...) {
    if (*len >= cap) return;
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf + *len, cap - *len, fmt, args);
    va_end(args);
    if (n <= 0) return;
    if ((size_t)n >= cap - *len) {
        *len = cap - 1;
    } else {
        *len += (size_t)n;
    }
}

static const char *path_basename_fallback(const char *path) {
    if (!path || !path[0]) return "wasm";
    size_t n = strlen(path);
    while (n > 1 && (path[n - 1] == '/' || path[n - 1] == '\\')) n--;
    for (size_t i = n; i > 0; --i) {
        if (path[i - 1] == '/' || path[i - 1] == '\\') return path + i;
    }
    return path;
}

static void update_timestamp(void) {
    time_t now = time(NULL);
    struct tm tm_now;
#ifdef NS_WIN
    if (localtime_s(&tm_now, &now) != 0) {
        snprintf(last_updated, sizeof(last_updated), "00:00:00");
        return;
    }
#else
    if (!localtime_r(&now, &tm_now)) {
        snprintf(last_updated, sizeof(last_updated), "00:00:00");
        return;
    }
#endif
    strftime(last_updated, sizeof(last_updated), "%H:%M:%S", &tm_now);
}

void wasm_dev_render(int port, int status, int build_count, int build_ms, int clients) {
    if (!wasm_dev_is_tty()) {
        if (!non_tty_announced) {
            printf("ns wasm server: http://localhost:%d/\n", port);
            fflush(stdout);
            non_tty_announced = 1;
        }
        return;
    }
#ifdef NS_WIN
    if (!vt_initialized) {
        HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
        DWORD mode = 0;
        if (out != INVALID_HANDLE_VALUE && GetConsoleMode(out, &mode)) {
            SetConsoleMode(out, mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        }
        vt_initialized = 1;
    }
#elif defined(SIGWINCH)
    ensure_sigwinch();
#endif
    if (last_updated[0] == '\0' || status != last_rendered_status || build_count != last_rendered_build) {
        update_timestamp();
        last_rendered_status = status;
        last_rendered_build = build_count;
    }

    const char *project_root = getenv("NS_WASM_ROOT");
    const char *bundle_root = getenv("NS_WASM_BIN");
    const char *name = getenv("NS_WASM_NAME");
    const char *target_name = getenv("NS_WASM_TARGET");
    if (!name || !name[0]) name = path_basename_fallback(project_root);
    if (!project_root) project_root = "";
    if (!bundle_root) bundle_root = "";

    static char frame[FRAME_CAP];
    size_t len = 0;
    frame[0] = '\0';

    frame_appendf(frame, sizeof(frame), &len, "\x1b[2J\x1b[3J\x1b[H");
    frame_appendf(frame, sizeof(frame), &len, "\x1b[1;36mns wasm server: http://localhost:%d/\x1b[0m\n\n", port);
    if (target_name && target_name[0] && strcmp(target_name, name) != 0) {
        frame_appendf(frame, sizeof(frame), &len, "  target   %s (%s)\n", name, target_name);
    } else {
        frame_appendf(frame, sizeof(frame), &len, "  target   %s\n", name);
    }

    if (status == 0) {
        if (build_count == 0) {
            frame_appendf(frame, sizeof(frame), &len,
                          "  status   \x1b[1;32mready\x1b[0m \x1b[0;90m(initial, %d ms, %s)\x1b[0m\n",
                          build_ms, last_updated);
        } else if (last_build_kind[0] != '\0') {
            frame_appendf(frame, sizeof(frame), &len,
                          "  status   \x1b[1;32mready\x1b[0m \x1b[0;90m(%s in %d ms, #%d, %s)\x1b[0m\n",
                          last_build_kind, build_ms, build_count, last_updated);
        } else {
            frame_appendf(frame, sizeof(frame), &len,
                          "  status   \x1b[1;32mready\x1b[0m \x1b[0;90m(rebuilt in %d ms, #%d, %s)\x1b[0m\n",
                          build_ms, build_count, last_updated);
        }
    } else if (status == 1) {
        frame_appendf(frame, sizeof(frame), &len,
                      "  status   \x1b[1;33mbuilding...\x1b[0m \x1b[0;90m(#%d)\x1b[0m\n",
                      build_count);
    } else {
        frame_appendf(frame, sizeof(frame), &len,
                      "  status   \x1b[1;31merror\x1b[0m \x1b[0;90m(failed in %d ms, #%d, %s \xe2\x80\x94 serving last good bundle)\x1b[0m\n",
                      build_ms, build_count, last_updated);
    }

    frame_appendf(frame, sizeof(frame), &len, "  clients  %d connected\n", clients);
    frame_appendf(frame, sizeof(frame), &len, "  project  %s\n", project_root);
    frame_appendf(frame, sizeof(frame), &len, "  bundle   %s\n", bundle_root);

    if (status == 2 && last_build_output[0] != '\0') {
        const char *end = last_build_output + strlen(last_build_output);
        while (end > last_build_output &&
               (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t')) {
            end--;
        }
        if (end > last_build_output) {
            int height = wasm_dev_term_height();
            int max_lines = height > 13 ? height - 11 : 5;
            int shown = 0;
            int extra = 0;
            frame_appendf(frame, sizeof(frame), &len, "\n\x1b[1;31mdiagnostics:\x1b[0m\n");
            const char *p = last_build_output;
            while (p < end) {
                const char *nl = memchr(p, '\n', (size_t)(end - p));
                const char *line_end = nl ? nl : end;
                while (line_end > p && line_end[-1] == '\r') line_end--;
                if (shown < max_lines) {
                    frame_appendf(frame, sizeof(frame), &len, "  %.*s\n", (int)(line_end - p), p);
                    shown++;
                } else {
                    extra++;
                }
                if (!nl) break;
                p = nl + 1;
            }
            if (extra > 0) {
                frame_appendf(frame, sizeof(frame), &len, "\x1b[0;90m  ... (%d more lines)\x1b[0m\n", extra);
            }
        }
    }

    frame_appendf(frame, sizeof(frame), &len, "\n\x1b[0;90mCtrl+C to stop\x1b[0m\n");
    fwrite(frame, 1, len, stdout);
    fflush(stdout);
}
