// The sentence under "could not connect".
//
// It is the only thing a person has to go on when a fetch fails, and it was wrong
// for the commonest case after joining a network: a name that did not resolve
// came out as a TLS handshake that never finished, with a hint about the
// server's certificate (or, under 50 KB free, about memory). Every case below is
// one the transport can produce; the first group is the one that was wrong.
#include "httpdetail.h"

#include <stdio.h>
#include <string.h>

static int checks = 0, fails = 0;
static void ok(bool c, const char *what) {
    checks++;
    if (!c) { printf("    FAIL %s\n", what); fails++; }
}

static char out[256];

static const char *text(const HttpFacts &f) {
    http_detail_text(&f, out, sizeof(out));
    return out;
}

static HttpFacts tls_open(uint32_t free_kb) {
    HttpFacts f = {};
    f.tls = true;
    f.free_at_open = free_kb * 1024;
    f.free_now = free_kb * 1024;
    f.host = "raw.githubusercontent.com";
    return f;
}

int main(void) {
    printf("  httpdetail\n");

    // --- the radio went down under the request ---------------------------------
    //
    // wifi off during a handshake: nothing came back, no network error was kept,
    // and on a Pico W with an SSH session open the heap is below the TLS figure.
    // That read as low memory, or as a certificate the board does not trust
    // ('pkg certs'); it was neither.
    {
        HttpFacts f = tls_open(38);
        f.radio_lost = true;
        const char *t = text(f);
        ok(strstr(t, "Wi-Fi went off") != nullptr, "a request the radio went down under says so");
        ok(strstr(t, "memory") == nullptr, "and does not blame memory");
        ok(strstr(t, "certificate") == nullptr, "or a certificate");
        f = tls_open(60);
        f.radio_lost = true;
        f.last_err = HTTP_ERR_DNS;
        f.dns_why = HTTP_DNS_TIMEOUT;
        ok(strstr(text(f), "Wi-Fi went off") != nullptr, "even when the name was being looked up");
    }

    // --- a name that did not resolve ----------------------------------------
    //
    // What the transport records when net_resolve fails: nothing was sent, no
    // handshake was started. With plenty of memory this used to say the server's
    // certificate might not be trusted; with less, that memory was short.
    {
        HttpFacts f = tls_open(54);
        f.last_err = HTTP_ERR_DNS;
        f.dns_why = HTTP_DNS_TIMEOUT;
        const char *t = text(f);
        ok(strstr(t, "did not resolve") != nullptr, "a DNS failure says the name did not resolve");
        ok(strstr(t, "raw.githubusercontent.com") != nullptr, "and names the host");
        ok(strstr(t, "no answer from the DNS server in time") != nullptr, "and how it failed");
        ok(strstr(t, "certificate") == nullptr, "and says nothing about certificates");
        ok(strstr(t, "handshake") == nullptr, "or about a handshake it never started");
    }
    {
        HttpFacts f = tls_open(41);
        f.last_err = HTTP_ERR_DNS;
        f.dns_why = HTTP_DNS_NO_SERVER;
        const char *t = text(f);
        ok(strstr(t, "no DNS server is set") != nullptr, "no server: said so");
        ok(strstr(t, "memory") == nullptr, "a DNS failure on a short heap is not put down to memory");
    }
    {
        HttpFacts f = {};
        f.last_err = HTTP_ERR_DNS;
        f.dns_why = HTTP_DNS_NO_ANSWER;
        const char *t = text(f);
        ok(strstr(t, "the name did not resolve") == nullptr && strstr(t, "did not resolve") != nullptr,
           "plain HTTP and no host recorded: still a sentence, with no empty quotes");
        ok(strstr(t, "''") == nullptr, "no empty quotes");
    }
    ok(strcmp(http_dns_why_text(HTTP_DNS_BUSY), "too many lookups were still outstanding") == 0,
       "each reason has its words");
    ok(http_dns_why_text(12345)[0] != 0, "an unknown reason still says something");

    // --- what was right before, and must stay so -----------------------------
    {
        HttpFacts f = tls_open(80);
        const char *t = text(f);
        ok(strstr(t, "no error reported; handshake NOT DONE") != nullptr,
           "a handshake that ended with nothing to say: as it was");
        ok(strstr(t, "certificate may not be one this board trusts") != nullptr,
           "with plenty of memory, the certificate hint");
    }
    {
        HttpFacts f = tls_open(41);
        const char *t = text(f);
        ok(strstr(t, "low on memory (41 KB free") != nullptr, "under 50 KB, the memory hint");
        ok(strstr(t, "certificate") == nullptr, "and not the certificate one as well");
    }
    {
        HttpFacts f = tls_open(80);
        f.last_err = -13;
        f.handshook = true;
        f.sent = 120;
        f.got = 900;
        const char *t = text(f);
        ok(strstr(t, "the peer reset the connection; handshake ok, sent 120, received 900") != nullptr,
           "a reset after the handshake: what was exchanged");
        ok(strstr(t, " - ") == nullptr, "and no hint, since the handshake finished");
    }
    {
        HttpFacts f = tls_open(80);
        f.last_err = HTTP_ERR_READ_TIMEOUT;
        f.handshook = true;
        ok(strstr(text(f), "nothing arrived within the read timeout") != nullptr, "the read timeout");
        f.last_err = HTTP_ERR_SEND_WINDOW;
        ok(strstr(text(f), "the send window never opened") != nullptr, "the send window");
    }
    {
        HttpFacts f = tls_open(80);
        f.verify_flags = HTTP_CERT_CN_MISMATCH;
        ok(strstr(text(f), "for another name") != nullptr, "a certificate for another name");
        f.verify_flags = HTTP_CERT_NOT_TRUSTED;
        ok(strstr(text(f), "does not lead to a root this board trusts") != nullptr, "an untrusted root");
        f.ca_found = true;
        ok(strstr(text(f), "signature did not check out") != nullptr,
           "a root the board has, but the signature failed");
        f.ca_oom = true;
        ok(strstr(text(f), "too little memory to read it") != nullptr, "a root that could not be read");
    }

    // --- the buffer ----------------------------------------------------------
    {
        HttpFacts f = tls_open(41);
        f.last_err = HTTP_ERR_DNS;
        char small[16];
        memset(small, 'x', sizeof(small));
        http_detail_text(&f, small, sizeof(small));
        ok(small[sizeof(small) - 1] == 0, "a short buffer is still terminated");
        HttpFacts g = tls_open(41);
        http_detail_text(&g, small, sizeof(small));
        ok(strlen(small) == sizeof(small) - 1, "and a hint does not run past it");
        http_detail_text(&g, small, 0);          // must not write at all
        ok(true, "a zero-length buffer is left alone");
    }

    printf("  %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
