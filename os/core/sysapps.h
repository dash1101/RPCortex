// System packages: commands that are part of the OS and live in packages.
//
// A firmware slot has a fixed size, and every built-in command costs some of it
// whether or not anybody runs it. A system package is a built-in command moved
// out of the slot into an ordinary package (os/apps/<name>) that is part of the
// OS: built with the firmware, published with each release under that release's
// build number, installed and refreshed with the firmware, and loaded only while
// its command runs. It costs filesystem instead of slot, and RAM only while it
// runs. PACKAGES.md, "System packages", has the whole design.
//
// THIS TABLE IS WHAT THE FIRMWARE KNOWS ABOUT THEM, with no package installed:
//
//   * that the command exists, so typing it, `help` and `which` work before the
//     package has ever been loaded (the firmware notes its commands at boot from
//     here, rather than loading each package to ask);
//   * who may run it. A package has no say in its own level (shell.cpp), so a
//     command that needed admin or sudo as a built-in keeps needing it because
//     the firmware says so here, by name, whoever registers it;
//   * what to say when it is missing: which package, and how to get it back.
//
// os/host/sysapps_test.cpp checks the table against what each package actually
// registers, and against the help records.
#ifndef RPC_SYSAPPS_H
#define RPC_SYSAPPS_H

#include <stdint.h>
#include <stddef.h>

struct SysCmd {
    const char *cmd;      // the command
    const char *pkg;      // the system package that registers it
    const char *help;     // its one-line help, as the package registers it
    uint8_t     level;    // core/perms.h: LEVEL_USER, LEVEL_ADMIN, LEVEL_SYSTEM
    uint8_t     forms;    // core/perms.h: a FORMS_* rule, or FORMS_NONE
};

// Every system command, and how many there are.
const SysCmd *sysapps_table(uint32_t *n);

// The entry for a command name; null when it is not a system command.
const SysCmd *sysapps_cmd(const char *cmd);

// Whether `pkg` is a system package (the name a package registers itself with).
bool sysapps_is_pkg(const char *pkg);

// The distinct system packages, in table order: i from 0 until it returns null.
const char *sysapps_pkg_at(uint32_t i);

// The packages someone removed on purpose are kept in one registry value,
// "Sys.Removed", as a comma-separated list. A removed system package stays
// removed across firmware updates until it is added back (`features add`,
// `update system <name>`, or installing it by hand).
bool sysapps_list_has(const char *list, const char *name);
// Add or take out `name`; the result goes to `out` (at most cap - 1 characters).
// False when it would not fit.
bool sysapps_list_set(const char *list, const char *name, bool present, char *out, size_t cap);

// What to do with one published system package.
enum SysAction {
    SYS_CURRENT,    // the installed copy is this build's: nothing to do
    SYS_INSTALL,    // missing, or from another build: install the published one
    SYS_REMOVED,    // removed on purpose and not asked for by name: left alone
};
// `installed` is the installed version, or null when it is not installed;
// `published` the version the release lists; `removed` whether it is on the
// removed list; `named` whether this run asked for it by name (which adds a
// removed package back).
SysAction sysapps_decide(const char *installed, const char *published, bool removed, bool named);

// Where a build's system packages are listed. The release's list (MANIFEST_URL)
// names the directory; the build's own list beside it is
//
//     <dir of manifest>/sys/<buildver>/<target>.json  (and .json.sig)
//
// one per build and processor, because a board needs the packages of the build
// it RUNS, which is not always the newest release: latest.json and the board's
// images list describe only the newest. False when it does not fit or the
// manifest URL has no directory.
bool sysapps_list_url(const char *manifest_url, const char *buildver, const char *target,
                      char *out, size_t cap);

#endif  // RPC_SYSAPPS_H
