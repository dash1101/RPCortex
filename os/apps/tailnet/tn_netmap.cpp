// The network map (tn_netmap.h): MapResponse JSON, streamed, into tables.
#include "tn_netmap.h"

#include <stdio.h>
#include <string.h>

// --- small parsers ------------------------------------------------------------

static int hexd(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool tn_parse_key(const char *s, const char *prefix, uint8_t out[32]) {
    size_t pl = strlen(prefix);
    if (strncmp(s, prefix, pl) != 0) return false;
    s += pl;
    for (int i = 0; i < 32; i++) {
        int a = hexd(s[2 * i]), b = a < 0 ? -1 : hexd(s[2 * i + 1]);
        if (a < 0 || b < 0) return false;
        out[i] = (uint8_t)(a << 4 | b);
    }
    return s[64] == 0;
}

static const char *parse_ip(const char *s, uint32_t *ip) {
    uint32_t v = 0;
    for (int part = 0; part < 4; part++) {
        if (*s < '0' || *s > '9') return nullptr;
        uint32_t n = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9') { n = n * 10 + (uint32_t)(*s++ - '0'); if (++digits > 3) return nullptr; }
        if (n > 255) return nullptr;
        v = v << 8 | n;
        if (part < 3) { if (*s != '.') return nullptr; s++; }
    }
    *ip = v;
    return s;
}

static const char *parse_uint(const char *s, uint32_t *out, uint32_t max) {
    uint32_t n = 0;
    if (*s < '0' || *s > '9') return nullptr;
    while (*s >= '0' && *s <= '9') { n = n * 10 + (uint32_t)(*s++ - '0'); if (n > max) return nullptr; }
    *out = n;
    return s;
}

static uint32_t mask_of(uint8_t len) { return len ? 0xffffffffu << (32 - len) : 0; }

bool tn_parse_prefix(const char *s, TnPrefix *out) {
    uint32_t ip, len = 32;
    const char *e = parse_ip(s, &ip);
    if (!e) return false;
    if (*e == '/') { e = parse_uint(e + 1, &len, 32); if (!e) return false; }
    if (*e) return false;
    out->len = (uint8_t)len;
    out->ip = ip & mask_of((uint8_t)len);
    return true;
}

bool tn_parse_ep(const char *s, TnEp *out) {
    uint32_t ip, port;
    const char *e = parse_ip(s, &ip);
    if (!e || *e != ':') return false;
    e = parse_uint(e + 1, &port, 65535);
    if (!e || *e) return false;
    out->ip = ip;
    out->port = (uint16_t)port;
    return true;
}

void tn_fmt_ip(uint32_t ip, char *out) {
    int n = 0;
    for (int i = 3; i >= 0; i--) {
        uint32_t b = (ip >> (8 * i)) & 0xff;
        if (b >= 100) out[n++] = (char)('0' + b / 100);
        if (b >= 10) out[n++] = (char)('0' + (b / 10) % 10);
        out[n++] = (char)('0' + b % 10);
        if (i) out[n++] = '.';
    }
    out[n] = 0;
}

void tn_hex(const uint8_t *p, int n, char *out) {
    static const char d[] = "0123456789abcdef";
    for (int i = 0; i < n; i++) { out[2 * i] = d[p[i] >> 4]; out[2 * i + 1] = d[p[i] & 15]; }
    out[2 * n] = 0;
}

static uint64_t to_u64(const char *s) {
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (uint64_t)(*s++ - '0');
    return v;
}

static int to_int(const char *s) {
    int v = 0;
    bool neg = *s == '-';
    if (neg) s++;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}

static void copy_str(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

// --- lookups -----------------------------------------------------------------

TnPeer *tnm_peer_by_key(TnNetmap *m, const uint8_t key[32]) {
    for (auto &p : m->peers) if (p.used && !memcmp(p.key, key, 32)) return &p;
    return nullptr;
}

TnPeer *tnm_peer_by_disco(TnNetmap *m, const uint8_t disco[32]) {
    for (auto &p : m->peers) if (p.used && p.has_disco && !memcmp(p.disco, disco, 32)) return &p;
    return nullptr;
}

TnPeer *tnm_peer_by_ip(TnNetmap *m, uint32_t ip) {
    TnPeer *best = nullptr;
    int bestlen = -1;
    for (auto &p : m->peers) {
        if (!p.used) continue;
        for (int i = 0; i < p.nallowed; i++) {
            const TnPrefix &a = p.allowed[i];
            if ((ip & mask_of(a.len)) == a.ip && a.len > bestlen) { best = &p; bestlen = a.len; }
        }
    }
    return best;
}

TnRegion *tnm_region(TnNetmap *m, int id) {
    for (int i = 0; i < m->nregions; i++) if (m->regions[i].id == id) return &m->regions[i];
    return nullptr;
}

static TnPeer *peer_by_id(TnNetmap *m, uint64_t id) {
    for (auto &p : m->peers) if (p.used && p.id == id) return &p;
    return nullptr;
}

// --- the filter ------------------------------------------------------------------

bool tnm_allows(const TnNetmap *m, uint32_t src, uint32_t dst, uint8_t proto, uint16_t dport) {
    if (m->rules_overflow) return false;
    uint8_t bit = proto == 1 ? TN_PROTO_ICMP : proto == 6 ? TN_PROTO_TCP :
                  proto == 17 ? TN_PROTO_UDP : proto == 132 ? TN_PROTO_SCTP : 0;
    if (!bit) return false;
    for (int i = 0; i < m->nrules; i++) {
        const TnRule &r = m->rules[i];
        if (!(r.protos & bit)) continue;
        if ((src & mask_of(r.src.len)) != r.src.ip) continue;
        if ((dst & mask_of(r.dst.len)) != r.dst.ip) continue;
        if (bit != TN_PROTO_ICMP && (dport < r.lo || dport > r.hi)) continue;
        return true;
    }
    return false;
}

static void rules_drop_set(TnNetmap *m, int set) {
    int k = 0;
    for (int i = 0; i < m->nrules; i++)
        if (set < 0 ? false : m->rules[i].set != set) m->rules[k++] = m->rules[i];
    m->nrules = (uint8_t)k;
    if (set < 0) m->rules_overflow = false;
}

static int set_index(TnNetmap *m, const char *name) {
    for (int i = 0; i < 4; i++) if (m->set_names[i][0] && !strcmp(m->set_names[i], name)) return i + 1;
    for (int i = 0; i < 4; i++) if (!m->set_names[i][0]) { copy_str(m->set_names[i], sizeof m->set_names[i], name); return i + 1; }
    return -1;
}

static void rule_commit(TnNetmap *m) {
    if (m->rcapgrant && m->nrdst == 0) return;         // a capability grant: no network access
    uint8_t protos = m->rprotos ? m->rprotos : (TN_PROTO_TCP | TN_PROTO_UDP | TN_PROTO_ICMP);
    for (int s = 0; s < m->nrsrc; s++)
        for (int d = 0; d < m->nrdst; d++) {
            if (m->nrules == TN_MAX_RULES) { m->rules_overflow = true; return; }
            TnRule &r = m->rules[m->nrules++];
            r.src = m->rsrc[s];
            r.dst = m->rdst[d].p;
            r.lo = m->rdst[d].lo;
            r.hi = m->rdst[d].hi;
            r.protos = protos;
            r.set = m->rset;
        }
}

// --- reading a map ------------------------------------------------------------

static TnNetmap *M(TnJson *j) { return (TnNetmap *)j->ctx; }
static const char *K(const TnJson *j, int i) { return j->path[i].key; }

static bool peer_list(const char *k) {
    return !strcmp(k, "Peers") || !strcmp(k, "PeersChanged") || !strcmp(k, "PeersChangedPatch");
}

static void peer_store(TnNetmap *m, const TnPeer &np) {
    TnPeer *p = peer_by_id(m, np.id);
    if (!p) for (auto &q : m->peers) if (!q.used) { p = &q; break; }
    if (!p) { m->dropped_peers++; return; }
    *p = np;
    p->used = true;
    p->stale = false;
    if (!p->nallowed && p->addr) {     // AllowedIPs absent: the same as Addresses (capver 112)
        p->allowed[0].ip = p->addr;
        p->allowed[0].len = 32;
        p->nallowed = 1;
    }
    m->changed |= TN_CHG_PEERS;
}

#define PF_DERP  0x1
#define PF_EPS   0x2
#define PF_KEY   0x4
#define PF_DISCO 0x8
#define PF_ONLINE 0x10

static void patch_apply(TnNetmap *m) {
    TnPeer *p = peer_by_id(m, m->cur.id);
    if (!p) return;
    if (m->patch_fields & PF_DERP) p->derp = m->cur.derp;
    if (m->patch_fields & PF_EPS) { memcpy(p->eps, m->cur.eps, sizeof p->eps); p->neps = m->cur.neps; }
    if (m->patch_fields & PF_KEY) memcpy(p->key, m->cur.key, 32);
    if (m->patch_fields & PF_DISCO) { memcpy(p->disco, m->cur.disco, 32); p->has_disco = true; }
    if (m->patch_fields & PF_ONLINE) p->online = m->cur.online;
    m->changed |= TN_CHG_PEERS;
}

static void on_container(TnJson *j, TnjType type, bool begin) {
    TnNetmap *m = M(j);
    int d = j->depth;
    // A peer, a patch: depth 3 inside a top-level list.
    if (d == 3 && type == TNJ_OBJECT && j->path[1].is_array && peer_list(K(j, 1))) {
        if (begin) {
            memset(&m->cur, 0, sizeof m->cur);
            m->cur.derp = 0;
            m->cur_patch = !strcmp(K(j, 1), "PeersChangedPatch");
            m->patch_fields = 0;
        } else if (m->cur_patch) {
            patch_apply(m);
        } else if (m->cur.id) {
            peer_store(m, m->cur);
        }
        return;
    }
    if (d == 2 && type == TNJ_ARRAY && !strcmp(K(j, 1), "Peers")) {
        if (begin) {
            for (auto &p : m->peers) p.stale = p.used;
            m->saw_full_peers = true;
        } else {
            for (auto &p : m->peers) if (p.used && p.stale) { p.used = false; m->changed |= TN_CHG_PEERS; }
        }
        return;
    }
    if (d == 2 && type == TNJ_OBJECT && !strcmp(K(j, 1), "DERPMap") && begin) {
        m->nregions = 0;
        m->changed |= TN_CHG_DERP;
        return;
    }
    // A region: root, DERPMap, Regions, <id>.
    if (d == 4 && type == TNJ_OBJECT && !strcmp(K(j, 1), "DERPMap") && !strcmp(K(j, 2), "Regions")) {
        if (begin) {
            memset(&m->reg, 0, sizeof m->reg);
            m->reg.id = (uint16_t)to_int(K(j, 3));
            m->reg_node_done = false;
        } else if (m->reg.host[0] && m->nregions < TN_MAX_REGIONS) {
            m->regions[m->nregions++] = m->reg;
        }
        return;
    }
    // A region's node: ... <id>, Nodes, [i]. The first that relays is kept.
    if (d == 6 && type == TNJ_OBJECT && !strcmp(K(j, 1), "DERPMap") && !strcmp(K(j, 4), "Nodes")) {
        if (!begin && m->reg.host[0] && !m->reg.stun_only) m->reg_node_done = true;
        if (begin && !m->reg_node_done) {
            uint16_t id = m->reg.id;
            bool avoid = m->reg.avoid;
            memset(&m->reg, 0, sizeof m->reg);
            m->reg.id = id;
            m->reg.avoid = avoid;
        }
        return;
    }
    // Filter rules: PacketFilter [ rule ], or PacketFilters { name: [ rule ] }.
    bool legacy = d == 3 && !strcmp(K(j, 1), "PacketFilter") && j->path[1].is_array;
    bool named = d == 4 && !strcmp(K(j, 1), "PacketFilters") && j->path[2].is_array;
    if ((legacy || named) && type == TNJ_OBJECT) {
        if (begin) {
            m->nrsrc = m->nrdst = 0;
            m->rprotos = 0;
            m->rcapgrant = false;
        } else {
            rule_commit(m);
        }
        return;
    }
    if (d == 2 && type == TNJ_ARRAY && !strcmp(K(j, 1), "PacketFilter") && begin) {
        rules_drop_set(m, 0);
        m->rules_overflow = false;                         // a whole new filter: judged afresh
        m->rset = 0;
        m->have_filter = true;
        m->changed |= TN_CHG_FILTER;
        return;
    }
    if (d == 3 && type == TNJ_ARRAY && !strcmp(K(j, 1), "PacketFilters") && begin) {
        int s = set_index(m, K(j, 2));
        if (s < 0) { m->rules_overflow = true; return; }
        rules_drop_set(m, s);
        m->rset = (uint8_t)s;
        m->have_filter = true;
        m->changed |= TN_CHG_FILTER;
        return;
    }
    // DstPorts element: IP and Ports {First, Last}.
    if ((legacy || named) == false && type == TNJ_OBJECT && begin) {
        int base = !strcmp(K(j, 1), "PacketFilter") ? 3 : !strcmp(K(j, 1), "PacketFilters") ? 4 : 0;
        if (base && d == base + 2 && !strcmp(K(j, base), "DstPorts") && m->nrdst < 8) {
            m->rdst[m->nrdst].p.ip = 0; m->rdst[m->nrdst].p.len = 33;    // 33: not yet given
            m->rdst[m->nrdst].lo = 0; m->rdst[m->nrdst].hi = 65535;
            m->nrdst++;
        }
    }
    if (type == TNJ_OBJECT && !begin) {
        int base = !strcmp(K(j, 1), "PacketFilter") ? 3 : !strcmp(K(j, 1), "PacketFilters") ? 4 : 0;
        if (base && d == base + 2 && !strcmp(K(j, base), "DstPorts") && m->nrdst) {
            if (m->rdst[m->nrdst - 1].p.len == 33) m->nrdst--;   // no usable IP (IPv6): dropped
        }
    }
}

static void self_value(TnNetmap *m, TnJson *j, const char *key, const char *v) {
    if (key && !strcmp(key, "Name")) { copy_str(m->self_name, sizeof m->self_name, v); m->changed |= TN_CHG_SELF; }
    if (!key && !strcmp(K(j, 2), "Addresses") && !m->self_addr) {
        TnPrefix p;
        if (tn_parse_prefix(v, &p) && p.len == 32) { m->self_addr = p.ip; m->have_self = true; m->changed |= TN_CHG_SELF; }
    }
}

static void peer_value(TnNetmap *m, TnJson *j, const char *key, TnjType t, const char *v) {
    TnPeer &c = m->cur;
    if (j->depth == 3 && key) {
        if (!strcmp(key, "ID") || !strcmp(key, "NodeID")) c.id = to_u64(v);
        else if (!strcmp(key, "Key")) { if (tn_parse_key(v, "nodekey:", c.key)) m->patch_fields |= PF_KEY; }
        else if (!strcmp(key, "DiscoKey")) { if (tn_parse_key(v, "discokey:", c.disco)) { c.has_disco = true; m->patch_fields |= PF_DISCO; } }
        else if (!strcmp(key, "Name")) {
            size_t k = 0;
            while (v[k] && v[k] != '.' && k < sizeof c.name - 1) { c.name[k] = v[k]; k++; }
            c.name[k] = 0;
        }
        else if (!strcmp(key, "HomeDERP") || !strcmp(key, "DERPRegion")) { c.derp = (uint16_t)to_int(v); m->patch_fields |= PF_DERP; }
        else if (!strcmp(key, "DERP") && !c.derp) {
            // The legacy form, "127.3.3.40:<region>".
            const char *colon = nullptr;
            for (const char *q = v; *q; q++) if (*q == ':') colon = q;
            if (colon) { c.derp = (uint16_t)to_int(colon + 1); m->patch_fields |= PF_DERP; }
        }
        else if (!strcmp(key, "Online")) { c.online = t == TNJ_TRUE; m->patch_fields |= PF_ONLINE; }
        return;
    }
    if (j->depth == 4 && !key) {
        const char *list = K(j, 3);
        if (!strcmp(list, "Addresses")) {
            TnPrefix p;
            if (!c.addr && tn_parse_prefix(v, &p) && p.len == 32) c.addr = p.ip;
        } else if (!strcmp(list, "AllowedIPs")) {
            TnPrefix p;
            if (c.nallowed < TN_MAX_ALLOWED && tn_parse_prefix(v, &p)) c.allowed[c.nallowed++] = p;
        } else if (!strcmp(list, "Endpoints")) {
            TnEp e;
            m->patch_fields |= PF_EPS;
            if (c.neps < TN_MAX_EPS && tn_parse_ep(v, &e)) c.eps[c.neps++] = e;
        }
    }
}

static void region_value(TnNetmap *m, TnJson *j, const char *key, TnjType t, const char *v) {
    if (!key) return;
    if (j->depth == 4) {
        if (!strcmp(key, "Avoid")) m->reg.avoid = t == TNJ_TRUE;
        return;
    }
    if (j->depth != 6 || m->reg_node_done) return;
    if (!strcmp(key, "HostName")) copy_str(m->reg.host, sizeof m->reg.host, v);
    else if (!strcmp(key, "IPv4")) { uint32_t ip; if (parse_ip(v, &ip) && !*parse_ip(v, &ip)) m->reg.ipv4 = ip; }
    else if (!strcmp(key, "DERPPort")) m->reg.derp_port = (uint16_t)to_int(v);
    else if (!strcmp(key, "STUNPort")) m->reg.stun_port = to_int(v);
    else if (!strcmp(key, "STUNOnly")) m->reg.stun_only = t == TNJ_TRUE;
}

// A source for the rule being read. More than fit makes the filter refuse
// everything (rules_overflow): never a wider rule than the server wrote.
static void src_add(TnNetmap *m, const TnPrefix &p) {
    if (m->nrsrc < sizeof m->rsrc / sizeof m->rsrc[0]) m->rsrc[m->nrsrc++] = p;
    else m->rules_overflow = true;
}

static bool parse_range(const char *s, uint32_t *lo, uint32_t *hi) {
    const char *e = parse_ip(s, lo);
    if (!e || *e != '-') return false;
    e = parse_ip(e + 1, hi);
    return e && !*e && *lo <= *hi;
}

static void filter_value(TnNetmap *m, TnJson *j, int base, const char *key, const char *v) {
    // base: depth of the rule object (3 for PacketFilter, 4 for PacketFilters).
    if (j->depth == base + 1 && !key) {
        const char *list = K(j, base);
        if (!strcmp(list, "SrcIPs")) {
            TnPrefix p;
            uint32_t lo, hi;
            if (!strcmp(v, "*")) { p.ip = 0; p.len = 0; src_add(m, p); }
            else if (tn_parse_prefix(v, &p)) src_add(m, p);
            else if (parse_range(v, &lo, &hi)) {
                // "a.b.c.d-e.f.g.h": the fewest prefixes that cover exactly the range.
                while (lo <= hi) {
                    uint8_t len = 32;
                    while (len > 0) {
                        uint32_t size = 1u << (32 - (len - 1));
                        if (len - 1 == 0 || (lo & (size - 1)) || lo + (size - 1) > hi || lo + (size - 1) < lo) break;
                        len--;
                    }
                    p.ip = lo; p.len = len;
                    src_add(m, p);
                    uint32_t step = len ? 1u << (32 - len) : 0;
                    if (!step || lo + step < lo) break;            // covered to the top
                    lo += step;
                }
            }
        } else if (!strcmp(list, "IPProto")) {
            int pr = to_int(v);
            m->rprotos |= pr == 1 ? TN_PROTO_ICMP : pr == 6 ? TN_PROTO_TCP : pr == 17 ? TN_PROTO_UDP :
                          pr == 132 ? TN_PROTO_SCTP : 0;
        }
        return;
    }
    if (j->depth == base && key && !strcmp(key, "CapGrant")) m->rcapgrant = true;
    if (!m->nrdst) return;
    auto &dp = m->rdst[m->nrdst - 1];
    if (j->depth == base + 2 && key && !strcmp(key, "IP")) {
        TnPrefix p;
        if (!strcmp(v, "*")) { dp.p.ip = 0; dp.p.len = 0; }
        else if (tn_parse_prefix(v, &p)) dp.p = p;
    } else if (j->depth == base + 3 && key && !strcmp(K(j, base + 2), "Ports")) {
        if (!strcmp(key, "First")) dp.lo = (uint16_t)to_int(v);
        else if (!strcmp(key, "Last")) dp.hi = (uint16_t)to_int(v);
    }
}

static void on_value(TnJson *j, const char *key, TnjType t, const char *v, int len) {
    (void)len;
    TnNetmap *m = M(j);
    int d = j->depth;
    if (d == 1 && key) {
        if (!strcmp(key, "KeepAlive") && t == TNJ_TRUE) m->keepalive = true;
        else if (!strcmp(key, "Domain")) copy_str(m->domain, sizeof m->domain, v);
        else if (!strcmp(key, "PacketFilter") && t == TNJ_NULL) { /* unchanged */ }
        return;
    }
    if (d >= 2 && !strcmp(K(j, 1), "DNSConfig") && m->dns_values < 0xffff) m->dns_values++;
    if (d == 2 && key && !strcmp(K(j, 1), "DNSConfig") && !strcmp(key, "Proxied")) {
        m->magic_dns = t == TNJ_TRUE;
        m->changed |= TN_CHG_DNS;
        return;
    }
    if (d >= 2 && !strcmp(K(j, 1), "Node") && !j->path[1].is_array) {
        if (d == 2) self_value(m, j, key, v);
        else if (d == 3 && !strcmp(K(j, 2), "Addresses")) self_value(m, j, nullptr, v);
        return;
    }
    if (d >= 3 && j->path[1].is_array && peer_list(K(j, 1))) { peer_value(m, j, key, t, v); return; }
    if (d == 2 && !strcmp(K(j, 1), "PeersRemoved") && !key) {
        TnPeer *p = peer_by_id(m, to_u64(v));
        if (p) { p->used = false; m->changed |= TN_CHG_PEERS; }
        return;
    }
    if (d == 2 && !strcmp(K(j, 1), "OnlineChange") && key) {
        TnPeer *p = peer_by_id(m, to_u64(key));
        if (p) { p->online = t == TNJ_TRUE; m->changed |= TN_CHG_PEERS; }
        return;
    }
    if (d >= 4 && !strcmp(K(j, 1), "DERPMap") && !strcmp(K(j, 2), "Regions")) { region_value(m, j, key, t, v); return; }
    if (d >= 3 && !strcmp(K(j, 1), "PacketFilter") && j->path[1].is_array) { filter_value(m, j, 3, key, v); return; }
    if (d == 2 && !strcmp(K(j, 1), "PacketFilters") && key && t == TNJ_NULL) {
        if (!strcmp(key, "*")) { rules_drop_set(m, -1); m->nrules = 0; for (auto &n : m->set_names) n[0] = 0; }
        else { int s = set_index(m, key); if (s > 0) rules_drop_set(m, s); }
        m->have_filter = true;
        m->changed |= TN_CHG_FILTER;
        return;
    }
    if (d >= 4 && !strcmp(K(j, 1), "PacketFilters")) { filter_value(m, j, 4, key, v); return; }
}

void tnm_init(TnNetmap *m) {
    memset(m, 0, sizeof *m);
}

void tnm_begin(TnNetmap *m) {
    m->js.on_value = on_value;
    m->js.on_container = on_container;
    m->js.ctx = m;
    tnj_init(&m->js);
    m->keepalive = false;
    m->saw_full_peers = m->saw_derpmap = m->saw_filter = false;
}

bool tnm_feed(TnNetmap *m, const char *p, int n) {
    return tnj_feed(&m->js, p, n);
}

bool tnm_end(TnNetmap *m) {
    if (!tnj_done(&m->js)) return false;
    m->messages++;
    if (m->keepalive) m->keepalives++;
    return true;
}

// --- MagicDNS names ------------------------------------------------------------------

static bool dns_add(TnDnsName *out, unsigned max, unsigned *n, const char *label, const char *suffix, uint32_t ip) {
    if (!label[0] || !ip) return true;
    char full[64];
    if (suffix[0]) snprintf(full, sizeof full, "%s.%s", label, suffix);
    else snprintf(full, sizeof full, "%s", label);
    // The short name, then the full one (when it fits the firmware's name).
    if (*n + 1 > max) return false;
    memset(&out[*n], 0, sizeof out[*n]);
    snprintf(out[*n].name, sizeof out[*n].name, "%s", label);
    out[(*n)++].ip = ip;
    if (suffix[0] && strlen(full) < sizeof out[0].name) {
        if (*n + 1 > max) return false;
        memset(&out[*n], 0, sizeof out[*n]);
        memcpy(out[*n].name, full, strlen(full) + 1);          // fits: checked above
        out[(*n)++].ip = ip;
    }
    return true;
}

unsigned tnm_dns_names(const TnNetmap *m, TnDnsName *out, unsigned max) {
    unsigned n = 0;
    if (!m->magic_dns || !m->have_self || !m->self_name[0]) return 0;
    // "host.tailnet.example." : the label, and what follows its first dot without the last dot.
    char self[24], suffix[48];
    size_t k = 0;
    while (m->self_name[k] && m->self_name[k] != '.' && k < sizeof self - 1) { self[k] = m->self_name[k]; k++; }
    self[k] = 0;
    const char *dot = strchr(m->self_name, '.');
    snprintf(suffix, sizeof suffix, "%s", dot ? dot + 1 : "");
    size_t sl = strlen(suffix);
    if (sl && suffix[sl - 1] == '.') suffix[sl - 1] = 0;
    if (!dns_add(out, max, &n, self, suffix, m->self_addr)) return n;
    for (const TnPeer &p : m->peers) {
        if (!p.used) continue;
        if (!dns_add(out, max, &n, p.name, suffix, p.addr)) break;
    }
    return n;
}
