// What the last HTTP connection over Wi-Fi did, as a sentence for a failure message.
//
// The transport (shell/httptransport.cpp) records the facts as a connection goes;
// this turns them into the line under "could not connect". It is here, away from
// lwIP and mbedTLS, so every case can be checked on a host: the message is the
// only thing a person has to go on, and it was wrong in a way nothing showed. A
// name that did not resolve read "no error reported; handshake NOT DONE, sent 0,
// received 0 - the server's certificate may not be one this board trusts": a DNS
// failure reported as a TLS one, which sent the reader (and one earlier fix) off
// after certificates and kept TLS sessions.
#ifndef RPC_HTTPDETAIL_H
#define RPC_HTTPDETAIL_H

#include <stdint.h>

// HttpFacts::last_err values that are not lwIP's (those are small negatives).
#define HTTP_ERR_SEND_WINDOW  (-100)   // the send window never opened
#define HTTP_ERR_READ_TIMEOUT (-101)   // nothing arrived within the read timeout
#define HTTP_ERR_DNS          (-102)   // the host's name did not resolve

// Why a certificate was refused; the transport maps mbedTLS's MBEDTLS_X509_BADCERT_*
// onto these (static_asserts there keep them equal).
#define HTTP_CERT_REVOKED      0x02u
#define HTTP_CERT_CN_MISMATCH  0x04u
#define HTTP_CERT_NOT_TRUSTED  0x08u

// How DNS failed, for HTTP_ERR_DNS and for the log (net_resolve).
enum HttpDnsWhy {
    HTTP_DNS_OK = 0,
    HTTP_DNS_NO_SERVER,     // no DNS server is set (lwIP refuses at once)
    HTTP_DNS_REFUSED,       // lwIP would not start the query (no memory, a bad name)
    HTTP_DNS_NO_ANSWER,     // the query ended without an address (lwIP gave up, or no such name)
    HTTP_DNS_TIMEOUT,       // nothing within the wait; lwIP may still be asking
    HTTP_DNS_BUSY,          // too many lookups still outstanding
};

struct HttpFacts {
    const char *host;        // for a DNS failure; may be null
    int      last_err;       // lwIP's error, or one of HTTP_ERR_*; 0 for none
    int      dns_why;        // HttpDnsWhy, when last_err is HTTP_ERR_DNS
    bool     tls;
    bool     handshook;      // the connection (for TLS, the handshake) finished
    uint32_t verify_flags;   // HTTP_CERT_* bits from the certificate check
    bool     ca_found;       // a built-in root matched the chain's issuer
    bool     ca_oom;         // a root that matched could not be read for want of memory
    uint32_t free_at_open;   // heap free when the connection was opened, bytes
    uint32_t free_now;       // heap free now, bytes
    uint32_t sent, got;      // request bytes handed over, payload bytes received
    bool     radio_lost;     // the radio went down while it was under way (wifi off)
};

// How much free heap a TLS handshake wants: below this a handshake that did not
// finish is put down to memory.
#define HTTP_TLS_HEAP_NEEDED (50u * 1024u)

// What went wrong, in a sentence, into out (always terminated).
void http_detail_text(const HttpFacts *f, char *out, unsigned cap);

// The DNS failure alone, for the log: "no DNS server is set", "no answer in 6 s".
const char *http_dns_why_text(int why);

#endif
