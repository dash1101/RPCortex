// The package lifecycle: a resident app's commands go live on load and are
// swept when it unloads, and its image is freed. This exercises apps.cpp +
// command.cpp + the loader's app_unload together, with real malloc'd images so
// the free path actually runs.

#include "apps.h"
#include "command.h"
#include "loader.h"
#include "rpc_app.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

// app_load isn't called here, but loader.cpp references api_lookup, so it must
// resolve at link time.
uint32_t api_lookup(const char *) { return 0; }
uint32_t api_symbol_count(void) { return 0; }
int api_index_of(const char *) { return -1; }
uint32_t api_addr_at(uint32_t) { return 0; }

// apps.cpp now also contains apps_launch, which references the kernel/storage/api
// seams. This test exercises only the resident TABLE (store/unload), never
// apps_launch, so these stubs exist purely to satisfy the linker.
uint32_t heap_free(void)  { return 1000; }
uint32_t heap_total(void) { return 2000; }
uint32_t heap_compact_step(void) { return 0; }
bool storage_open_source(const char *, AppSource *, void **) { return false; }
void storage_close_source(void *) {}
bool pkg_load_one(const char *) { return false; }   // pkg.cpp; the demand path is board-tested
extern "C" void api_set_current_app(void *) {}

// The fault handler's half of the contained-fault report lives in fault.cpp,
// which is device-only. Nothing here faults, so there is never one to read.
extern "C" int fault_report_contained(void) { return 0; }

extern "C" uint32_t g_host_now_ms;     // host_task_stub.cpp

static int checks = 0, fails = 0;
static void ck(bool c, const char *m) { checks++; if (!c) { fails++; printf("  FAIL: %s\n", m); } }
static int noop(int, char **) { return 0; }

// Build a fake resident app with real allocations, so apps_unload -> app_unload
// -> free() operates on genuine heap blocks.
static LoadedApp make_app(const char *name) {
    LoadedApp a;
    memset(&a, 0, sizeof(a));
    // Shaped like a real load: one block split into a read-only half and a
    // writable one, and the raw pointers recorded separately because those are
    // what app_unload gives back. A fixture that only filled in the aligned
    // pointers would leak on every unload and prove nothing about the real
    // path — which is what it did until app_unload started freeing the raw
    // ones, and ASan said so immediately.
    a.image_raw   = malloc(64);
    a.veneers_raw = malloc(16);
    a.image       = a.image_raw;
    a.veneers     = a.veneers_raw;
    a.image_size  = 64;
    a.text_size   = 32;
    a.data        = (char *)a.image + 32;
    a.data_size   = 32;
    a.veneer_size = 16;
    a.bytes_allocated = 80;
    strncpy(a.header.name, name, sizeof(a.header.name) - 1);
    return a;
}

// The argument vector a sandboxed package is given.
//
// argv points into the SHELL's memory, which a sandboxed package cannot read at
// all — so it is rebuilt inside the package's own stack before it runs. This
// checks the rebuilt copy says the same thing and lands entirely inside the
// block, because the two ways to get it wrong are a package acting on truncated
// arguments and a package writing over the stack it is about to use.
extern char **marshal_argv_for_test(void *base, uint32_t *top, int argc, char **argv);

static void check_argv(void) {
    static uint8_t stack[3072];
    char a0[] = "calc", a1[] = "2", a2[] = "^", a3[] = "3";
    char *argv[] = { a0, a1, a2, a3 };

    // Filled with something that is not zero, so the terminator has to be
    // WRITTEN rather than merely inherited from a blank page.
    memset(stack, 0xAA, sizeof(stack));
    uint32_t top = sizeof(stack);
    char **out = marshal_argv_for_test(stack, &top, 4, argv);
    ck(out != nullptr, "an ordinary argument vector is copied");
    if (out) {
        ck(strcmp(out[0], "calc") == 0 && strcmp(out[3], "3") == 0,
           "and says the same thing");
        ck(out[4] == nullptr, "with the vector terminated");
        // Everything must be INSIDE the package's stack. A copy that reached
        // outside it would be memory the package still cannot read, which is
        // the bug this exists to fix.
        bool inside = (uint8_t *)out >= stack && (uint8_t *)out < stack + sizeof(stack);
        for (int i = 0; i < 4; i++)
            if ((uint8_t *)out[i] < stack || (uint8_t *)out[i] >= stack + sizeof(stack))
                inside = false;
        ck(inside, "and every part of it is inside the package's own stack");
        // The stack top must move BELOW the copy, or the first push overwrites
        // the arguments the package is about to read.
        ck(top <= (uint32_t)((uint8_t *)out - stack),
           "and the stack now starts below it, not on top of it");
        ck((top & 7u) == 0, "eight-byte aligned, as a stack pointer must be");
    }

    // Arguments too big to fit are refused rather than truncated: a package
    // acting on half of what it was given is worse than one that did not run.
    static char big[4096];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = 0;
    char *huge[] = { a0, big };
    top = sizeof(stack);
    ck(marshal_argv_for_test(stack, &top, 2, huge) == nullptr,
       "arguments that do not fit are refused, not cut short");
    ck(top == sizeof(stack), "and a refusal does not move the stack top");

    top = sizeof(stack);
    ck(marshal_argv_for_test(stack, &top, 0, nullptr) != nullptr,
       "no arguments at all is still a valid vector");
}

// A package's header can ask for a larger sandbox heap (RPC_APP_HEAP_KB). The
// request is read from bits 8-15 of its flags, in kilobytes, and nothing else in
// the flags may move it: the on-demand bit beside it is a different question.
uint32_t apps_arena_request(uint32_t flags);
static void check_heap_request(void) {
    ck(apps_arena_request(0) == 0, "no request: the default arena");
    ck(apps_arena_request(RPC_APP_F_ON_DEMAND) == 0, "the on-demand bit is not a heap request");
    ck(apps_arena_request(RPC_APP_HEAP_KB(72)) == 72u * 1024u, "72 KB asked for is 72 KB");
    ck(apps_arena_request(RPC_APP_F_ON_DEMAND | RPC_APP_HEAP_KB(255)) == 255u * 1024u,
       "the largest request, beside another flag");
    ck(apps_arena_request(RPC_APP_HEAP_KB(256)) == 0, "a request too large to encode is no request");
}

int main(void) {
    loader_set_allocator(malloc, free);
    check_heap_request();

    LoadedApp a = make_app("greet");
    void *owner = a.image;

    // The package's command, tagged with its image as owner (what api.cpp does).
    Command c{"greet", "hi", noop, owner};
    ck(cmd_register(&c), "the package registers a command");
    ck(cmd_find("greet") != nullptr, "and it is live");

    ck(apps_store(&a) != nullptr, "the app becomes resident");
    LoadedApp dup = make_app("greet");
    ck(apps_store(&dup) == nullptr, "a second package of the same name is refused");
    free(dup.image); free(dup.veneers);   // the refused one is ours to clean up

    // Unload: the command must vanish and the image must be freed.
    ck(apps_unload("greet"), "the package unloads");
    ck(cmd_find("greet") == nullptr,
       "its command is swept — no dangling pointer into freed code");
    ck(!apps_unload("greet"), "unloading it again reports not-loaded");

    // A built-in (owner nullptr) registered alongside must survive a package
    // unload — cmd_remove_owner(nullptr behaviour) must never touch built-ins.
    Command bi{"help", "builtin", noop, nullptr};
    cmd_register(&bi);
    LoadedApp b = make_app("pkg2");
    Command c2{"p2cmd", "x", noop, b.image};
    cmd_register(&c2);
    apps_store(&b);
    ck(apps_unload("pkg2"), "second package unloads");
    ck(cmd_find("help") != nullptr, "the built-in survived the package unload");
    ck(cmd_find("p2cmd") == nullptr, "but the package command is gone");

    // --- nothing frees a package somebody is using ----------------------------
    //
    // The new default unloads idle packages from three places: the end of a
    // command, the quiet-time sweep and the make-room step. Each must refuse
    // while a command holds the package, or the code is freed under it.
    {
        // No commands: it is only loaded for a task, and goes once unused.
        LoadedApp u = make_app("worker");
        ck(apps_store(&u) != nullptr, "a package with no commands is stored");
        char nm[24] = "";
        ck(apps_use_begin(u.image, nm, sizeof(nm)) && !strcmp(nm, "worker"),
           "a command takes a use of it");
        ck(apps_in_use("worker"), "and it is in use");
        ck(!apps_unload("worker"), "unload refuses while it is used");
        ck(apps_evict_one() == 0, "making room refuses while it is used");
        g_host_now_ms = 100000;
        apps_housekeep();
        ck(apps_resident("worker"), "the quiet-time sweep leaves it while it is used");
        apps_use_end("worker");
        ck(apps_resident("worker"), "a package with no flag is not unloaded the moment the use ends");
        g_host_now_ms = 102000;
        apps_housekeep();
        ck(!apps_resident("worker"), "the sweep unloads it once nothing uses it");

        // Commands it could not have noted for loading again: never evicted,
        // or typing its command would find nothing.
        LoadedApp k = make_app("keeper");
        Command kc{"keepcmd", "k", noop, k.image};
        cmd_register(&kc);
        ck(apps_store(&k) != nullptr, "a package with a command is stored");
        ck(apps_evict_one() == 0, "one whose commands are not remembered is not evicted");
        g_host_now_ms = 200000;
        apps_housekeep();
        ck(apps_resident("keeper"), "nor swept");
        ck(apps_unload("keeper"), "unloading by hand still works");

        // RPC_APP_F_RESIDENT stays through everything but an explicit unload.
        LoadedApp r = make_app("stayer");
        r.header.flags = RPC_APP_F_RESIDENT;
        ck(apps_store(&r) != nullptr, "a resident package is stored");
        g_host_now_ms = 300000;
        apps_housekeep();
        ck(apps_evict_one() == 0 && apps_resident("stayer"), "RESIDENT is never swept or evicted");
        ck(apps_unload("stayer"), "but can be unloaded by hand");
        g_host_now_ms = 0;
    }

    // Fill the table to its cap and confirm the next store is refused rather
    // than overrunning.
    int stored = 0;
    for (int i = 0; i < 32; i++) {
        char nm[16]; snprintf(nm, sizeof(nm), "f%d", i);
        LoadedApp f = make_app(nm);
        if (apps_store(&f)) stored++;
        else { free(f.image); free(f.veneers); }
    }
    ck(stored <= 16, "the resident table is capped, not unbounded");
    ck(stored == 16, "and holds exactly its capacity");

    check_argv();

    printf("\n%d/%d passed\n", checks - fails, checks);
    return fails ? 1 : 0;
}
