// What a package needs of the firmware, read from the repository index before a
// download: the oldest RPCortex it runs on ("minos"), the features it cannot do
// without ("needs") and the package API of its build ("abi").
//
// Also the promise that lets a repository start publishing those keys at all: an
// index written with them still reads, entry for entry, the same as before.
#include "pkgcompat.h"
#include "repoindex.h"

#include <stdio.h>
#include <string.h>

static int checks = 0, fails = 0;
static void ok(bool cond, const char *what) {
    checks++;
    if (!cond) { printf("    FAIL %s\n", what); fails++; }
}

static RepoEntry entry(const char *abi, const char *minos, const char *needs) {
    RepoEntry e{};
    snprintf(e.name, sizeof(e.name), "pkg");
    snprintf(e.ver, sizeof(e.ver), "1.0");
    snprintf(e.abi, sizeof(e.abi), "%s", abi);
    snprintf(e.minos, sizeof(e.minos), "%s", minos);
    snprintf(e.needs, sizeof(e.needs), "%s", needs);
    return e;
}

struct Got { int n; RepoEntry e[4]; };
static bool grab(void *ctx, const RepoEntry *e) {
    Got *g = (Got *)ctx;
    if (g->n < 4) g->e[g->n] = *e;
    g->n++;
    return true;
}

int main(void) {
    const PkgHost here = { "2.0.1123", 1, 37, "wifi bluetooth btclassic btaudio ssh tunnel sd peripherals tabs" };
    const PkgHost bare = { "2.0.1123", 1, 37, "sd" };
    char what[48];

    // --- minos ---
    {
        RepoEntry e = entry("1.37", "", "");
        ok(pkgcompat_check(&e, true, &here, what, sizeof(what)) == PKGCOMPAT_OK, "no requirements: runs");
        e = entry("1.37", "2.0.1123", "");
        ok(pkgcompat_check(&e, true, &here, what, sizeof(what)) == PKGCOMPAT_OK, "minos equal to this build: runs");
        e = entry("1.37", "2.0.1000", "");
        ok(pkgcompat_check(&e, true, &here, what, sizeof(what)) == PKGCOMPAT_OK, "minos older: runs");
        e = entry("1.37", "2.0.1130", "");
        ok(pkgcompat_check(&e, true, &here, what, sizeof(what)) == PKGCOMPAT_NEEDS_OS &&
           !strcmp(what, "2.0.1130"), "minos newer: refused, and names the version");
        e = entry("1.37", "2.1", "");
        ok(pkgcompat_check(&e, true, &here, what, sizeof(what)) == PKGCOMPAT_NEEDS_OS, "minos 2.1 on 2.0.x: refused");
        e = entry("1.37", "2.0", "");
        ok(pkgcompat_check(&e, true, &here, what, sizeof(what)) == PKGCOMPAT_OK, "minos 2.0 on 2.0.1123: runs");
    }

    // --- abi ---
    {
        RepoEntry e = entry("1.31", "", "");
        ok(pkgcompat_check(&e, true, &here, what, sizeof(what)) == PKGCOMPAT_OK, "older minor: runs");
        e = entry("1.38", "", "");
        ok(pkgcompat_check(&e, true, &here, what, sizeof(what)) == PKGCOMPAT_NEEDS_API &&
           !strcmp(what, "1.38"), "newer minor: refused, and names it");
        e = entry("2.0", "", "");
        ok(pkgcompat_check(&e, true, &here, what, sizeof(what)) == PKGCOMPAT_NEEDS_API, "another major: refused");
        // The number describes the entry's own url; another build in `builds`
        // (an armv8m one, always 1.34 or later) is checked by the loader instead.
        e = entry("1.38", "", "");
        ok(pkgcompat_check(&e, false, &here, what, sizeof(what)) == PKGCOMPAT_OK, "abi ignored for another build");
        e = entry("rpc 1.0", "", "");
        ok(pkgcompat_check(&e, true, &here, what, sizeof(what)) == PKGCOMPAT_OK, "a WebAssembly entry's abi is not the loader's");
        int a, b;
        ok(pkgcompat_parse_abi("1.37", &a, &b) && a == 1 && b == 37, "parse 1.37");
        ok(!pkgcompat_parse_abi("1.", &a, &b) && !pkgcompat_parse_abi("1.3x", &a, &b) &&
           !pkgcompat_parse_abi("", &a, &b) && !pkgcompat_parse_abi(".3", &a, &b), "parse refuses malformed");
    }

    // --- needs ---
    {
        RepoEntry e = entry("1.37", "", "tunnel");
        ok(pkgcompat_check(&e, true, &here, what, sizeof(what)) == PKGCOMPAT_OK, "needs a feature the image has");
        ok(pkgcompat_check(&e, true, &bare, what, sizeof(what)) == PKGCOMPAT_NEEDS_FEATURE &&
           !strcmp(what, "tunnel"), "needs a feature the image lacks: names it");
        e = entry("1.37", "", "sd,tabs");
        ok(pkgcompat_check(&e, true, &bare, what, sizeof(what)) == PKGCOMPAT_NEEDS_FEATURE &&
           !strcmp(what, "tabs"), "the first missing of several");
        e = entry("1.37", "", "tab");
        ok(pkgcompat_check(&e, true, &here, what, sizeof(what)) == PKGCOMPAT_NEEDS_FEATURE,
           "a prefix of a feature is not the feature");
        const PkgHost commas = { "2.0.1123", 1, 37, "sd,tabs" };
        e = entry("1.37", "", "tabs");
        ok(pkgcompat_check(&e, true, &commas, what, sizeof(what)) == PKGCOMPAT_OK, "a comma-separated feature list");
        // The OS version is checked first: updating the firmware is the one fix
        // that may bring the feature too.
        e = entry("1.37", "2.0.1130", "tunnel");
        ok(pkgcompat_check(&e, true, &bare, what, sizeof(what)) == PKGCOMPAT_NEEDS_OS, "minos reported before needs");
    }

    // --- the index: new keys read, and change nothing else ---
    {
        const char *idx =
            "{\"name\":\"R\",\"format\":3,\"packages\":[\n"
            "{\"name\":\"a\",\"ver\":\"1.0\",\"url\":\"https://x/a.app\",\"sha256\":\""
            "0000000000000000000000000000000000000000000000000000000000000000\",\"abi\":\"1.37\","
            "\"minos\":\"2.0.1130\",\"needs\":\"tunnel,tabs\",\"size\":10,"
            "\"builds\":\"armv8m:1111111111111111111111111111111111111111111111111111111111111111:12\"},\n"
            // a key no firmware knows yet, with a long value, and one that is not a string
            "{\"name\":\"b\",\"ver\":\"2.0\",\"url\":\"https://x/b.app\",\"later\":\""
            "a value much longer than any field this firmware has room for, which must be skipped whole\","
            "\"count\":12345,\"abi\":\"1.31\"},\n"
            // a requirement too long to hold cannot be honoured: not offered
            "{\"name\":\"c\",\"ver\":\"1.0\",\"url\":\"https://x/c.app\",\"needs\":\""
            "tunnel,tabs,bluetooth,btclassic,btaudio,drivers,peripherals\"}\n"
            "]}";
        Got g{};
        repo_walk(idx, (uint32_t)strlen(idx), grab, &g);
        ok(g.n == 2, "two entries offered, the overlong needs one not");
        ok(!strcmp(g.e[0].minos, "2.0.1130") && !strcmp(g.e[0].needs, "tunnel,tabs"), "minos and needs read");
        ok(!strcmp(g.e[0].ver, "1.0") && g.e[0].size == 10 && !strncmp(g.e[0].builds, "armv8m:", 7) &&
           !strcmp(g.e[0].abi, "1.37"), "the other fields unchanged beside them");
        ok(!strcmp(g.e[1].name, "b") && !strcmp(g.e[1].ver, "2.0") && !strcmp(g.e[1].abi, "1.31") &&
           !g.e[1].minos[0] && !g.e[1].needs[0], "an unknown key and value skipped, the entry intact");
        ok(repo_index_format(idx, (unsigned long)strlen(idx)) == 3, "format read");
        const char *late = "{\"packages\":[{\"name\":\"x\",\"format\":9}],\"format\":4}";
        ok(repo_index_format(late, (unsigned long)strlen(late)) == 0, "format only before the package list");
        const char *none = "{\"name\":\"R\",\"packages\":[]}";
        ok(repo_index_format(none, (unsigned long)strlen(none)) == 0, "no format: 0");
    }

    printf("  %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
