// What `driver use` stores and the boot runs (shell/driver.cpp): Driver.<Class> in
// the registry holds a package name and its key=value words, and the line run at
// boot is put together from them only when they pass these checks. So a value
// written into the registry by hand can never add a ';', a '|', a '>' or a second
// command to that line. Pure, and host-tested (os/host/drvcfg_test.cpp).
#ifndef RPC_DRVCFG_H
#define RPC_DRVCFG_H

#include <stddef.h>

#define DRVCFG_WORD_MAX 23     // a word's length; a package name fits (24 with the NUL)
#define DRVCFG_OPTS_MAX 6      // key=value words after the name

// A package name: letters, digits, '_', '-', '.'.
bool drvcfg_name_ok(const char *w);
// Space-separated key=value words, at most DRVCFG_OPTS_MAX, each a name-like key, one
// '=', and a value that may also hold ',' and ':'. Empty is fine.
bool drvcfg_opts_ok(const char *opts);
// Split a stored value ("oled kind=sh1106 sda=4") into the name and its words. False
// when there is no name or it does not fit `cap`; `*opts` points into `value`.
bool drvcfg_split(const char *value, char *name, size_t cap, const char **opts);

#endif  // RPC_DRVCFG_H
