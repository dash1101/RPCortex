// A tailnet node: the keys and settings that persist, and the loop that runs
// control, the relays and the data plane together on one task.
#ifndef TN_NODE_H
#define TN_NODE_H

#include <stdint.h>
#include "tn_control.h"
#include "tn_engine.h"

#define TN_STATE_DIR  "/os/tailnet"
#define TN_STATE_FILE "/os/tailnet/state"

enum TnPhase { TNP_STOPPED, TNP_STARTING, TNP_LOGIN, TNP_RUNNING, TNP_RETRYING };

struct TnNode {
    TnCtl     ctl;
    TnNetmap  nm;
    TnEngine  eng;
    char      url[128];            // the control server, as given
    int16_t   dns_rc;              // what fw_dns_local_set last returned
    uint16_t  dns_n;               // and how many names it was given
    bool      have_keys;
    uint64_t  tai_saved;           // the TAI64 seconds high-water mark on flash
    volatile bool stop;            // asked to stop (tailnet down)
    volatile uint8_t phase;
    volatile uint32_t ping_req;    // an address `tailnet ping` wants pinged
    uint32_t  retry_at, backoff;
    uint32_t  reopen_at;           // when to try the UDP socket and the tunnel again
    uint32_t  started_ms, map_ms;
    uint32_t  updates_sent;
    char      status[128];
    bool      tun_open;
    bool      plain_derp;          // the relay is plain HTTP (a test Headscale)
    // For `tailnet status -v`: free memory as the node came up, and the longest
    // turn of its loop (a turn that long is a pause in every packet's path).
    uint32_t  heap_before, heap_up, heap_relay;
    uint32_t  loop_max_ms, loop_max_at;
    char      loop_max_what[16];
    // The last few turns over 50 ms once the node was up, with where the time
    // went: the place to look when a ping is slow.
    struct { uint32_t at, ms; char what[12]; } slow[6];
    uint8_t   nslow;
};

// Read the state file. 0, or -1 when there is none (never registered).
int  tnn_load(TnNode *n);
int  tnn_save(TnNode *n);
// Parse a login-server URL into the control settings (host, port, TLS).
int  tnn_set_url(TnNode *n, const char *url);
// New machine and node keys.
void tnn_new_keys(TnNode *n);
// Register (blocking). 0 authorized, 1 a person must visit n->ctl.auth_url, -1 failed.
int  tnn_register(TnNode *n, const char *auth_key);
// The loop. Returns when n->stop is set.
void tnn_run(TnNode *n);

#endif
