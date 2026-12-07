// The package ABI the tailnet package uses, on a PC, for tailnet_interop_test.
//
// Real sockets: fw_tcp_connect, fw_udp_* and the rest go to the host's network,
// so the package's core talks to a real Headscale and a real tailscaled. TLS is
// not offered (fw_tcp_connect with FW_TCP_TLS fails): the local rig is plain HTTP,
// as Tailscale's own client is with TS_DEBUG_USE_DERP_HTTP. The tunnel is a pair
// of queues the test drives: what the package writes in (packets for "the
// device") is answered by a small responder here (ICMP echo, UDP echo on port 7),
// so a ping through the tailnet comes back without a kernel tun device.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <map>
#include <string>
#include <deque>
#include <vector>

#include "../include/rpc_app.h"

extern "C" {

int fw_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vprintf(fmt, ap);
    va_end(ap);
    fflush(stdout);
    return r;
}

void fw_log(int level, const char *msg) { printf("[log %d] %s\n", level, msg); }

uint32_t fw_millis(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

uint32_t fw_heap_free(void) { return 200000; }

void fw_random_bytes(void *buf, unsigned len) {
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f || fread(buf, 1, len, f) != len) abort();
    fclose(f);
}

unsigned long fw_random(void) { unsigned long v; fw_random_bytes(&v, sizeof v); return v; }

volatile int g_host_stop;
int  fw_task_should_stop(void) { return g_host_stop; }
void fw_task_sleep_ms(uint32_t ms) { usleep(ms * 1000); }
void fw_task_yield(void) {}

int fw_time_get(struct FwTime *out) {
    time_t t = time(nullptr);
    struct tm tm;
    gmtime_r(&t, &tm);
    out->year = tm.tm_year + 1900; out->month = tm.tm_mon + 1; out->day = tm.tm_mday;
    out->hour = tm.tm_hour; out->minute = tm.tm_min; out->second = tm.tm_sec; out->weekday = tm.tm_wday;
    return 1;
}

// --- files and registry: a directory and a map ---------------------------------

// The device's filesystem: a directory (TAILNET_HOST_ROOT, else a fresh one under
// /tmp) with /tmp and /os made in it.
static std::string g_root;
static std::string hp(const char *p) {
    if (g_root.empty()) {
        const char *r = getenv("TAILNET_HOST_ROOT");
        if (r) g_root = r;
        else { char t[] = "/tmp/tailnet-host-XXXXXX"; g_root = mkdtemp(t); }
        mkdir((g_root + "/tmp").c_str(), 0700);
        mkdir((g_root + "/os").c_str(), 0700);
    }
    return g_root + p;
}

int fw_file_write(const char *path, const void *data, uint32_t len) {
    FILE *f = fopen(hp(path).c_str(), "wb");
    if (!f) return -1;
    fwrite(data, 1, len, f);
    fclose(f);
    return 0;
}
uint32_t fw_file_read(const char *path, void *buf, uint32_t cap) {
    FILE *f = fopen(hp(path).c_str(), "rb");
    if (!f) return 0;
    uint32_t n = (uint32_t)fread(buf, 1, cap, f);
    fclose(f);
    return n;
}
int fw_file_remove(const char *path) { return unlink(hp(path).c_str()); }
int fw_file_exists(const char *path) { return access(hp(path).c_str(), F_OK) == 0; }
int fw_mkdir(const char *path) { return mkdir(hp(path).c_str(), 0700) == 0 || errno == EEXIST ? 0 : -1; }

static std::map<std::string, std::string> g_reg;
int fw_reg_get(const char *key, char *out, uint32_t cap) {
    auto it = g_reg.find(key);
    if (it == g_reg.end()) return 0;
    snprintf(out, cap, "%s", it->second.c_str());
    return 1;
}
int fw_reg_set(const char *key, const char *value) { g_reg[key] = value; return 0; }
void fw_reg_save(void) {}

int fw_net_connected(void) { return 1; }
int fw_net_ip(char *out, unsigned cap) {
    // The address the rig's server is reached from.
    const char *ip = getenv("TAILNET_LOCAL_IP");
    snprintf(out, cap, "%s", ip ? ip : "127.0.0.1");
    return (int)strlen(out);
}

int fw_net_resolve(const char *host, char *out, unsigned cap) {
    struct addrinfo hints{}, *res;
    hints.ai_family = AF_INET;
    if (getaddrinfo(host, nullptr, &hints, &res) != 0) return -1;
    inet_ntop(AF_INET, &((struct sockaddr_in *)res->ai_addr)->sin_addr, out, cap);
    freeaddrinfo(res);
    return (int)strlen(out);
}

// HTTP through curl: the only place the package needs a whole request.
int fw_http_request(FwHttpRequest *r) {
    char cmd[600];
    std::string out = hp(r->path);
    snprintf(cmd, sizeof cmd, "curl -s -m 10 -o '%s' -w '%%{http_code}' '%s'", out.c_str(), r->url);
    FILE *p = popen(cmd, "r");
    if (!p) return -1;
    char code[8] = {0};
    size_t got = fread(code, 1, sizeof code - 1, p);
    pclose(p);
    code[got] = 0;
    r->status = atoi(code);
    if (r->status == 0) { snprintf(r->detail, sizeof r->detail, "curl failed"); return -1; }
    struct stat st;
    r->bytes = stat(out.c_str(), &st) == 0 ? (unsigned)st.st_size : 0;
    return (int)r->bytes;
}

// --- TCP ------------------------------------------------------------------------

int fw_tcp_connect(const char *host, unsigned port, unsigned flags, uint32_t timeout_ms) {
    if (flags & FW_TCP_TLS) return -1;
    char ip[64];
    if (fw_net_resolve(host, ip, sizeof ip) < 0) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, ip, &a.sin_addr);
    struct timeval tv{(time_t)(timeout_ms / 1000), (suseconds_t)(timeout_ms % 1000) * 1000};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) { close(fd); return -1; }
    return fd;
}

int fw_tcp_recv(int conn, void *buf, unsigned cap, uint32_t timeout_ms) {
    struct pollfd p{conn, POLLIN, 0};
    int r = poll(&p, 1, (int)timeout_ms);
    if (r == 0) return -2;
    if (r < 0) return -1;
    ssize_t n = recv(conn, buf, cap, 0);
    if (n < 0) return -1;
    return (int)n;
}

int fw_tcp_send(int conn, const void *buf, unsigned len) {
    ssize_t n = send(conn, buf, len, MSG_NOSIGNAL);
    return n < 0 ? -1 : (int)n;
}

int fw_tcp_close(int handle) { return close(handle); }

// --- UDP ------------------------------------------------------------------------

int g_host_udp_block;      // the test sets it to force the relay: nothing direct gets through

int fw_udp_open(unsigned port) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) { close(fd); return -1; }
    return fd;
}

int fw_udp_send(int h, const FwAddr *to, const void *buf, unsigned len) {
    struct sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(to->port);
    a.sin_addr.s_addr = htonl(to->ip);
    ssize_t n = sendto(h, buf, len, 0, (struct sockaddr *)&a, sizeof a);
    return n < 0 ? -1 : (int)n;
}

int fw_udp_recv(int h, void *buf, unsigned cap, FwAddr *from, uint32_t timeout_ms) {
    for (;;) {
        struct pollfd p{h, POLLIN, 0};
        int r = poll(&p, 1, (int)timeout_ms);
        if (r == 0) return -2;
        if (r < 0) return -1;
        struct sockaddr_in a{};
        socklen_t al = sizeof a;
        ssize_t n = recvfrom(h, buf, cap, 0, (struct sockaddr *)&a, &al);
        if (n < 0) return -1;
        from->ip = ntohl(a.sin_addr.s_addr);
        from->port = ntohs(a.sin_port);
        // With direct paths blocked, only STUN answers (from the relay's port) pass.
        if (g_host_udp_block && from->port != (uint16_t)g_host_udp_block) { timeout_ms = 0; continue; }
        return (int)n;
    }
}

int fw_udp_close(int h) { return close(h); }

// --- the tunnel: a responder in place of an IP stack -----------------------------

static bool g_tun_open;
static uint32_t g_tun_ip;
static std::deque<std::vector<uint8_t>> g_tun_out;   // packets "the device" sends
int g_tun_echoes;                                     // echo requests answered
int g_tun_replies;                                    // echo replies received (to our own pings)

static uint16_t csum(const uint8_t *p, int n, uint32_t s = 0) {
    for (int i = 0; i + 1 < n; i += 2) s += (uint32_t)(p[i] << 8 | p[i + 1]);
    if (n & 1) s += (uint32_t)(p[n - 1] << 8);
    while (s >> 16) s = (s & 0xffff) + (s >> 16);
    return (uint16_t)~s;
}

int fw_tun_open(uint32_t ip, unsigned prefix_len, unsigned mtu) {
    (void)prefix_len; (void)mtu;
    g_tun_open = true;
    g_tun_ip = ip;
    return 0;
}

int fw_tun_close(void) { g_tun_open = false; g_tun_out.clear(); return 0; }

int fw_tun_read(void *buf, unsigned cap, uint32_t timeout_ms) {
    if (!g_tun_open) return -1;
    if (g_tun_out.empty()) { if (timeout_ms) usleep(timeout_ms * 1000 > 2000 ? 2000 : timeout_ms * 1000); return -2; }
    std::vector<uint8_t> p = g_tun_out.front();
    g_tun_out.pop_front();
    unsigned n = p.size() < cap ? (unsigned)p.size() : cap;
    memcpy(buf, p.data(), n);
    return (int)n;
}

// What the device would do with a packet: answer an echo request, note a reply.
int fw_tun_write(const void *pkt, unsigned len) {
    if (!g_tun_open || len < 20) return -1;
    const uint8_t *p = (const uint8_t *)pkt;
    if ((p[0] >> 4) != 4) return -1;
    unsigned ihl = (p[0] & 15) * 4;
    uint32_t dst = (uint32_t)p[16] << 24 | p[17] << 16 | p[18] << 8 | p[19];
    if (dst != g_tun_ip) return 0;
    if (p[9] == 1 && len >= ihl + 8) {
        if (p[ihl] == 0) { g_tun_replies++; return 0; }
        if (p[ihl] != 8) return 0;
        std::vector<uint8_t> r(p, p + len);
        memcpy(&r[12], p + 16, 4);
        memcpy(&r[16], p + 12, 4);
        r[8] = 64;
        r[10] = r[11] = 0;
        uint16_t c = csum(r.data(), (int)ihl);
        r[10] = (uint8_t)(c >> 8); r[11] = (uint8_t)c;
        r[ihl] = 0;
        r[ihl + 2] = r[ihl + 3] = 0;
        c = csum(r.data() + ihl, (int)(len - ihl));
        r[ihl + 2] = (uint8_t)(c >> 8); r[ihl + 3] = (uint8_t)c;
        g_tun_out.push_back(r);
        g_tun_echoes++;
    }
    return 0;
}

}  // extern "C"

// For the test: put a packet in the tunnel as if the device had sent it.
void host_tun_inject(const uint8_t *p, unsigned n) { g_tun_out.push_back(std::vector<uint8_t>(p, p + n)); }
