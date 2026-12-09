// See httpdetail.h.
#include "httpdetail.h"

#include <stdio.h>
#include <string.h>

const char *http_dns_why_text(int why) {
    switch (why) {
        case HTTP_DNS_NO_SERVER: return "no DNS server is set";
        case HTTP_DNS_REFUSED:   return "the lookup could not be started";
        case HTTP_DNS_NO_ANSWER: return "the DNS server gave no address for it";
        case HTTP_DNS_TIMEOUT:   return "no answer from the DNS server in time";
        case HTTP_DNS_BUSY:      return "too many lookups were still outstanding";
        default:                 return "it did not resolve";
    }
}

static void append(char *out, unsigned cap, const char *fmt, unsigned a, unsigned b) {
    size_t n = strlen(out);
    if (n + 1 < cap) snprintf(out + n, cap - n, fmt, a, b);
}

void http_detail_text(const HttpFacts *f, char *out, unsigned cap) {
    if (!out || !cap) return;
    out[0] = 0;

    // First of all: the radio went down under the request (wifi off). Whatever
    // else was recorded followed from that, and the heap and certificate guesses
    // below would send the reader the wrong way.
    if (f->radio_lost) {
        snprintf(out, cap, "Wi-Fi went off during the request; %s, sent %lu, received %lu",
                 f->handshook ? (f->tls ? "after the handshake" : "after it connected")
                              : (f->tls ? "before the handshake finished" : "before it connected"),
                 (unsigned long)f->sent, (unsigned long)f->got);
        return;
    }

    // Before anything about TLS: no connection was attempted, so nothing about
    // handshakes, certificates or the heap applies.
    if (f->last_err == HTTP_ERR_DNS) {
        snprintf(out, cap, "the name %s%s%s did not resolve: %s. Nothing was sent",
                 f->host ? "'" : "", f->host ? f->host : "", f->host ? "'" : "",
                 http_dns_why_text(f->dns_why));
        return;
    }

    if (f->tls && (f->verify_flags & HTTP_CERT_NOT_TRUSTED) && !f->ca_oom && f->ca_found) {
        // Both causes look the same from here: the check ran out of memory, or the
        // chain was not really signed by that root (forged or broken). Neither is
        // claimed; the free memory is given so the first can be judged.
        snprintf(out, cap, "refused the server: its chain names a root the board has, but the "
                 "signature did not check out. Either the check ran short of memory (%u KB free) "
                 "or the certificate was not signed by that root. Nothing was sent",
                 (unsigned)(f->free_now / 1024));
        return;
    }
    if (f->tls && (f->verify_flags & HTTP_CERT_NOT_TRUSTED) && f->ca_oom) {
        snprintf(out, cap, "refused the server: the board trusts its root but had too little memory to read it "
                 "(%u KB free, heap fragmented or too small). Nothing was sent. Try again with less running",
                 (unsigned)(f->free_now / 1024));
        return;
    }
    if (f->tls && f->verify_flags) {
        uint32_t v = f->verify_flags;
        const char *what =
            (v & HTTP_CERT_CN_MISMATCH) ? "its certificate is for another name (someone else's server, or a misconfigured one)" :
            (v & HTTP_CERT_NOT_TRUSTED) ? "its certificate does not lead to a root this board trusts" :
            (v & HTTP_CERT_REVOKED)     ? "its certificate is revoked" :
                                          "its certificate did not verify";
        snprintf(out, cap, "refused the server: %s (flags 0x%lx). Nothing was sent. A root can be added in /os/ca.pem (sudo); see 'pkg certs'",
                 what, (unsigned long)v);
        return;
    }

    const char *why = "";
    switch (f->last_err) {
        case 0:                     why = "no error reported"; break;
        case HTTP_ERR_SEND_WINDOW:  why = "the send window never opened"; break;
        case HTTP_ERR_READ_TIMEOUT: why = "nothing arrived within the read timeout"; break;
        case -13:                   why = "the peer reset the connection"; break;   // ERR_RST
        case -14:                   why = "the connection closed"; break;           // ERR_CLSD
        case -11:                   why = "the peer aborted"; break;                // ERR_ABRT
        case -1:                    why = "out of memory in the network stack"; break;
        default:                    why = "lwIP error"; break;
    }
    snprintf(out, cap, "%s; handshake %s, sent %lu, received %lu",
             why, f->handshook ? "ok" : "NOT DONE",
             (unsigned long)f->sent, (unsigned long)f->got);

    // A TLS handshake that dies before anything is exchanged, with no network
    // error behind it, is nearly always the heap: it takes about 45 KB for the
    // session, the certificate chain and the key exchange, and mbedtls reports a
    // failed allocation only as "the handshake did not finish". Measured on a
    // Pico 2 W: 41 KB free failed, 47 KB free worked.
    if (f->tls && !f->handshook && f->free_at_open < HTTP_TLS_HEAP_NEEDED) {
        append(out, cap, " - low on memory (%u KB free, TLS needs about %u KB): 'unload' a package or 'reboot'",
               (unsigned)(f->free_at_open / 1024), (unsigned)(HTTP_TLS_HEAP_NEEDED / 1024));
    } else if (f->tls && !f->handshook && f->last_err == 0) {
        // No network error, no memory shortage and no reason from the
        // certificate check: in practice a server this board would not trust,
        // refused before the check could say more.
        size_t n = strlen(out);
        if (n + 1 < cap)
            snprintf(out + n, cap - n, " - the server's certificate may not be one this board trusts ('pkg certs')");
    }
}
