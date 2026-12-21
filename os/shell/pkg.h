// The package manager — the C++ replacement for pkgmgr.py.
//
// A package is an .app (relocatable ELF that registers commands). Installing one
// copies it under /pkg and records name+version in an index; at boot every
// installed package is loaded so its commands are present, the way v1's
// programs.lp made a package's commands available at the shell. No ZIP, no
// interpreter extraction — a file and a manifest line.
#ifndef RPC_PKG_H
#define RPC_PKG_H

#include "rpc_app.h"

void pkg_init(void);              // ensure /pkg exists; call once at startup
void pkg_load_installed(void);    // load every installed package (boot)
// Install from a file. `quiet` suppresses the success line, for the first-boot
// path that installs the built-in packages before anyone is watching.
// Install a package from a file already on the device.
//
// `consume` means the caller is handing this file over and will not want it
// afterwards, so it can be RENAMED into place rather than copied. That is not a
// tidiness point: a copy needs the package's size in free blocks a SECOND time,
// so installing a 77 KB package needed 154 KB free — and the download only
// reserves eight. On a small filesystem that is how a device ends up full,
// with the install failing at the last step for want of room it never asked
// for. A rename inside one directory costs no blocks at all.
//
// False for a path the user named: `pkg install /home/me/thing.app` must leave
// their file where they put it.
bool pkg_install_file(const char *file, bool quiet, bool consume = false);
// Whether the last pkg_install_file was refused only for want of memory in one piece.
bool pkg_install_failed_for_memory(void);
// Installs that wait for the next start (pkg.cpp): a verified download moved aside,
// dropped by `pkg remove`, listed by `pkg list`, installed by pkg_at_boot_run.
bool pkg_at_boot_queue(const char *file, const char *name, const char *ver);
void pkg_at_boot_drop(const char *name);
void pkg_at_boot_list(void);
void pkg_at_boot_run(void);
// pkg_fetch_install's answer when the package was kept for the next start.
enum { PKG_FETCH_AT_BOOT = 3 };

// The installed version of `name`, or false when it is not installed. Used by
// `pkg info` and `pkg upgrade` to compare against what the repo offers.
bool pkg_installed_version(const char *name, char *out, unsigned cap);

void pkg_register(void);          // register the `pkg` command

// For `driver` (driver.cpp): every installed package, by name and version; the
// header of one (its flags say whether it is a driver, and of what class); and
// removing one, as `pkg remove` does.
typedef void (*PkgEachFn)(void *ctx, const char *name, const char *version);
void pkg_each_installed(PkgEachFn cb, void *ctx);
bool pkg_peek_header(const char *name, RpcAppHeader *out);
bool pkg_uninstall(const char *name);

// For `pkg upgrade` moving a board to a package that replaces another
// (pkg_replace_order, pkgslot.h): whether the flash slot holds `name`, and the
// install that takes the old package out first. `file` is a verified download.
// The old package's services are stood aside, it is removed (which frees the
// slot and its command names), `file` is installed, and the services are started
// again: a service line naming the old command runs through the new package's
// alias. False when the old one could not be stopped or removed (then nothing
// changed and the services are back), or when the install itself failed
// (pkg_install_failed_for_memory says whether that was memory alone).
bool pkg_holds_slot(const char *name);
bool pkg_install_in_place_of(const char *file, const char *old, bool quiet);

#endif  // RPC_PKG_H
