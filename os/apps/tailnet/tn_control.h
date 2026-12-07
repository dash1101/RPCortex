// The control client: ts2021 (Noise over an HTTP upgrade), HTTP/2 inside it,
// register, and the streamed map. See DESIGN.md, "Control (ts2021)".
//
// The setup (connect, upgrade, handshake, register) is done in one blocking call;
// after that the map stream is read a piece at a time from the daemon's loop
// (tnc_poll), so the data plane keeps running while the map trickles in.
#ifndef TN_CONTROL_H
#define TN_CONTROL_H

#include <stdint.h>
#include "tn_h2.h"
#include "tn_netmap.h"

#define TN_CAPVER 131

struct TnCtl {
    // --- set by the caller before tnc_connect
    char     host[64];
    uint16_t port;
    bool     tls;                  // Noise inside TLS (an https:// server on its own port)
    uint8_t  machine_priv[32], machine_pub[32];
    uint8_t  node_priv[32], node_pub[32];
    uint8_t  disco_pub[32];
    uint8_t  server_pub[32];       // the control server's Noise key
    char     hostname[40];         // what this node calls itself
    char     os_version[32];
    uint16_t home_derp;            // Hostinfo.NetInfo.PreferredDERP (0: not yet)
    TnNetmap *nm;
    // --- connection
    int      fd;
    uint8_t  tx_k[32], rx_k[32];
    uint64_t tx_n, rx_n;
    uint8_t  rbuf[4096 + 3];       // one record as it arrives, decrypted where it lies
    uint32_t rlen;
    // What this node sends is small (a register or map request is under 1 KB), so
    // its records are too: 3 bytes of header, up to TNC_TX_PLAIN of plaintext and
    // the 16-byte tag. What arrives can be a full 4096-byte record (rbuf).
    uint8_t  tbuf[1536];           // plaintext waiting to be sealed and sent
    uint32_t tlen;
    uint8_t  ep_state;             // the early payload: 0 header, 1 skipping it, 2 done
    uint8_t  ep_hdr[9];
    uint32_t ep_n;
    TnH2     h2;
    // --- requests
    uint32_t reg_stream, map_stream, upd_stream;
    int      reg_status;
    bool     reg_done;
    char     reg_snip[64];         // the start of the register answer, for an error message
    uint32_t reg_len;
    char     reg_err[96];          // its "Error", when it has one
    int      map_status;
    uint8_t  mf_hdr[4];
    uint32_t mf_hlen, mf_left;
    bool     map_ended;            // the stream ended or was reset: reconnect
    bool     goaway;
    uint32_t map_bytes;
    uint32_t last_rx_ms;
    // --- the register answer
    bool     authorized;
    bool     key_expired;
    char     auth_url[160];
    char     err[128];
};

// Fetch <scheme>://<host>[:port]/key?v=<capver> and parse "publicKey". 0 or -1.
int  tnc_fetch_server_key(const char *url, uint8_t out[32], char *err, unsigned errcap);

// Connect, upgrade, Noise, HTTP/2, and register (with auth_key when not null, and
// followup when a login URL is being waited for). 0 when authorized; 1 when it
// needs a person (auth_url is set); -1 on failure (err says why).
int  tnc_connect(TnCtl *c, const char *auth_key, const char *followup);
// Start the long-poll map. 0 or -1.
int  tnc_start_map(TnCtl *c);
// Read what has arrived, waiting up to timeout_ms. Each complete map message is
// applied to c->nm; returns how many were, or -1 when the connection is gone.
int  tnc_poll(TnCtl *c, uint32_t timeout_ms);
// Tell the server this node's endpoints and home relay. 0 or -1.
int  tnc_update(TnCtl *c, const char *const *eps, const int *types, int n);
void tnc_close(TnCtl *c);

// Exposed for the tests: the Noise IK initiation, and its completion from the
// server's 51-byte answer. `st` is 64 bytes of handshake state (h, ck) plus the
// ephemeral key (32).
int  tnc_noise_init(TnCtl *c, uint8_t msg[101], uint8_t st[96]);
int  tnc_noise_finish(TnCtl *c, const uint8_t resp[51], uint8_t st[96]);
int  tn_b64(const uint8_t *in, int n, char *out, int cap);

#endif
