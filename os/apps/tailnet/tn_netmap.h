// The network map: what the control server says the tailnet looks like.
//
// Kept from each MapResponse, as it streams past (tn_json): this node's address
// and name, each peer's keys, addresses, endpoints and home relay, the relay
// regions, and the packet filter. Everything else in a map (DNS, user profiles,
// capabilities, SSH policy, health) is read past and dropped.
//
// Deltas are applied the way tailscale.com/control/controlclient/map.go applies
// them: "Peers" replaces the list, "PeersChanged" replaces or adds whole peers,
// "PeersRemoved" drops them by node ID, "PeersChangedPatch" changes some fields of
// one, "OnlineChange" flips presence. A "DERPMap" replaces the regions;
// "PacketFilter" replaces the filter and "PacketFilters" changes it by name (with
// "*": null clearing it first).
#ifndef TN_NETMAP_H
#define TN_NETMAP_H

#include <stdint.h>
#include "tn_json.h"

#ifndef TN_MAX_PEERS
#define TN_MAX_PEERS   32
#endif
#define TN_MAX_EPS      4      // IPv4 endpoints kept per peer
#define TN_MAX_ALLOWED  4      // IPv4 allowed-IP prefixes kept per peer
#define TN_MAX_REGIONS 40
#define TN_MAX_RULES   48

struct TnPrefix { uint32_t ip; uint8_t len; };          // ip in host order: 100.64.0.1 = 0x64400001
struct TnEp     { uint32_t ip; uint16_t port; };

struct TnPeer {
    bool     used;
    bool     online;
    bool     stale;            // not in the latest full list (removed at its end)
    uint64_t id;
    uint8_t  key[32];          // node key: WireGuard's static public key, DERP's address
    uint8_t  disco[32];
    bool     has_disco;
    uint32_t addr;             // first IPv4 address
    TnPrefix allowed[TN_MAX_ALLOWED];
    uint8_t  nallowed;
    TnEp     eps[TN_MAX_EPS];
    uint8_t  neps;
    uint16_t derp;             // home region
    char     name[24];         // the first label of its name: "laptop" of "laptop.tailnet.ts.net."
};

struct TnRegion {
    uint16_t id;
    uint16_t derp_port;        // 0: 443
    int32_t  stun_port;        // 0: 3478, -1: none
    char     host[40];
    uint32_t ipv4;             // 0 when not given (resolve host)
    bool     stun_only;
    bool     avoid;
};

// One expanded filter entry: from `src`, to `dst` on ports lo..hi, protocols in
// the mask (bit n = IP protocol n for the four kept: 1 ICMP, 6 TCP, 17 UDP, 132
// SCTP as bit 3; 0 = TCP, UDP and ICMP, Tailscale's default).
struct TnRule {
    TnPrefix src, dst;
    uint16_t lo, hi;
    uint8_t  protos;
    uint8_t  set;              // which PacketFilters entry it came from (0: PacketFilter)
};

#define TN_PROTO_ICMP 0x1
#define TN_PROTO_TCP  0x2
#define TN_PROTO_UDP  0x4
#define TN_PROTO_SCTP 0x8

struct TnNetmap {
    // --- this node
    uint32_t self_addr;
    char     self_name[64];
    char     domain[48];
    bool     have_self;
    bool     magic_dns;        // DNSConfig.Proxied: the tailnet answers for its own names
    uint16_t dns_values;       // values seen inside DNSConfig, for `tailnet status -v`
    // --- everyone else
    TnPeer   peers[TN_MAX_PEERS];
    uint32_t dropped_peers;    // did not fit
    TnRegion regions[TN_MAX_REGIONS];
    uint8_t  nregions;
    TnRule   rules[TN_MAX_RULES];
    uint8_t  nrules;
    bool     rules_overflow;   // a filter had more than fits: everything is refused
    bool     have_filter;
    uint32_t messages;         // MapResponses read
    uint32_t keepalives;
    char     set_names[4][24]; // PacketFilters names, index+1 = TnRule.set
    // --- the parse in progress
    TnJson   js;
    TnPeer   cur;              // the peer being read
    bool     cur_patch;
    uint32_t patch_fields;
    TnRule   rcur;             // the filter rule being read: srcs and dsts expanded at its end
    TnPrefix rsrc[16];
    uint8_t  nrsrc;
    struct { TnPrefix p; uint16_t lo, hi; } rdst[8];
    uint8_t  nrdst;
    uint8_t  rprotos;
    bool     rcapgrant;
    uint8_t  rset;
    TnRegion reg;              // the region being read
    bool     reg_node_done;
    bool     saw_full_peers;
    bool     saw_derpmap;
    bool     saw_filter;
    bool     keepalive;
    uint32_t changed;          // TN_CHG_* since the caller last cleared it
};

#define TN_CHG_SELF    0x1
#define TN_CHG_PEERS   0x2
#define TN_CHG_DERP    0x4
#define TN_CHG_FILTER  0x8
#define TN_CHG_DNS     0x10

// A name the node answers for (MagicDNS), and its address; the firmware's FwDnsName.
struct TnDnsName { char name[48]; uint32_t ip; };
// Every machine on the tailnet, this one included, by its short name ("laptop") and its
// full one ("laptop.tailnet.example"), the base domain taken from this node's own name.
// Nothing when MagicDNS is off (the control server did not say Proxied) or the node has
// no name yet. At most `max` entries; returns how many.
unsigned tnm_dns_names(const TnNetmap *m, TnDnsName *out, unsigned max);

void tnm_init(TnNetmap *m);
// Start reading one MapResponse (the bytes after its 4-byte length).
void tnm_begin(TnNetmap *m);
bool tnm_feed(TnNetmap *m, const char *p, int n);
// The message is complete: apply what is pending. False if it did not parse.
bool tnm_end(TnNetmap *m);

TnPeer   *tnm_peer_by_key(TnNetmap *m, const uint8_t key[32]);
TnPeer   *tnm_peer_by_disco(TnNetmap *m, const uint8_t disco[32]);
TnPeer   *tnm_peer_by_ip(TnNetmap *m, uint32_t ip);     // allowed IPs, longest match
TnRegion *tnm_region(TnNetmap *m, int id);

// Would the filter let a packet in? proto 1/6/17/132, dport for TCP/UDP.
bool tnm_allows(const TnNetmap *m, uint32_t src, uint32_t dst, uint8_t proto, uint16_t dport);

// Parsers shared with the rest of the package.
bool tn_parse_key(const char *s, const char *prefix, uint8_t out[32]);
bool tn_parse_prefix(const char *s, TnPrefix *out);      // "a.b.c.d/n" or "a.b.c.d"
bool tn_parse_ep(const char *s, TnEp *out);              // "a.b.c.d:port"
void tn_fmt_ip(uint32_t ip, char *out);                  // 16 bytes
void tn_hex(const uint8_t *p, int n, char *out);         // 2n+1 bytes

#endif
