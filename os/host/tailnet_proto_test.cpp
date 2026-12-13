// tailnet_proto_test — the tailnet package's parsers: the streaming JSON reader,
// HPACK and HTTP/2, and the network map.
//
// Each of these is fed what a control server sends, split at every awkward place
// (one byte at a time, across frames), because the device receives it in TCP
// segments inside Noise records inside HTTP/2 frames and none of those borders
// line up. The HPACK strings are RFC 7541's own examples and blocks made by the
// `hpack` Python package (Huffman, a literal :status, a dynamic-table reference).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

#include "../include/rpc_app.h"
#include "../apps/tailnet/tn_json.h"
#include "../apps/tailnet/tn_h2.h"
#include "../apps/tailnet/tn_netmap.h"

static int g_checks, g_fails;
static void ck(bool cond, const char *what) {
    g_checks++;
    if (!cond) { g_fails++; printf("  FAIL: %s\n", what); }
}

static std::vector<uint8_t> unhex(const char *h) {
    std::vector<uint8_t> v;
    for (size_t i = 0; h[i] && h[i + 1]; i += 2) { unsigned x; sscanf(h + i, "%2x", &x); v.push_back((uint8_t)x); }
    return v;
}

// --- JSON ----------------------------------------------------------------------

static std::string g_events;
static void jv(TnJson *j, const char *key, TnjType t, const char *v, int) {
    char b[200];
    snprintf(b, sizeof b, "%d:%s=%s(%d)%s;", j->depth, key ? key : "[]", v, (int)t, j->truncated ? "T" : "");
    g_events += b;
}
static void jc(TnJson *j, TnjType t, bool begin) {
    char b[80];
    snprintf(b, sizeof b, "%s%s@%d;", begin ? "<" : ">", t == TNJ_ARRAY ? "a" : "o", j->depth);
    g_events += b;
}

static std::string parse(const char *s, int step, bool *ok) {
    TnJson j;
    j.on_value = jv; j.on_container = jc; j.ctx = nullptr;
    tnj_init(&j);
    g_events.clear();
    int n = (int)strlen(s);
    bool good = true;
    for (int i = 0; i < n; i += step) good = tnj_feed(&j, s + i, step < n - i ? step : n - i) && good;
    *ok = good && tnj_done(&j);
    return g_events;
}

static void test_json() {
    const char *doc = "{\"a\":1,\"b\":[true,false,null,\"x\\\"y\\u00e9\"],\"c\":{\"d\":{}},\"e\":[],\"f\":-1.5e3}";
    bool ok;
    std::string whole = parse(doc, 1000, &ok);
    ck(ok, "JSON: a document with every kind of value reads");
    ck(whole.find("1:a=1(1)") != std::string::npos, "JSON: a number under its key");
    ck(whole.find("2:[]=x\"y\xc3\xa9(0)") != std::string::npos, "JSON: escapes, \\u00e9 as UTF-8");
    ck(whole.find("2:[]=null(4)") != std::string::npos, "JSON: null inside an array");
    ck(whole.find("1:f=-1.5e3(1)") != std::string::npos, "JSON: a number with an exponent, as text");
    ck(whole.find("<o@3;>o@3;") != std::string::npos, "JSON: an empty object nested two deep");
    for (int step = 1; step < 12; step++) {
        bool ok2;
        std::string s = parse(doc, step, &ok2);
        char what[80];
        snprintf(what, sizeof what, "JSON: fed %d bytes at a time, the same events", step);
        ck(ok2 && s == whole, what);
    }
    parse("{\"a\":[1,2}", 1000, &ok);
    ck(!ok, "JSON: a mismatched bracket is malformed");
    parse("{\"a\":tru}", 1000, &ok);
    ck(!ok, "JSON: a misspelt literal is malformed");
    parse("{\"a\" 1}", 1000, &ok);
    ck(!ok, "JSON: a missing colon is malformed");
    std::string deep = "{";
    for (int i = 0; i < 20; i++) deep += "\"k\":{";
    deep += "\"z\":1" + std::string(21, '}');
    parse(deep.c_str(), 1000, &ok);
    ck(!ok, "JSON: nesting past the reader's depth is refused, not misread");
    std::string longv = "{\"v\":\"" + std::string(300, 'q') + "\"}";
    std::string ev = parse(longv.c_str(), 7, &ok);
    ck(ok && ev.find("(0)T;") != std::string::npos, "JSON: a long string is cut and says so");
}

// --- HPACK and HTTP/2 -------------------------------------------------------------

static void test_huffman() {
    struct { const char *hex, *text; } v[] = {
        { "f1e3c2e5f23a6ba0ab90f4ff", "www.example.com" },                 // RFC 7541 C.4.1
        { "a8eb10649cbf", "no-cache" },                                     // C.4.2
        { "6402", "302" },                                                   // C.6.1
        { "aec3771a4b", "private" },
        { "d07abe941054d444a8200595040b8166e082a62d1bff", "Mon, 21 Oct 2013 20:13:21 GMT" },
        { "9d29ad171863c78f0b97c8e9ae82ae43d3", "https://www.example.com" },
        { "1d75d0620d263d4c7441ea", "application/json" },
    };
    for (auto &t : v) {
        auto b = unhex(t.hex);
        char out[64];
        int n = tnh2_huff_decode(b.data(), (uint32_t)b.size(), out, sizeof out);
        char what[96];
        snprintf(what, sizeof what, "Huffman: %s", t.text);
        ck(n == (int)strlen(t.text) && !strcmp(out, t.text), what);
    }
    auto b = unhex("ffc7ffffddffdff9");                 // 00 ff 7e 7c: 13- to 28-bit codes
    char out[8];
    ck(tnh2_huff_decode(b.data(), 8, out, sizeof out) == 4 && (uint8_t)out[0] == 0 && (uint8_t)out[1] == 0xff &&
       out[2] == '~' && out[3] == '|', "Huffman: long codes, including a zero byte");
    auto bad = unhex("f1e3c2e5f23a6ba0ab90f4ffff");      // more than 7 bits of padding
    ck(tnh2_huff_decode(bad.data(), (uint32_t)bad.size(), out, sizeof out) < 0, "Huffman: bad padding is refused");
}

static void test_hpack() {
    TnH2 h;
    memset(&h, 0, sizeof h);
    h.dyn_max = 4096;
    // :status 401 (a literal with incremental indexing), content-type and date, Huffman.
    auto b1 = unhex("488268015f8b1d75d0620d263d4c7441ea6196dd6d5f4a01c52f948a0802714082e001700053168dff");
    ck(tnh2_decode_status(&h, b1.data(), (uint32_t)b1.size()) == 401, "HPACK: a literal :status 401");
    ck(h.ndyn == 3, "HPACK: three entries added to the dynamic table");
    auto b2 = unhex("c0bf");                              // the same two, from the dynamic table
    ck(tnh2_decode_status(&h, b2.data(), (uint32_t)b2.size()) == 401, "HPACK: :status from the dynamic table");
    auto b3 = unhex("88");
    ck(tnh2_decode_status(&h, b3.data(), 1) == 200, "HPACK: :status 200 from the static table");
    auto b4 = unhex("20");                                // size update to 0 empties the table
    ck(tnh2_decode_status(&h, b4.data(), 1) == 0 && h.ndyn == 0, "HPACK: a table size update to 0 evicts everything");
    ck(tnh2_decode_status(&h, b2.data(), 2) < 0, "HPACK: a reference past the table is an error");
}

struct H2Log { std::string sent; std::string data; int status = 0; bool ended = false; int resets = 0; };
static H2Log g_h2;
static int h2_send(void *, const uint8_t *p, uint32_t n) { g_h2.sent.append((const char *)p, n); return 0; }
static void h2_headers(void *, uint32_t s, int st, bool end) { if (s == 1 && st) g_h2.status = st; if (end) g_h2.ended = true; }
static void h2_data(void *, uint32_t s, const uint8_t *p, uint32_t n, bool end) {
    if (s == 1 && n) g_h2.data.append((const char *)p, n);
    if (end) g_h2.ended = true;
}
static void h2_reset(void *, uint32_t, uint32_t) { g_h2.resets++; }

static std::vector<uint8_t> frame(uint8_t type, uint8_t flags, uint32_t stream, const std::vector<uint8_t> &pl) {
    std::vector<uint8_t> f = { (uint8_t)(pl.size() >> 16), (uint8_t)(pl.size() >> 8), (uint8_t)pl.size(), type, flags,
                               (uint8_t)(stream >> 24), (uint8_t)(stream >> 16), (uint8_t)(stream >> 8), (uint8_t)stream };
    f.insert(f.end(), pl.begin(), pl.end());
    return f;
}

static void test_h2() {
    for (int step : { 1000, 1, 3, 7 }) {
        TnH2 h;
        memset(&h, 0, sizeof h);
        h.send = h2_send;
        h.ev.headers = h2_headers; h.ev.data = h2_data; h.ev.reset = h2_reset;
        h.authority = "control.example";
        g_h2 = H2Log();
        ck(tnh2_start(&h) == 0, "HTTP/2: the preface and SETTINGS go out");
        ck(g_h2.sent.compare(0, 24, "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n") == 0, "HTTP/2: the preface is exact");
        const char body[] = "{\"x\":1}";
        uint32_t st = tnh2_request(&h, "POST", "/machine/register", "application/json",
                                   (const uint8_t *)body, sizeof body - 1, "ts-lb", "nodekey:00");
        ck(st == 1, "HTTP/2: the first request is stream 1");
        size_t before = g_h2.sent.size();
        // The server: SETTINGS, PING, HEADERS (padded, split by CONTINUATION),
        // DATA padded and not, then END_STREAM.
        std::vector<uint8_t> in;
        auto add = [&](std::vector<uint8_t> f) { in.insert(in.end(), f.begin(), f.end()); };
        add(frame(4, 0, 0, { 0, 3, 0, 0, 0, 100 }));
        add(frame(6, 0, 0, { 1, 2, 3, 4, 5, 6, 7, 8 }));
        // A padded HEADERS without END_HEADERS: the fragment is 48 82 (a literal
        // :status, Huffman, two bytes long), one byte of padding; the value's two
        // bytes come in the CONTINUATION.
        add(frame(1, 0x8, 1, { 1, 0x48, 0x82, 0x00 }));
        add(frame(9, 0x4, 1, { 0x64, 0x02 }));                  // "302" in Huffman: 64 02
        add(frame(0, 0x8, 1, { 2, '{', '"', 'a', 'b', 0, 0 }));
        add(frame(0, 0x0, 1, { '"', ':', '2', '}' }));
        add(frame(0, 0x1, 1, {}));
        g_h2.status = 0;
        bool ok = true;
        for (size_t i = 0; i < in.size(); i += (size_t)step)
            ok = tnh2_feed(&h, in.data() + i, (uint32_t)(step < (int)(in.size() - i) ? step : in.size() - i)) && ok;
        char what[96];
        snprintf(what, sizeof what, "HTTP/2 (%d bytes at a time): frames parse", step);
        ck(ok, what);
        ck(g_h2.status == 302, "HTTP/2: :status from a padded HEADERS and its CONTINUATION");
        ck(g_h2.data == "{\"ab\":2}", "HTTP/2: DATA with its padding removed");
        ck(g_h2.ended, "HTTP/2: END_STREAM reported");
        std::string out = g_h2.sent.substr(before);
        // Expected in what was sent: SETTINGS ACK, PING ACK with the same bytes, WINDOW_UPDATEs.
        ck(out.find(std::string("\x00\x00\x00\x04\x01\x00\x00\x00\x00", 9)) != std::string::npos, "HTTP/2: SETTINGS acknowledged");
        ck(out.find(std::string("\x00\x00\x08\x06\x01\x00\x00\x00\x00\x01\x02\x03\x04\x05\x06\x07\x08", 17)) != std::string::npos,
           "HTTP/2: PING answered with its own payload");
        ck(out.find(std::string("\x00\x00\x04\x08\x00\x00\x00\x00\x01", 9)) != std::string::npos, "HTTP/2: the stream's window is given back");
    }
    // A protocol error: a CONTINUATION nobody started.
    TnH2 h;
    memset(&h, 0, sizeof h);
    h.send = h2_send;
    h.authority = "x";
    tnh2_start(&h);
    auto f = frame(9, 0x4, 1, { 0x88 });
    ck(!tnh2_feed(&h, f.data(), (uint32_t)f.size()), "HTTP/2: a stray CONTINUATION is an error");
    tnh2_start(&h);
    auto p = frame(5, 0x4, 1, { 0, 0, 0, 2, 0x88 });
    ck(!tnh2_feed(&h, p.data(), (uint32_t)p.size()), "HTTP/2: server push (refused in SETTINGS) is an error");
}

// --- the network map ----------------------------------------------------------------

static const char *kMap1 =
"{\"KeepAlive\":false,\"Node\":{\"ID\":3,\"Name\":\"rpc-pico2w.tailnet.example.\","
"\"Key\":\"nodekey:1111111111111111111111111111111111111111111111111111111111111111\","
"\"Addresses\":[\"fd7a:115c:a1e0::3/128\",\"100.64.0.3/32\"],\"CapMap\":{\"https://tailscale.com/cap/is-admin\":null,"
"\"x\":[{\"deep\":{\"er\":[1,2,{\"z\":[]}]}}]}},"
"\"DERPMap\":{\"Regions\":{\"1\":{\"RegionID\":1,\"RegionCode\":\"nyc\",\"Nodes\":[{\"Name\":\"1a\",\"RegionID\":1,"
"\"HostName\":\"derp1.example.com\",\"IPv4\":\"192.0.2.1\",\"IPv6\":\"2001:db8::1\"},{\"Name\":\"1b\",\"HostName\":\"derp1b.example.com\"}]},"
"\"999\":{\"RegionID\":999,\"Avoid\":true,\"Nodes\":[{\"Name\":\"s\",\"HostName\":\"stun.example\",\"STUNOnly\":true,\"STUNPort\":3478},"
"{\"Name\":\"r\",\"HostName\":\"relay.example\",\"DERPPort\":8443,\"STUNPort\":-1}]}}},"
"\"Peers\":[{\"ID\":1,\"Name\":\"laptop.tailnet.example.\",\"Key\":\"nodekey:2222222222222222222222222222222222222222222222222222222222222222\","
"\"DiscoKey\":\"discokey:3333333333333333333333333333333333333333333333333333333333333333\","
"\"Addresses\":[\"100.64.0.1/32\",\"fd7a:115c:a1e0::1/128\"],\"AllowedIPs\":[\"100.64.0.1/32\",\"192.168.5.0/24\"],"
"\"Endpoints\":[\"203.0.113.9:41641\",\"[2001:db8::9]:41641\",\"10.0.0.9:41641\"],\"HomeDERP\":1,\"Online\":true},"
"{\"ID\":2,\"Name\":\"phone.tailnet.example.\",\"Key\":\"nodekey:4444444444444444444444444444444444444444444444444444444444444444\","
"\"Addresses\":[\"100.64.0.2/32\"],\"DERP\":\"127.3.3.40:999\"}],"
"\"DNSConfig\":{\"Routes\":{\"100.100.in-addr.arpa\":[],\"tailnet.example\":null}},"
"\"PacketFilter\":[{\"SrcIPs\":[\"100.64.0.1\",\"192.168.5.0/24\"],\"DstPorts\":[{\"IP\":\"100.64.0.3\",\"Ports\":{\"First\":22,\"Last\":22}},"
"{\"IP\":\"fd7a:115c:a1e0::3\",\"Ports\":{\"First\":22,\"Last\":22}}]},"
"{\"SrcIPs\":[\"*\"],\"DstPorts\":[{\"IP\":\"*\",\"Ports\":{\"First\":8080,\"Last\":8090}}],\"IPProto\":[17]},"
"{\"SrcIPs\":[\"100.64.0.2\"],\"CapGrant\":[{\"Dsts\":[\"100.64.0.3/32\"],\"Caps\":[\"x\"]}]}],"
"\"UserProfiles\":[{\"ID\":1,\"LoginName\":\"someone\",\"DisplayName\":\"Some One\"}]}";

static void feed_map(TnNetmap *m, const char *s, int step) {
    tnm_begin(m);
    int n = (int)strlen(s);
    for (int i = 0; i < n; i += step) tnm_feed(m, s + i, step < n - i ? step : n - i);
    ck(tnm_end(m), "map: the message parses whole");
}

static void test_netmap() {
    static TnNetmap m;
    for (int step : { 100000, 1, 13 }) {
        tnm_init(&m);
        feed_map(&m, kMap1, step);
        char ip[16];
        tn_fmt_ip(m.self_addr, ip);
        ck(!strcmp(ip, "100.64.0.3"), "map: this node's IPv4 address, the IPv6 one passed over");
        ck(!strcmp(m.self_name, "rpc-pico2w.tailnet.example."), "map: this node's name");
        int np = 0;
        for (auto &p : m.peers) np += p.used;
        ck(np == 2, "map: two peers");
        uint32_t a1 = 0x64400001, a2 = 0x64400002;
        TnPeer *l = tnm_peer_by_ip(&m, a1), *ph = tnm_peer_by_ip(&m, a2);
        ck(l && !strcmp(l->name, "laptop"), "map: a peer by its address, named by its first label");
        ck(l && l->has_disco && l->disco[0] == 0x33 && l->key[31] == 0x22, "map: its node and disco keys");
        ck(l && l->neps == 2 && l->eps[0].port == 41641 && l->eps[1].ip == 0x0a000009, "map: IPv4 endpoints kept, IPv6 passed over");
        ck(l && l->derp == 1 && l->online, "map: home relay from HomeDERP, online");
        ck(tnm_peer_by_ip(&m, 0xc0a80542) == l, "map: a subnet route in AllowedIPs routes to its peer");
        ck(ph && ph->derp == 999 && ph->nallowed == 1, "map: the legacy DERP string, and AllowedIPs from Addresses");
        ck(m.nregions == 2, "map: two relay regions");
        TnRegion *r1 = tnm_region(&m, 1), *r9 = tnm_region(&m, 999);
        ck(r1 && !strcmp(r1->host, "derp1.example.com") && r1->ipv4 == 0xc0000201, "map: a region's first node");
        ck(r9 && !strcmp(r9->host, "relay.example") && r9->derp_port == 8443 && r9->avoid, "map: a STUN-only first node skipped");
        // The filter: 100.64.0.1 and 192.168.5.0/24 to port 22; anyone to UDP 8080-8090.
        uint32_t self = 0x64400003;
        ck(tnm_allows(&m, a1, self, 6, 22), "filter: the laptop may SSH in");
        ck(tnm_allows(&m, 0xc0a80507, self, 6, 22), "filter: so may its subnet");
        ck(!tnm_allows(&m, a2, self, 6, 22), "filter: the phone may not (a capability grant is not access)");
        ck(!tnm_allows(&m, a1, self, 6, 23), "filter: other ports stay shut");
        ck(tnm_allows(&m, a2, self, 17, 8085) && !tnm_allows(&m, a2, self, 6, 8085), "filter: IPProto limits a rule to UDP");
        ck(tnm_allows(&m, a1, self, 1, 0), "filter: ICMP to an allowed destination (the default protocols)");
    }
    // Deltas.
    feed_map(&m, "{\"PeersChangedPatch\":[{\"NodeID\":1,\"DERPRegion\":999,\"Endpoints\":[\"198.51.100.1:1\"]}]}", 5);
    TnPeer *l = tnm_peer_by_ip(&m, 0x64400001);
    ck(l && l->derp == 999 && l->neps == 1 && l->eps[0].ip == 0xc6336401 && l->has_disco, "map: a patch changes only its fields");
    feed_map(&m, "{\"OnlineChange\":{\"1\":false}}", 3);
    ck(l && !l->online, "map: OnlineChange");
    feed_map(&m, "{\"PeersRemoved\":[2]}", 1);
    ck(!tnm_peer_by_ip(&m, 0x64400002), "map: PeersRemoved");
    feed_map(&m, "{\"PeersChanged\":[{\"ID\":7,\"Name\":\"new.\",\"Key\":\"nodekey:5555555555555555555555555555555555555555555555555555555555555555\",\"Addresses\":[\"100.64.0.7/32\"]}]}", 2);
    ck(tnm_peer_by_ip(&m, 0x64400007) && tnm_peer_by_ip(&m, 0x64400001), "map: PeersChanged adds without removing");
    feed_map(&m, "{\"Peers\":[{\"ID\":7,\"Name\":\"new.\",\"Key\":\"nodekey:5555555555555555555555555555555555555555555555555555555555555555\",\"Addresses\":[\"100.64.0.7/32\"]}]}", 2);
    ck(tnm_peer_by_ip(&m, 0x64400007) && !tnm_peer_by_ip(&m, 0x64400001), "map: a full Peers list replaces the old one");
    feed_map(&m, "{\"PacketFilters\":{\"*\":null,\"base\":[{\"SrcIPs\":[\"100.64.0.7\"],\"DstPorts\":[{\"IP\":\"*\",\"Ports\":{\"First\":0,\"Last\":65535}}]}]}}", 4);
    ck(tnm_allows(&m, 0x64400007, 0x64400003, 6, 22) && !tnm_allows(&m, 0x64400001, 0x64400003, 6, 22),
       "map: PacketFilters with \"*\": null replaces the filter");
    feed_map(&m, "{\"PacketFilters\":{\"base\":null}}", 4);
    ck(!tnm_allows(&m, 0x64400007, 0x64400003, 6, 22), "map: a named filter set removed");
    // A range in SrcIPs, as tailscale.com writes some: 100.64.0.5-100.64.0.12 is
    // .5/32, .6/31, .8/30, .12/32.
    feed_map(&m, "{\"PacketFilter\":[{\"SrcIPs\":[\"100.64.0.5-100.64.0.12\"],\"DstPorts\":[{\"IP\":\"*\",\"Ports\":{\"First\":22,\"Last\":22}}]}]}", 3);
    bool in_all = true;
    for (uint32_t a = 0x64400005; a <= 0x6440000c; a++) in_all = in_all && tnm_allows(&m, a, 0x64400003, 6, 22);
    ck(in_all && m.nrules == 4, "filter: an address range becomes the four prefixes that cover it");
    ck(!tnm_allows(&m, 0x64400004, 0x64400003, 6, 22) && !tnm_allows(&m, 0x6440000d, 0x64400003, 6, 22),
       "filter: and nothing either side of it");
    // MagicDNS: nothing until the control server says Proxied; then every node by its short and full name.
    {
        TnDnsName dn[16];
        tnm_init(&m);
        feed_map(&m, kMap1, 100000);
        ck(tnm_dns_names(&m, dn, 16) == 0 && !m.magic_dns, "dns: a map without Proxied answers no names");
        feed_map(&m, "{\"DNSConfig\":{\"Domains\":[\"tailnet.example\"],\"Proxied\":true}}", 3);
        ck(m.magic_dns && (m.changed & TN_CHG_DNS), "dns: Proxied turns it on and says so");
        unsigned k = tnm_dns_names(&m, dn, 16);
        ck(k == 6, "dns: three nodes, each by short and full name");
        bool self_short = false, self_full = false, laptop_full = false, phone_short = false;
        for (unsigned i = 0; i < k; i++) {
            if (!strcmp(dn[i].name, "rpc-pico2w") && dn[i].ip == 0x64400003) self_short = true;
            if (!strcmp(dn[i].name, "rpc-pico2w.tailnet.example") && dn[i].ip == 0x64400003) self_full = true;
            if (!strcmp(dn[i].name, "laptop.tailnet.example") && dn[i].ip == 0x64400001) laptop_full = true;
            if (!strcmp(dn[i].name, "phone") && dn[i].ip == 0x64400002) phone_short = true;
        }
        ck(self_short && self_full && laptop_full && phone_short, "dns: the right names and addresses");
        ck(tnm_dns_names(&m, dn, 3) == 3, "dns: stops at the room it is given");
        feed_map(&m, "{\"DNSConfig\":{\"Proxied\":false}}", 5);
        ck(!m.magic_dns && tnm_dns_names(&m, dn, 16) == 0, "dns: Proxied false takes them away again");
    }
    feed_map(&m, "{\"KeepAlive\":true}", 1);
    ck(m.keepalives == 1, "map: a keep-alive is counted and changes nothing");
}

int main() {
    test_json();
    test_huffman();
    test_hpack();
    test_h2();
    test_netmap();
    printf("tailnet_proto_test: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
