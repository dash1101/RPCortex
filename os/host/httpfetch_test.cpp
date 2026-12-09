// The fetch driver: redirects, limits, refusals and cancellation.
//
// Two transports are used. A fake one replays canned responses, which is how the
// failure modes get provoked on demand — a redirect loop, a server that closes
// mid-body, a sink that runs out of room. Then a real POSIX socket runs the same
// driver against a real python3 -m http.server, because a fake transport can
// only ever be wrong in the same direction as the code that reads it.
//
// What that leaves unproven on the host is the lwIP socket layer alone, which is
// exactly the point of putting the seam where it is.
#include "httpfetch.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <signal.h>
#include <time.h>
#include <initializer_list>
#include <strings.h>

static int checks = 0, fails = 0;
static void ok(bool cond, const char *what) {
    checks++;
    if (!cond) { printf("    FAIL %s\n", what); fails++; }
}

// --- collecting sink --------------------------------------------------------

struct Buf { char d[8192]; uint32_t n; int refuse_after; };
static int sink(void *ctx, const uint8_t *b, uint32_t n) {
    Buf *o = (Buf *)ctx;
    if (o->refuse_after >= 0 && (int)(o->n + n) > o->refuse_after) return -1;
    if (o->n + n >= sizeof(o->d)) return -1;
    memcpy(o->d + o->n, b, n); o->n += n; o->d[o->n] = 0;
    return 0;
}

// --- fake transport ---------------------------------------------------------
//
// Hands back a scripted response per connection, in `step`-sized pieces so the
// driver is exercised at realistic and unrealistic read sizes alike.

struct Fake {
    const char *responses[8];
    int   count;
    int   conn;           // which connection we are on
    int   at;             // offset within the current response
    uint32_t step;
    bool  fail_open;
    bool  nomem_open;     // open() reports no memory for the connection
    bool  fail_send;
    bool  cut_short;      // close mid-body rather than finishing
    char  last_request[512];
    char  hosts[8][64];   // the host each connection asked for
    char  all[2048];      // every byte sent, in order, across all send() calls
    uint32_t all_n;
    int   sends;
};

static int fk_open(void *c, const char *host, uint16_t, bool) {
    Fake *f = (Fake *)c;
    if (f->fail_open) return -1;
    if (f->nomem_open) return HTTP_OPEN_NOMEM;
    if (f->conn < 8) snprintf(f->hosts[f->conn], 64, "%s", host);
    f->at = 0;
    return 0;
}
static int fk_send(void *c, const uint8_t *d, uint32_t n) {
    Fake *f = (Fake *)c;
    if (f->fail_send) return -1;
    uint32_t k = n < sizeof(f->last_request) - 1 ? n : sizeof(f->last_request) - 1;
    memcpy(f->last_request, d, k); f->last_request[k] = 0;
    f->sends++;
    if (f->all_n + n < sizeof(f->all)) { memcpy(f->all + f->all_n, d, n); f->all_n += n; f->all[f->all_n] = 0; }
    return 0;
}
static int fk_recv(void *c, uint8_t *buf, uint32_t cap) {
    Fake *f = (Fake *)c;
    if (f->conn >= f->count) return 0;
    const char *r = f->responses[f->conn];
    uint32_t len = (uint32_t)strlen(r);
    if (f->cut_short && len > 8) len -= 4;          // drop the tail
    if ((uint32_t)f->at >= len) return 0;           // clean close
    uint32_t step = f->step ? f->step : cap;
    uint32_t n = len - f->at;
    if (n > step) n = step;
    if (n > cap)  n = cap;
    memcpy(buf, r + f->at, n);
    f->at += n;
    return (int)n;
}
static void fk_close(void *c) { Fake *f = (Fake *)c; f->conn++; f->at = 0; }

static HttpTransport fake_transport(Fake *f) {
    HttpTransport t{};
    t.open = fk_open; t.send = fk_send; t.recv = fk_recv; t.close = fk_close; t.ctx = f;
    return t;
}

// --- real POSIX transport ---------------------------------------------------

struct Posix { int fd; };
static int px_open(void *c, const char *host, uint16_t port, bool tls) {
    if (tls) return -1;                    // stage 3's job
    Posix *p = (Posix *)c;
    p->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (p->fd < 0) return -1;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1) { close(p->fd); p->fd = -1; return -1; }
    if (connect(p->fd, (sockaddr *)&a, sizeof(a)) != 0) { close(p->fd); p->fd = -1; return -1; }
    return 0;
}
static int px_send(void *c, const uint8_t *d, uint32_t n) {
    Posix *p = (Posix *)c;
    uint32_t sent = 0;
    while (sent < n) {
        ssize_t k = write(p->fd, d + sent, n - sent);
        if (k <= 0) return -1;
        sent += (uint32_t)k;
    }
    return 0;
}
static int px_recv(void *c, uint8_t *buf, uint32_t cap) {
    Posix *p = (Posix *)c;
    ssize_t k = read(p->fd, buf, cap);
    return k < 0 ? -1 : (int)k;
}
static void px_close(void *c) {
    Posix *p = (Posix *)c;
    if (p->fd >= 0) { close(p->fd); p->fd = -1; }
}


// --- memory: what a fetch holds, and making room ---------------------------------
//
// A counting allocator: how many bytes the fetch holds at each moment, the most
// it held while the transport was opening a connection, and a budget that
// refuses allocations until make-room has given something back. Blocks are
// filled with 0xA5, the device's stack fill, so a field read before it is set
// shows up as garbage instead of zero.
static uint32_t g_held, g_held_at_open, g_refuse_left, g_rooms;
static uint32_t g_biggest, g_allocs, g_refuse_nth;   // the largest block; count; refuse the nth
static void *cnt_alloc(size_t n) {
    g_allocs++;
    if (g_refuse_nth && g_allocs == g_refuse_nth) return nullptr;
    if (g_refuse_left) { g_refuse_left--; return nullptr; }
    if (n > g_biggest) g_biggest = (uint32_t)n;
    uint32_t *p = (uint32_t *)malloc(n + 8);
    if (!p) return nullptr;
    p[0] = (uint32_t)n;
    memset(p + 2, 0xA5, n);
    g_held += (uint32_t)n;
    return p + 2;
}
static void cnt_free(void *v) {
    if (!v) return;
    uint32_t *p = (uint32_t *)v - 2;
    g_held -= p[0];
    free(p);
}
static bool cnt_room(void) { g_rooms++; return g_rooms <= 4; }
static int cnt_open(void *c, const char *host, uint16_t port, bool tls) {
    if (g_held > g_held_at_open) g_held_at_open = g_held;
    return fk_open(c, host, port, tls);
}

// --- helpers ----------------------------------------------------------------

static const char *R200 =
    "HTTP/1.1 200 OK\r\nContent-Length: 11\r\n\r\nhello world";

int main(void) {
    printf("  fetch\n");

    // --- the request we actually send --------------------------------------
    {
        HttpUrl u;
        http_parse_url("http://example.com/a/b.pkg", &u);
        char req[512];
        int n = http_build_request(req, sizeof(req), &u, nullptr);
        ok(n > 0, "request builds");
        ok(strstr(req, "GET /a/b.pkg HTTP/1.1\r\n") == req, "request line");
        ok(strstr(req, "Host: example.com\r\n") != nullptr, "Host header");
        // Without this a server may gzip the body and nothing here can undo it.
        ok(strstr(req, "Accept-Encoding: identity\r\n") != nullptr,
           "asks for no compression");
        ok(strstr(req, "Connection: close\r\n") != nullptr, "asks to close");
        ok(strstr(req, "\r\n\r\n") != nullptr, "header block terminated");

        char tiny[16];
        ok(http_build_request(tiny, sizeof(tiny), &u, nullptr) < 0,
           "refuses to build into too small a buffer");
    }

    // --- a plain success, at several read sizes ----------------------------
    for (uint32_t step : {(uint32_t)1, (uint32_t)7, (uint32_t)0}) {
        Fake f{}; f.responses[0] = R200; f.count = 1; f.step = step;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1;
        FetchResult r;
        bool good = http_fetch(&t, "http://example.com/x", sink, &b, nullptr, &r);
        char msg[80]; snprintf(msg, sizeof(msg), "200 at read size %u", step);
        ok(good && r.status == 200 && r.bytes == 11 && !strcmp(b.d, "hello world"), msg);
    }

    // --- redirects ----------------------------------------------------------
    {
        Fake f{};
        f.responses[0] = "HTTP/1.1 302 Found\r\nLocation: http://b.test/two\r\n"
                         "Content-Length: 5\r\n\r\nnope!";
        f.responses[1] = R200;
        f.count = 2;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1;
        FetchResult r;
        bool good = http_fetch(&t, "http://a.test/one", sink, &b, nullptr, &r);
        ok(good && r.status == 200, "redirect: followed");
        ok(r.redirects == 1, "redirect: counted");
        ok(!strcmp(b.d, "hello world"), "redirect: only the final body reaches the sink");
        ok(!strcmp(f.hosts[0], "a.test") && !strcmp(f.hosts[1], "b.test"),
           "redirect: second connection goes to the new host");
        ok(r.bytes == 11, "redirect: byte count excludes the redirect body");
    }
    {
        // No memory for the connection is said as that, not as the server refusing.
        Fake f{}; f.nomem_open = true;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1; FetchResult r;
        ok(!http_fetch(&t, "https://a.test/x", sink, &b, nullptr, &r) && r.error == FETCH_ERR_MEMORY,
           "no memory to connect: reported as memory");
        Fake g{}; g.fail_open = true;
        HttpTransport t2 = fake_transport(&g);
        ok(!http_fetch(&t2, "https://a.test/x", sink, &b, nullptr, &r) && r.error == FETCH_ERR_CONNECT,
           "a refused connection: still 'could not connect'");
    }
    {
        // A relative Location keeps the host.
        Fake f{};
        f.responses[0] = "HTTP/1.1 301 Moved\r\nLocation: /elsewhere\r\nContent-Length: 0\r\n\r\n";
        f.responses[1] = R200;
        f.count = 2;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1; FetchResult r;
        ok(http_fetch(&t, "http://a.test/one", sink, &b, nullptr, &r), "redirect: relative followed");
        ok(!strcmp(f.hosts[1], "a.test"), "redirect: relative keeps the host");
        ok(strstr(f.last_request, "GET /elsewhere ") != nullptr, "redirect: new path requested");
    }
    {
        // A loop must terminate rather than run until the watchdog notices.
        Fake f{};
        for (int i = 0; i < 8; i++)
            f.responses[i] = "HTTP/1.1 302 Found\r\nLocation: http://a.test/loop\r\n"
                             "Content-Length: 0\r\n\r\n";
        f.count = 8;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1; FetchResult r;
        ok(!http_fetch(&t, "http://a.test/loop", sink, &b, nullptr, &r), "redirect loop stops");
        ok(r.error == FETCH_ERR_REDIRECT, "redirect loop reports the right reason");
    }
    {
        // A redirect with a Location nothing can resolve.
        Fake f{};
        f.responses[0] = "HTTP/1.1 302 Found\r\nLocation: gopher://old.test/x\r\n"
                         "Content-Length: 0\r\n\r\n";
        f.count = 1;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1; FetchResult r;
        ok(!http_fetch(&t, "http://a.test/x", sink, &b, nullptr, &r), "unresolvable redirect fails");
        ok(r.error == FETCH_ERR_REDIRECT, "unresolvable redirect reason");
    }

    // --- statuses -----------------------------------------------------------
    {
        Fake f{};
        f.responses[0] = "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\n\r\nnot here!";
        f.count = 1;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1; FetchResult r;
        ok(!http_fetch(&t, "http://a.test/missing", sink, &b, nullptr, &r), "404 is a failure");
        ok(r.error == FETCH_ERR_STATUS && r.status == 404, "404 keeps the status");
        ok(strstr(r.detail, "404") != nullptr, "404 detail names the code");
    }

    // --- limits and refusals ------------------------------------------------
    {
        Fake f{}; f.responses[0] = R200; f.count = 1;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1;
        FetchOpts o{}; o.max_bytes = 5;
        FetchResult r;
        ok(!http_fetch(&t, "http://a.test/x", sink, &b, &o, &r), "size limit enforced");
        ok(r.error == FETCH_ERR_TOO_BIG, "size limit reason");
        // The cap must apply before the write, or a full filesystem is the
        // thing that reports the problem.
        ok(b.n == 0, "nothing written once the limit would be exceeded");
    }
    {
        // Announced as too big: stop at the headers, not after streaming all
        // that fits. A bridged download onto a nearly full board ran for 25 s
        // before the disk refused it.
        static char big[40000];
        int h = snprintf(big, sizeof(big), "HTTP/1.1 200 OK\r\nContent-Length: 30000\r\n\r\n");
        memset(big + h, 'z', 30000); big[h + 30000] = 0;
        Fake f{}; f.responses[0] = big; f.count = 1; f.step = 512;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1;
        FetchOpts o{}; o.max_bytes = 10000;
        FetchResult r;
        ok(!http_fetch(&t, "http://a.test/big", sink, &b, &o, &r), "announced too big: refused");
        ok(r.error == FETCH_ERR_TOO_BIG, "announced too big: the reason");
        ok(b.n == 0, "announced too big: nothing written");
        ok(f.at < 4096, "announced too big: stopped at the headers, not after the body");
        ok(strstr(r.detail, "30 KB") && strstr(r.detail, "limit is 9 KB"), "announced too big: the sizes, in KB");
    }
    {
        // A redirect's own small body is not the download: the limit is for
        // the 2xx answer.
        static const char *redir = "HTTP/1.1 302 Found\r\nLocation: http://b.test/y\r\nContent-Length: 50000\r\n\r\n";
        Fake f{}; f.responses[0] = redir; f.responses[1] = R200; f.count = 2;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1;
        FetchOpts o{}; o.max_bytes = 10000;
        FetchResult r;
        bool fine = http_fetch(&t, "http://a.test/x", sink, &b, &o, &r);
        ok(r.error != FETCH_ERR_TOO_BIG, "a redirect announcing a big body is not refused for it");
        (void)fine;
    }
    {
        Fake f{}; f.responses[0] = R200; f.count = 1;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = 4;         // "disk full" after 4 bytes
        FetchResult r;
        ok(!http_fetch(&t, "http://a.test/x", sink, &b, nullptr, &r), "sink refusal stops it");
        ok(r.error == FETCH_ERR_SINK, "sink refusal reason");
    }

    // --- truncation ---------------------------------------------------------
    {
        Fake f{}; f.responses[0] = R200; f.count = 1; f.cut_short = true;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1; FetchResult r;
        ok(!http_fetch(&t, "http://a.test/x", sink, &b, nullptr, &r),
           "a body cut short is a failure");
        ok(r.error == FETCH_ERR_PROTOCOL, "truncation reason");
        ok(strstr(r.detail, "truncated") != nullptr, "truncation detail is legible");
    }

    // --- transport failures -------------------------------------------------
    {
        Fake f{}; f.fail_open = true; f.count = 1;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1; FetchResult r;
        ok(!http_fetch(&t, "http://down.test:8080/x", sink, &b, nullptr, &r), "connect failure");
        ok(r.error == FETCH_ERR_CONNECT, "connect failure reason");
        ok(strstr(r.detail, "down.test:8080") != nullptr, "connect detail names host and port");
    }
    {
        Fake f{}; f.responses[0] = R200; f.count = 1; f.fail_send = true;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1; FetchResult r;
        ok(!http_fetch(&t, "http://a.test/x", sink, &b, nullptr, &r), "send failure");
        ok(r.error == FETCH_ERR_SEND, "send failure reason");
    }
    {
        Buf b{}; b.refuse_after = -1; FetchResult r;
        Fake f{}; HttpTransport t = fake_transport(&f);
        ok(!http_fetch(&t, "ftp://a.test/x", sink, &b, nullptr, &r), "bad scheme rejected early");
        ok(r.error == FETCH_ERR_URL, "bad scheme reason");
    }

    // --- cancellation -------------------------------------------------------
    {
        Fake f{}; f.responses[0] = R200; f.count = 1; f.step = 1;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1;
        static int ticks;
        ticks = 0;
        FetchOpts o{};
        o.poll = [](void *) { return ++ticks > 3 ? 1 : 0; };
        FetchResult r;
        ok(!http_fetch(&t, "http://a.test/x", sink, &b, &o, &r), "poll can cancel");
        ok(r.error == FETCH_ERR_ABORTED, "cancel reason");
    }

    // --- progress -----------------------------------------------------------
    {
        Fake f{}; f.responses[0] = R200; f.count = 1; f.step = 3;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1;
        static uint64_t last_got, last_total; static int calls;
        last_got = last_total = calls = 0;
        FetchOpts o{};
        o.progress = [](void *, uint64_t g, uint64_t tot) { last_got = g; last_total = tot; calls++; };
        FetchResult r;
        ok(http_fetch(&t, "http://a.test/x", sink, &b, &o, &r), "progress: fetch still works");
        ok(calls > 1, "progress: called repeatedly");
        ok(last_got == 11, "progress: final count is the body size");
        ok(last_total == 11, "progress: total comes from Content-Length");
    }

    // --- against a real server ----------------------------------------------
    {
        char dir[] = "/tmp/rpcfetchXXXXXX";
        bool ran = false;
        if (mkdtemp(dir)) {
            // A body big enough to span many segments, so the real socket
            // delivers it in pieces the fake never would.
            char path[256]; snprintf(path, sizeof(path), "%s/big.bin", dir);
            FILE *fp = fopen(path, "wb");
            static char payload[6000];
            for (size_t i = 0; i < sizeof(payload); i++) payload[i] = (char)('a' + i % 26);
            fwrite(payload, 1, sizeof(payload), fp);
            fclose(fp);

            // A port nobody is using: asked of the system rather than derived from
            // the pid, which two runs at once (or any other server) could share, and
            // the probe below would then reach the wrong server.
            int port = 18080 + (getpid() % 900);
            {
                int s = socket(AF_INET, SOCK_STREAM, 0);
                sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = 0;
                inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
                socklen_t al = sizeof(a);
                if (s >= 0 && bind(s, (sockaddr *)&a, sizeof(a)) == 0 &&
                    getsockname(s, (sockaddr *)&a, &al) == 0)
                    port = ntohs(a.sin_port);
                if (s >= 0) close(s);
            }
            // Flush first: fork() duplicates whatever is still buffered, and
            // the child would print this run's output a second time.
            fflush(stdout);
            pid_t pid = fork();
            if (pid == 0) {
                // Quiet, and rooted at the temp directory.
                freopen("/dev/null", "w", stderr);
                freopen("/dev/null", "w", stdout);
                char ps[16]; snprintf(ps, sizeof(ps), "%d", port);
                execlp("python3", "python3", "-m", "http.server", ps,
                       "--bind", "127.0.0.1", "--directory", dir, (char *)nullptr);
                _exit(127);
            }
            if (pid > 0) {
                // Wait for it to accept, rather than sleeping a guessed amount.
                Posix probe{-1};
                char hostport[64]; snprintf(hostport, sizeof(hostport), "127.0.0.1");
                bool up = false;
                for (int i = 0; i < 100 && !up; i++) {
                    if (px_open(&probe, hostport, (uint16_t)port, false) == 0) {
                        px_close(&probe); up = true;
                    } else {
                        struct timespec ts{0, 50 * 1000 * 1000};
                        nanosleep(&ts, nullptr);
                    }
                }
                if (up) {
                    ran = true;
                    Posix px{-1};
                    HttpTransport t{};
                    t.open = px_open; t.send = px_send; t.recv = px_recv; t.close = px_close;
                    t.ctx = &px;

                    char url[128];
                    snprintf(url, sizeof(url), "http://127.0.0.1:%d/big.bin", port);
                    Buf b{}; b.refuse_after = -1;
                    FetchResult r;
                    bool good = http_fetch(&t, url, sink, &b, nullptr, &r);
                    ok(good, "real server: fetch succeeded");
                    ok(r.status == 200, "real server: 200");
                    ok(b.n == sizeof(payload), "real server: whole body received");
                    ok(memcmp(b.d, payload, sizeof(payload)) == 0,
                       "real server: bytes are byte-for-byte correct");

                    snprintf(url, sizeof(url), "http://127.0.0.1:%d/nope.bin", port);
                    Buf b2{}; b2.refuse_after = -1;
                    FetchResult r2;
                    ok(!http_fetch(&t, url, sink, &b2, nullptr, &r2), "real server: 404 fails");
                    ok(r2.status == 404, "real server: 404 status reported");

                    // A cap smaller than the file, against a real socket.
                    snprintf(url, sizeof(url), "http://127.0.0.1:%d/big.bin", port);
                    Buf b3{}; b3.refuse_after = -1;
                    FetchOpts o{}; o.max_bytes = 1000;
                    FetchResult r3;
                    ok(!http_fetch(&t, url, sink, &b3, &o, &r3), "real server: size cap holds");
                    ok(r3.error == FETCH_ERR_TOO_BIG, "real server: size cap reason");
                }
                kill(pid, SIGTERM);
                waitpid(pid, nullptr, 0);
            }
            unlink(path);
            rmdir(dir);
        }
        if (!ran) printf("    SKIP real-server checks (no python3 http.server)\n");
    }


    // --- curl's request shapes: method, headers and a body -------------------
    struct Hdrs { char line[16][96]; int n; };
    static auto on_hdr = [](void *c, const char *l) {
        Hdrs *h = (Hdrs *)c;
        if (h->n < 16) snprintf(h->line[h->n++], 96, "%s", l);
    };
    {
        Fake f{}; f.responses[0] = R200; f.count = 1;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1; FetchResult r;
        FetchOpts o{};
        o.method = "POST";
        o.headers = "X-Key: abc\r\n";
        static const uint8_t body[] = "a=1&b=2";
        o.body = body; o.body_len = 7;
        bool good = http_fetch(&t, "http://h.test/p", sink, &b, &o, &r);
        ok(good && !strcmp(b.d, "hello world"), "POST: the response comes back");
        ok(strstr(f.all, "POST /p HTTP/1.1\r\n") == f.all, "POST: request line carries the method");
        ok(strstr(f.all, "X-Key: abc\r\n") != nullptr, "POST: the extra header is sent");
        ok(strstr(f.all, "Content-Type: application/x-www-form-urlencoded\r\n") != nullptr,
           "POST: a body with no Content-Type gets the form default");
        ok(strstr(f.all, "Content-Length: 7\r\n") != nullptr, "POST: Content-Length matches the body");
        ok(f.all_n >= 7 && !strcmp(f.all + f.all_n - 11, "\r\n\r\na=1&b=2"),
           "POST: the body follows the blank line, byte for byte");
        ok(f.sends == 2, "POST: headers and body are separate sends, the body is not copied");
    }
    {   // A caller-supplied Content-Type wins, in any case, and is not duplicated.
        for (const char *h : {"Content-Type: application/json\r\n", "content-type: text/plain\r\n"}) {
            Fake f{}; f.responses[0] = R200; f.count = 1;
            HttpTransport t = fake_transport(&f);
            Buf b{}; b.refuse_after = -1; FetchResult r;
            FetchOpts o{}; o.method = "POST"; o.headers = h;
            static const uint8_t body[] = "{}"; o.body = body; o.body_len = 2;
            http_fetch(&t, "http://h.test/p", sink, &b, &o, &r);
            ok(strstr(f.all, "x-www-form-urlencoded") == nullptr, "own Content-Type: no form default added");
            const char *first = strcasestr(f.all, "content-type:");
            ok(first && !strcasestr(first + 1, "content-type:"), "own Content-Type: sent exactly once");
        }
        // X-Content-Type is not Content-Type.
        Fake f{}; f.responses[0] = R200; f.count = 1;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1; FetchResult r;
        FetchOpts o{}; o.method = "POST"; o.headers = "X-Content-Type: a\r\n";
        static const uint8_t body[] = "z"; o.body = body; o.body_len = 1;
        http_fetch(&t, "http://h.test/p", sink, &b, &o, &r);
        ok(strstr(f.all, "Content-Type: application/x-www-form-urlencoded\r\n") != nullptr,
           "a header that merely ends in content-type does not suppress the default");
    }
    {   // A plain GET with an extra header sends no body headers.
        Fake f{}; f.responses[0] = R200; f.count = 1;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1; FetchResult r;
        FetchOpts o{}; o.headers = "Accept: text/plain\r\n";
        http_fetch(&t, "http://h.test/g", sink, &b, &o, &r);
        ok(strstr(f.all, "Accept: text/plain\r\n") != nullptr, "GET: extra header sent");
        ok(strstr(f.all, "Content-Length") == nullptr && f.sends == 1, "GET: no body headers, one send");
    }
    for (uint32_t step : {(uint32_t)1, (uint32_t)5, (uint32_t)0}) {
        // HEAD: the reply describes 1000 bytes and sends none.
        Fake f{};
        f.responses[0] = "HTTP/1.1 200 OK\r\nContent-Length: 1000\r\nX-A: b\r\n\r\n";
        f.count = 1; f.step = step;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1; FetchResult r;
        Hdrs h{};
        FetchOpts o{}; o.method = "HEAD"; o.on_header = on_hdr; o.on_header_ctx = &h;
        bool good = http_fetch(&t, "http://h.test/h", sink, &b, &o, &r);
        char m[80]; snprintf(m, sizeof(m), "HEAD completes without waiting for a body (read size %u)", step);
        ok(good && r.status == 200 && r.bytes == 0 && b.n == 0, m);
        ok(strstr(f.all, "HEAD /h HTTP/1.1\r\n") == f.all, "HEAD: request line carries the method");
        ok(h.n == 3 && !strcmp(h.line[0], "HTTP/1.1 200 OK") &&
           !strcmp(h.line[1], "Content-Length: 1000") && !strcmp(h.line[2], "X-A: b"),
           "HEAD: the callback sees the status line and each header once, in order");
    }
    {   // The header callback is for any request, and never sees the body.
        Fake f{}; f.responses[0] = R200; f.count = 1;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1; FetchResult r; Hdrs h{};
        FetchOpts o{}; o.on_header = on_hdr; o.on_header_ctx = &h;
        http_fetch(&t, "http://h.test/g", sink, &b, &o, &r);
        ok(h.n == 2 && !strcmp(h.line[1], "Content-Length: 11"), "GET: callback sees headers only");
    }
    {   // A POST is not redirected: its method would have to be rewritten.
        Fake f{};
        f.responses[0] = "HTTP/1.1 302 Found\r\nLocation: http://b.test/two\r\n"
                         "Content-Length: 5\r\n\r\nmoved";
        f.responses[1] = R200; f.count = 2;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1; FetchResult r;
        FetchOpts o{}; o.method = "POST";
        static const uint8_t body[] = "x"; o.body = body; o.body_len = 1;
        bool good = http_fetch(&t, "http://a.test/one", sink, &b, &o, &r);
        ok(!good && r.error == FETCH_ERR_STATUS && r.status == 302, "POST: a 302 is returned, not followed");
        ok(f.conn == 1 && r.redirects == 0, "POST: only one connection was made");
        ok(!strcmp(b.d, "moved"), "POST: the 302 body reaches the sink, since nothing replaces it");
    }
    {   // An explicit GET (any case) with no body still follows redirects.
        Fake f{};
        f.responses[0] = "HTTP/1.1 302 Found\r\nLocation: /two\r\nContent-Length: 0\r\n\r\n";
        f.responses[1] = R200; f.count = 2;
        HttpTransport t = fake_transport(&f);
        Buf b{}; b.refuse_after = -1; FetchResult r;
        FetchOpts o{}; o.method = "get";
        ok(http_fetch(&t, "http://a.test/one", sink, &b, &o, &r) && r.redirects == 1,
           "an explicit lower-case GET still follows a redirect");
    }
    {   // Limits: the builder refuses what does not fit rather than truncating.
        HttpUrl u; http_parse_url("http://example.com/p", &u);
        FetchOpts o{}; o.method = "POST"; o.headers = "X-Key: abc\r\n"; o.body_len = 10;
        char buf[512];
        int full = http_build_request_ex(buf, sizeof(buf), &u, &o);
        ok(full > 0, "extended request builds");
        char tight[512];
        ok(http_build_request_ex(tight, (uint32_t)full, &u, &o) < 0,
           "a buffer one byte short of the whole request is refused, not truncated");
        ok(http_build_request_ex(tight, (uint32_t)full + 1, &u, &o) == full, "and one byte more fits exactly");
    }


    // --- curl -H: building the header block ----------------------------------
    {
        char blk[64] = "";
        ok(http_add_header(blk, sizeof(blk), "X-Key: abc"), "-H: a normal header is accepted");
        ok(!strcmp(blk, "X-Key: abc\r\n"), "-H: stored as Name: value CRLF");
        ok(http_add_header(blk, sizeof(blk), "Accept:text/plain"), "-H: a second header is accepted");
        ok(!strcmp(blk, "X-Key: abc\r\nAccept: text/plain\r\n"), "-H: headers accumulate in order, spacing normalised");
        char sp[64] = "";
        http_add_header(sp, sizeof(sp), "  Name \t:   padded value ");
        ok(!strcmp(sp, "Name: padded value\r\n"), "-H: space around the name, colon and value is trimmed");
    }
    {
        char blk[64] = "A: 1\r\n";
        const char *before = "A: 1\r\n";
        ok(!http_add_header(blk, sizeof(blk), "no colon here"), "-H: no colon is refused");
        ok(!http_add_header(blk, sizeof(blk), ": value"), "-H: no name is refused");
        ok(!http_add_header(blk, sizeof(blk), "   : value"), "-H: a blank name is refused");
        ok(!http_add_header(blk, sizeof(blk), "X: a\r\nEvil: yes"), "-H: CRLF in a value is refused");
        ok(!http_add_header(blk, sizeof(blk), "X: a\nEvil: yes"), "-H: a bare LF is refused");
        ok(!http_add_header(blk, sizeof(blk), "X: a\rb"), "-H: a bare CR is refused");
        ok(!http_add_header(blk, sizeof(blk), "Evil\r\nX: 1"), "-H: CRLF in the name is refused");
        ok(!strcmp(blk, before), "-H: a refused header leaves the block untouched");
        ok(!http_add_header(nullptr, 10, "A: b") && !http_add_header(blk, sizeof(blk), nullptr) &&
           !http_add_header(blk, 0, "A: b"), "-H: null and zero-size arguments are refused");
    }
    {
        // Exactly at the limit: "K: v\r\n" is 6 bytes, so a 7-byte buffer (with the
        // terminator) holds one and not a byte less.
        char fit[7] = "";
        ok(http_add_header(fit, sizeof(fit), "K: v") && !strcmp(fit, "K: v\r\n"), "-H: fits exactly into 7 bytes");
        char tight[6] = "";
        ok(!http_add_header(tight, sizeof(tight), "K: v") && tight[0] == 0, "-H: one byte short is refused, nothing written");
        char two[HTTP_EXTRA_MAX + 1] = "";
        int added = 0;
        while (http_add_header(two, sizeof(two), "X-Fill: 0123456789")) added++;
        ok(added > 5 && strlen(two) <= HTTP_EXTRA_MAX, "-H: the block stops growing at the limit");
        ok(strlen(two) % 20 == 0, "-H: and holds only whole headers when full");
    }
    // --- memory ---------------------------------------------------------------
    {
        http_fetch_set_memory(cnt_room, cnt_alloc, cnt_free);

        // Opening a connection is when memory is shortest (a TLS handshake), so
        // the fetch holds only its URL then; the parser and the request come after.
        Fake f{}; f.responses[0] = R200; f.count = 1;
        HttpTransport t = fake_transport(&f);
        t.open = cnt_open;
        Buf b{}; b.refuse_after = -1;
        FetchResult r;
        g_held = g_held_at_open = 0; g_rooms = 0;
        bool good = http_fetch(&t, "http://example.com/x", sink, &b, nullptr, &r);
        ok(good && b.n == 11, "memory: a fetch through the counting allocator works");
        ok(g_held_at_open > 0 && g_held_at_open <= sizeof(HttpUrl) + 16,
           "memory: only the URL is held while the connection opens");
        ok(g_held == 0, "memory: everything is given back");

        // Short of memory: room is made, and the fetch goes ahead.
        Fake f2{}; f2.responses[0] = R200; f2.count = 1;
        HttpTransport t2 = fake_transport(&f2);
        Buf b2{}; b2.refuse_after = -1;
        g_held = 0; g_rooms = 0; g_refuse_left = 2;
        good = http_fetch(&t2, "http://example.com/x", sink, &b2, nullptr, &r);
        ok(good && b2.n == 11, "memory: refused twice, room made, then it works");
        ok(g_rooms == 2, "memory: one make-room step per refusal");
        ok(g_held == 0, "memory: everything is given back after making room");

        // Nothing more to give back: a memory error that says what it wanted.
        Fake f3{}; f3.responses[0] = R200; f3.count = 1;
        HttpTransport t3 = fake_transport(&f3);
        Buf b3{}; b3.refuse_after = -1;
        g_held = 0; g_rooms = 0; g_refuse_left = 1000;
        good = http_fetch(&t3, "http://example.com/x", sink, &b3, nullptr, &r);
        ok(!good && r.error == FETCH_ERR_MEMORY, "memory: no room at all is a memory error");
        ok(strstr(r.detail, "byte block") != nullptr, "memory: which says how much it wanted");
        ok(g_held == 0, "memory: nothing held after a refusal");
        g_refuse_left = 0;

        // A connection that never opened has no status: 0, not the allocation's fill.
        Fake f4{}; f4.fail_open = true;
        HttpTransport t4 = fake_transport(&f4);
        Buf b4{}; b4.refuse_after = -1;
        g_held = 0;
        good = http_fetch(&t4, "http://example.com/x", sink, &b4, nullptr, &r);
        ok(!good && r.error == FETCH_ERR_CONNECT && r.status == 0,
           "memory: a failed open reports status 0");
        ok(g_held == 0, "memory: nothing held after a failed open");

        // No block of 2 KB or more. The heap (core/rheap) serves those from the
        // top in one piece and smaller ones from wherever they fit; on a Pico W
        // with an SSH session open, the TLS connection left 28 KB in one piece
        // and the request's 4 KB in one block was then not to be had.
        {
            Fake f5{}; f5.responses[0] = "HTTP/1.1 302 Found\r\nLocation: /y\r\nContent-Length: 0\r\n\r\n";
            f5.responses[1] = R200; f5.count = 2;
            HttpTransport t5 = fake_transport(&f5);
            Buf b5{}; b5.refuse_after = -1;
            g_held = 0; g_rooms = 0; g_biggest = 0; g_allocs = 0;
            good = http_fetch(&t5, "http://example.com/x", sink, &b5, nullptr, &r);
            ok(good && b5.n == 11 && r.redirects == 1, "memory: a redirect through the counting allocator works");
            ok(g_biggest > 0 && g_biggest < 2048, "memory: every block a fetch takes is under 2 KB");
            ok(g_held == 0, "memory: everything is given back after a redirect");
        }
        // Each piece refused in turn, room or none: a memory error, status 0
        // (the parser never started), nothing held.
        for (uint32_t nth = 2; nth <= 3; nth++) {
            Fake f6{}; f6.responses[0] = R200; f6.count = 1;
            HttpTransport t6 = fake_transport(&f6);
            Buf b6{}; b6.refuse_after = -1;
            g_held = 0; g_rooms = 5; g_allocs = 0; g_refuse_nth = nth;
            good = http_fetch(&t6, "http://example.com/x", sink, &b6, nullptr, &r);
            ok(!good && r.error == FETCH_ERR_MEMORY && r.status == 0 && g_held == 0,
               "memory: a piece of the request refused after the open is a memory error, status 0, nothing held");
            g_refuse_nth = 0;
        }

        http_fetch_set_memory(nullptr, nullptr, nullptr);
    }
    printf("  %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
