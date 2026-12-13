// Names a package answers for: what MagicDNS needs.
//
// A package that knows names the DNS servers do not (the tailnet package knows every
// peer on the tailnet) hands the firmware a list, and the resolver (shell/net.cpp)
// looks there before it asks a server. So `ping pi`, `ssh pi.tail1234.ts.net` and
// every package's fw_net_* lookup all find a tailnet machine by name, with no change
// to any of them.
//
// Pure: no radio, no lock. The caller serialises (shell/netpkg.cpp holds the lwIP
// lock). A name is an exact, case-insensitive match; the package registers the short
// name and the full one. A trailing dot on what is looked up is ignored.
#ifndef RPC_LOCALDNS_H
#define RPC_LOCALDNS_H

#include <stdint.h>

#define LDNS_NAME_MAX  48          // bytes with the NUL
#define LDNS_MAX       40          // names in all

struct LdnsEntry {
    char     name[LDNS_NAME_MAX];
    uint32_t ip;                   // host order: 100.64.0.1 is 0x64400001
};

// Replace everything `owner` registered with these `n` (0 removes them all). Names that
// are not a hostname (letters, digits, '-', '_' and '.' only; not empty), an address of
// 0, or one that another owner already holds are skipped. Returns how many were taken,
// or -1 for a bad argument or no memory (the owner's earlier names are then kept).
int ldns_replace(const void *owner, const LdnsEntry *e, unsigned n);
// The address for `host`, 0 when no package answers for it.
bool ldns_lookup(const char *host, uint32_t *ip);
// A package unloaded.
void ldns_drop_owner(const void *owner);
// How many names are held (for the tailnet status line and the tests).
unsigned ldns_count(void);

#endif
