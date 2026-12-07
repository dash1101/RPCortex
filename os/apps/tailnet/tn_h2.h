// A small HTTP/2 client (RFC 9113), for the control protocol.
//
// Tailscale's control server speaks HTTP/2 without TLS inside the Noise channel
// (Go's h2c), so a request is a HEADERS and a DATA frame on a new stream and a
// response comes back the same way. This does what that conversation needs and
// no more: the connection preface and SETTINGS, requests with a body, response
// status and body per stream, flow control on the receive side (the map stream
// never ends, and a client that never sends WINDOW_UPDATE stops it after 64 KB),
// PING answered, RST_STREAM and GOAWAY reported. No server push (refused in
// SETTINGS), no priorities, no trailers kept.
//
// Response headers are decoded with HPACK (RFC 7541), Huffman included, because
// that is how Go's server writes them; only :status is kept. The dynamic table is
// set to 0 in SETTINGS, so a server that honours it never indexes; one that does
// anyway is followed correctly.
#ifndef TN_H2_H
#define TN_H2_H

#include <stdint.h>

// The largest control frame or header block kept. Go's server answers with a few
// dozen bytes of headers, its SETTINGS are under 40 and a PING is 8; a GOAWAY's
// debug text past this is dropped (only its first 8 bytes are read).
#define TNH2_CBUF 512

struct TnH2Events {
    // :status of a response (0 when it could not be read).
    void (*headers)(void *ctx, uint32_t stream, int status, bool end_stream);
    void (*data)(void *ctx, uint32_t stream, const uint8_t *p, uint32_t n, bool end_stream);
    void (*reset)(void *ctx, uint32_t stream, uint32_t code);
    void (*goaway)(void *ctx, uint32_t last_stream, uint32_t code);
};

struct TnH2Dyn { uint16_t size; int16_t status; uint8_t name_len; };

struct TnH2 {
    // --- the caller's
    int  (*send)(void *ctx, const uint8_t *p, uint32_t n);   // 0, or negative on failure
    void *ctx;
    TnH2Events ev;
    const char *authority;      // :authority of every request
    // --- state
    uint32_t next_stream;
    uint8_t  fh[9];
    uint8_t  fhlen;
    uint32_t flen, fpos;
    uint8_t  ftype, fflags;
    uint32_t fstream;
    uint8_t  pad;               // DATA padding still to skip at the end
    bool     padread;           // the pad-length byte has been read
    uint8_t  cbuf[TNH2_CBUF];
    uint32_t clen;
    uint32_t hstream;           // stream of a header block being collected
    bool     hend;              // that block's HEADERS had END_STREAM
    uint32_t unacked;           // DATA bytes consumed and not yet returned in WINDOW_UPDATE
    TnH2Dyn  dyn[16];
    uint8_t  ndyn;
    uint32_t dyn_size, dyn_max;
    bool     failed;
};

// Sends the preface and SETTINGS. 0, or negative when the send failed.
int  tnh2_start(TnH2 *h);
// A request on a new stream; returns the stream id, or 0. `extra` is one more
// header ("name\0value") or null.
uint32_t tnh2_request(TnH2 *h, const char *method, const char *path,
                      const char *content_type, const uint8_t *body, uint32_t len,
                      const char *extra_name, const char *extra_value);
// Bytes from the server. False once the connection must be dropped (a protocol
// error, or a send that failed).
bool tnh2_feed(TnH2 *h, const uint8_t *p, uint32_t n);

// Exposed for tests: HPACK string and header-block decoding.
int  tnh2_huff_decode(const uint8_t *in, uint32_t n, char *out, uint32_t cap);
int  tnh2_decode_status(TnH2 *h, const uint8_t *blk, uint32_t n);

#endif
