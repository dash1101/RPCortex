// The names a package answers for (MagicDNS): exact case-insensitive match, a trailing
// dot ignored, a list replaced whole, owners that take their names with them, and the
// refusals.
#include "localdns.h"

#include <stdio.h>
#include <string.h>

static int checks = 0, fails = 0;
static void ck(bool c, const char *what) {
    checks++;
    if (!c) { printf("    FAIL %s\n", what); fails++; }
}

static int A, B;
static const void *oa = &A, *ob = &B;

static LdnsEntry ent(const char *n, uint32_t ip) {
    LdnsEntry e;
    memset(&e, 0, sizeof e);
    snprintf(e.name, sizeof e.name, "%s", n);
    e.ip = ip;
    return e;
}

int main(void) {
    printf("  localdns\n");
    uint32_t ip = 0;

    ck(!ldns_lookup("pi", &ip) && ldns_count() == 0, "nothing registered answers nothing");

    LdnsEntry l1[] = {ent("pi", 0x64400001), ent("pi.tail1234.ts.net", 0x64400001),
                      ent("Laptop", 0x64400002), ent("laptop.tail1234.ts.net", 0x64400002)};
    ck(ldns_replace(oa, l1, 4) == 4, "four names taken");
    ck(ldns_lookup("pi", &ip) && ip == 0x64400001, "the short name");
    ck(ldns_lookup("pi.tail1234.ts.net", &ip) && ip == 0x64400001, "the full name");
    ck(ldns_lookup("PI.Tail1234.TS.net", &ip) && ip == 0x64400001, "case does not matter");
    ck(ldns_lookup("laptop", &ip) && ip == 0x64400002, "a name registered in capitals is found in lower case");
    ck(ldns_lookup("pi.tail1234.ts.net.", &ip) && ip == 0x64400001, "a trailing dot on the question");
    ck(!ldns_lookup("p", &ip) && !ldns_lookup("pi.tail1234", &ip) && !ldns_lookup("xpi", &ip) && !ldns_lookup("pi2", &ip),
       "a prefix is not a match");
    ck(!ldns_lookup("", &ip) && !ldns_lookup(nullptr, &ip), "an empty or null question");

    // A new list replaces the old one whole: a peer that left is gone.
    LdnsEntry l2[] = {ent("pi", 0x64400009)};
    ck(ldns_replace(oa, l2, 1) == 1, "replaced");
    ck(ldns_lookup("pi", &ip) && ip == 0x64400009, "the new address");
    ck(!ldns_lookup("laptop", &ip) && ldns_count() == 1, "the others went");

    // Another owner cannot take a name that is held; it gets the rest.
    LdnsEntry l3[] = {ent("pi", 0x0a000001), ent("nas", 0x0a000002)};
    ck(ldns_replace(ob, l3, 2) == 1, "one of two taken: the first owner keeps 'pi'");
    ck(ldns_lookup("pi", &ip) && ip == 0x64400009 && ldns_lookup("nas", &ip) && ip == 0x0a000002, "who holds what");

    // Refusals: a bad name, a zero address, a duplicate inside one list.
    LdnsEntry bad[] = {ent("", 1), ent("has space", 1), ent(".lead", 1), ent("a/b", 1), ent("zero", 0),
                       ent("ok", 5), ent("OK", 6)};
    ck(ldns_replace(ob, bad, 7) == 1, "only 'ok' (once) is taken from a list of bad ones");
    ck(ldns_lookup("ok", &ip) && ip == 5, "the first of a duplicate wins");
    ck(!ldns_lookup("nas", &ip), "and the replacement dropped 'nas'");
    LdnsEntry longn;
    memset(&longn, 'a', sizeof longn.name);                    // no NUL: not a string
    longn.ip = 1;
    ck(ldns_replace(ob, &longn, 1) == 0 && !ldns_lookup("ok", &ip), "an unterminated name is refused (and the list was replaced by nothing)");

    // Bounds.
    ck(ldns_replace(nullptr, l1, 1) == -1 && ldns_replace(oa, nullptr, 1) == -1 && ldns_replace(oa, l1, LDNS_MAX + 1) == -1,
       "a null owner, a null list or too many");
    ck(ldns_lookup("pi", &ip), "a refused call left the owner's names alone");
    LdnsEntry many[LDNS_MAX];
    for (unsigned i = 0; i < LDNS_MAX; i++) { char n[16]; snprintf(n, sizeof n, "h%u", i); many[i] = ent(n, 100 + i); }
    ck(ldns_replace(oa, many, LDNS_MAX) == (int)LDNS_MAX && ldns_count() == LDNS_MAX, "the table fills");
    LdnsEntry extra[] = {ent("one-more", 7)};
    ck(ldns_replace(ob, extra, 1) == 0 && !ldns_lookup("one-more", &ip), "a full table takes no more");

    // Owners leave.
    ldns_drop_owner(oa);
    ck(ldns_count() == 0 && !ldns_lookup("h0", &ip), "an unloaded package's names go");
    ck(ldns_replace(oa, nullptr, 0) == 0, "clearing an empty owner is fine");

    printf("    %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
