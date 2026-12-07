// help — the front door.
//
//   help                  the topics, a few key commands each, on one screen
//   help <topic>          that topic's commands, with their one-line help
//   help <command>        usage, what it does, examples, who may run it, related
//   help <word>           anything else is a search: `help paging` finds swap
//   help -s <word>        search on purpose; `apropos <word>` is the same
//   help -a | help all    every command, by topic, then the other names
//
// WHERE THE TEXT LIVES. The one-line description is the command's own help line
// (Command.help, given where it registers), so there is one copy of it and a
// package's commands have one too. What a line has no room for is in kDb below:
// which topic, the words someone might search with instead of its name, its
// forms, a sentence or two, examples and related commands. kDb is one const
// string, so it sits in flash with no pointer per record and nothing in RAM; a
// lookup walks it, which for about 120 records is nothing next to printing the
// answer. Commands whose usage used to be printed by their own code (wifi, pkg,
// update...) print it from here with help_usage, so the two cannot drift.
//
// Pages are drawn from the live registry, not from kDb: a command this image
// does not have is not listed, and a package's commands appear under apps. A
// built-in with no record shows up under apps rather than vanishing, and
// os/host/help_test.cpp fails the build on one.
//
// RPC_HELP_DETAIL (os/CMakeLists.txt) keeps the longer descriptions, the
// examples and the related commands. It is off on the RP2040 images, whose
// firmware slots have the least room: those get the overview, the topics,
// search, typo correction, each command's forms and who may run it.

#include "help.h"
#include "command.h"
#include "out.h"
#include "perms.h"
#include "sandbox.h"

#include <stdio.h>
#include <string.h>

#ifndef RPC_HELP_DETAIL
#define RPC_HELP_DETAIL 1
#endif

// apps.cpp: the commands of installed packages, noted while they are not loaded.
bool apps_demand_at(uint32_t i, const char **cmd, const char **help, const char **pkg);

#define HW 80          // what every line must fit: an 80-column terminal

// --- topics ------------------------------------------------------------------

struct Topic {
    char        id;        // the letter a record in kDb names
    const char *key;       // what you type after `help`
    const char *title;
    const char *also;      // other words that reach it, v1's category names included
    const char *keys;      // the few commands the overview shows
    const char *note;      // printed under the topic's list; tabs make it a table
};

static const Topic kTopics[] = {
    {'f', "files", "Files and text", "file filesystem folder folders dirs text",
     "ls cd cat edit cp mv rm mkdir find grep tree df download",
     nullptr},
    {'m', "memory", "Memory", "ram mem heap",
     "meminfo swap freeup",
     "Memory can be free and still too broken up for one big piece: 'meminfo -v' "
     "shows the largest block. 'swap' lends packages more than the RAM holds."},
    {'s', "system", "System", "sys board clock",
     "sysinfo ver uptime date settings update reboot power tips",
     nullptr},
    {'t', "tasks", "Tasks and automation", "jobs automation schedule processes",
     "ps kill bg watch startup task service script",
     "Tasks are cooperative: a kill lands at the task's next yield point, never "
     "part-way through a write."},
    {'n', "network", "Network and web", "web internet online wireless networking",
     "wifi net ping nslookup ntp ssh wget curl lanscan network",
     "An SSID with spaces needs no quotes: wifi connect my home network"},
    {'p', "packages", "Packages", "package pkgs software install",
     "pkg apps run unload stock",
     "Packages come from the repository: 'pkg search', then 'sudo pkg install <name>'."},
    {'u', "users", "Users and security", "user accounts account security login",
     "whoami users mkacct passwd sudo logout autonomy",
     "sudo runs one command that changes the system, with your password. "
     "'sudo -l' lists what needs it."},
    {'d', "devices", "Devices and hardware", "hardware device peripherals usb gpio",
     "sd bt btaudio hid nfc subghz lora ibutton",
     nullptr},
    {'r', "recovery", "Diagnostics and recovery", "diagnostics debug repair rescue troubleshoot",
     "diag logdump fscheck safeboot regreset factoryreset",
     "In this order: safeboot, fscheck and 'update rollback' cost nothing, regreset "
     "costs your settings, factoryreset costs everything. If none of them reaches a "
     "prompt, hold BOOTSEL and flash the firmware again."},
    {'h', "shell", "The shell", "misc syntax pipes terminal console",
     "help alias history clear which echo",
     "a ; b\tb after a\na && b\tb if a worked\na || b\tb if a failed\na | b\ta's output into b\n"
     "a > f\tinto a file (>> adds to it)\n\"two words\"\tone argument"},
    {'a', "apps", "Apps", "fun games app programs wasm webassembly",
     "fetch",
     nullptr},
};
#define N_TOPICS (sizeof(kTopics) / sizeof(kTopics[0]))

// --- the records ---------------------------------------------------------------
//
// H(name, topic, words, usage, about, examples, see)
//
//   topic     one of the letters above
//   words     what someone might search with instead of the name: synonyms,
//             other systems' names for it. Lowercase, space-separated, and not
//             the words its help line or its other names already have.
//   usage     one form per line ('\n'); a tab separates a form from what it does
//   about     a sentence or two, only where the help line is not enough
//   examples  as usage
//   see       related commands, space-separated; ones this image lacks are skipped
//
// The last three are compiled in only with RPC_HELP_DETAIL.
//
// A record for a command this image does not have costs only its bytes: nothing
// lists it. `tabs` and `iostat` have theirs before their commands land.
#define F_ "\x1f"
#define R_ "\x1e"
#if RPC_HELP_DETAIL
#define DT(x) x
#else
#define DT(x) ""
#endif
#define H(name, topic, words, usage, about, eg, see) \
    name F_ topic F_ words F_ usage F_ DT(about) F_ DT(eg) F_ DT(see) R_

enum { F_NAME, F_TOPIC, F_WORDS, F_USAGE, F_ABOUT, F_EG, F_SEE };

static const char kDb[] =
// files
H("ls", "f", "folder files contents", "ls [path]", "", "", "tree du cd")
H("cd", "f", "folder go", "cd [path]\twith no path, back to /", "", "", "pwd ls")
H("pwd", "f", "where folder current", "", "", "", "cd")
H("cat", "f", "show type display contents",
  "cat <file> [file...]", "", "", "head tail edit hex")
H("mkdir", "f", "folder create new", "mkdir <dir>", "", "", "rm ls")
H("rm", "f", "erase unlink folder",
  "rm <path>...\tfiles, or an empty folder\nrm -r <dir>\ta folder and everything in it",
  "There is no undo and no bin.", "", "mv ls")
H("mv", "f", "rename", "mv <from> <to>", "", "", "cp rename")
H("cp", "f", "duplicate", "cp <from> <to>", "", "", "mv")
H("rename", "f", "name move", "rename <old> <new>", "", "", "mv")
H("touch", "f", "new", "touch <file>", "", "", "edit")
H("tree", "f", "list folders", "tree [path]", "", "", "ls du")
H("df", "f", "disk space free storage full flash", "", "", "", "du sd")
H("du", "f", "space disk usage folder", "du [path]", "", "", "df")
H("edit", "f", "editor nano vi vim write change modify",
  "edit <file>", "A full-screen editor. nano, vi and vim open the same one.", "", "cat touch")
H("nano", "f", "editor", "nano <file>", "", "", "edit")
H("vi", "f", "editor", "vi <file>", "", "", "edit")
H("vim", "f", "editor", "vim <file>", "", "", "edit")
H("grep", "f", "find text match string",
  "grep <pattern> <file>\nls | grep <pattern>\tfrom a pipe", "", "", "find wc")
H("wc", "f", "count", "wc [-l] [-w] [-c] <file>...", "", "", "grep")
H("head", "f", "start top", "head <file> [n]\tthe first n lines (10)", "", "", "tail cat")
H("tail", "f", "end bottom", "tail <file> [n]\tthe last n lines (10)", "", "", "head cat")
H("find", "f", "search locate where file", "find <name> [path]", "", "", "grep tree")
H("sort", "f", "order alphabetical", "sort <file>", "", "", "uniq")
H("uniq", "f", "duplicate unique", "uniq <file>", "", "", "sort")
H("hex", "f", "dump binary bytes", "hex <file> [n]\tthe first n bytes (256)", "", "", "cat")
H("basename", "f", "path", "basename <path>", "", "", "dirname")
H("dirname", "f", "folder", "dirname <path>", "", "", "basename")
H("put", "f", "upload send transfer",
  "put <name> <len> [sha256]",
  "How the computer tools send a file over the serial port: the bytes follow the "
  "command. From a computer, 'rpc put' does it for you.", "", "download")
H("download", "f", "transfer copy storage drag drop msc",
  "download [file...]",
  "Shows the board to the computer as a USB drive. What is in /usb goes out; "
  "what you drop on the drive comes in.", "", "put sd")
// memory
H("meminfo", "m", "heap memory used fragmentation",
  "meminfo [-v]\t-v: the largest free blocks",
  "Free RAM, and the largest single block. A big allocation needs that block, "
  "so memory can be free and still too broken up to use.",
  "", "freeup swap apps")
H("swap", "m", "paging page pages paged virtual vm swapfile more extend",
  "swap [status]\twhere it is, its size, how much is in use\n"
  "swap test [KB]\twrite a block through it and read it back\n"
  "sudo swap on [path] [KB]\tstart it: /swap and 256 KB unless given\n"
  "sudo swap off\tstop it",
  "Paging for packages: what does not fit in RAM is kept in a swap file, on the "
  "flash or on a microSD card, and brought back as it is used. Off until you turn "
  "it on; then it starts again at every boot. A card is the better home for one "
  "that is written a lot. A card file is made once on a computer, any size.",
  "sudo swap on\t256 KB in /swap, on the flash\n"
  "sudo swap on /sd/swap.bin 4096\t4 MB on a card\n"
  "swap\thow it is doing",
  "meminfo freeup sd")
H("freeup", "m", "garbage collect reclaim free release unload",
  "", "Gives back the memory kept for packages and unloads the ones nobody is "
  "using; they load again when used.", "", "meminfo apps")
H("memfrag", "m", "fragmentation",
  "memfrag <KB>\tbreak the free heap into holes of about KB\nmemfrag off\tput it back",
  "", "", "meminfo")
// system
H("sysinfo", "s", "info status about board hardware", "", "", "", "ver fetch features")
H("ver", "s", "release build", "", "", "", "sysinfo update features")
H("uptime", "s", "running", "", "", "", "date")
H("date", "s", "clock now today",
  "date\ndate set YYYY-MM-DD [HH:MM:SS]", "", "", "ntp")
H("env", "s", "config", "env [section]", "", "", "reg settings")
H("reg", "s", "registry config key value",
  "reg\tevery setting\nreg get <key>\nreg set <key> <value>", "", "", "env settings regreset")
H("settings", "s", "config configure options preferences setup", "", "", "", "env reg")
H("pulse", "s", "speed mhz overclock frequency",
  "pulse [status]\npulse set <MHz>\tuntil the next restart\npulse boot <MHz> | on | off\tat every boot",
  "", "", "power")
H("power", "s", "battery current draw idle governor dormant low",
  "power status\tclock, limits, last sleep\n"
  "power idle [on|off]\tidle cores sleep (on) or spin\n"
  "power governor [off|auto|on]\tlower the clock while quiet\n"
  "power sleep <ms>\tsleep, keeping memory and state\n"
  "power sleep pin <gpio> [high|low]\tuntil a pin changes\n"
  "power dormant <ms>\tdeeper; stops more clocks",
  "", "", "pulse")
H("reboot", "s", "reset", "", "", "", "sreboot safeboot bootloader")
H("sreboot", "s", "soft reset", "", "", "", "reboot")
H("bootloader", "s", "uf2 firmware",
  "", "Restarts as a USB drive that takes a .uf2 file, as holding BOOTSEL does.", "", "update")
H("update", "s", "upgrade os release new version rollback ota",
  "update check\tis there a newer release\n"
  "update install\tfetch, verify and apply it\n"
  "update install --force\treinstall the current version\n"
  "update install --unsigned\ttake a release list that is not signed\n"
  "update install --variant <name>\tanother image for this board\n"
  "update from-file <path> [--yes]\tapply an image already here\n"
  "update rollback\tgo back to the previous firmware\n"
  "update channel [stable|rolling|default]\tmilestones only, or every build",
  "", "update check\nsudo update install\nsudo update channel stable", "ver features")
H("features", "s", "variant build options",
  "features\twhat this image has\nfeatures available\tthe images a release offers this board",
  "", "", "update ver")
H("tips", "s", "advice recommend suggestions todo",
  "tips\ntips dismiss <id>\ntips reset", "", "", "")
// tasks
H("ps", "t", "processes top stalls hangs latency slow", "ps [-l]\t-l: where each was started from\nps -s [reset]\tthe longest a task held a core, and waited for one", "", "", "kill bg time")
H("kill", "t", "end terminate process", "kill <pid> [pid...]",
  "The task stops at its next yield point, where it is not part-way through "
  "a write. One that never yields cannot be stopped.", "", "ps")
H("bg", "t", "detach", "bg <command> [args...]", "", "", "ps kill service")
H("watch", "t", "repeat loop refresh monitor every", "watch [-n <secs>] <command>\tuntil Ctrl+C",
  "", "watch -n 5 meminfo", "task")
H("startup", "t", "autostart autorun init login",
  "startup [list]\nstartup add <command>\nstartup remove <n>\nstartup clear | run",
  "Commands run at every boot, in order.", "", "service task")
H("task", "t", "schedule cron periodic every interval",
  "task [list]\ntask add <secs> <command>\tevery secs seconds\n"
  "task remove <n> | clear\ntask start | stop | reload", "",
  "sudo task add 600 ntp sync", "startup service watch")
H("service", "t", "daemon server keep restart",
  "service [list | status]\nservice add <command>\nservice remove <n> | clear | start",
  "Long-running commands started at boot. One that stops is started again.", "", "startup bg")
H("script", "t", "batch file commands",
  "script <file.rps>",
  "Runs a file of shell commands, one per line. A path ending in .rps runs on its own too.",
  "", "run startup")
H("sleep", "t", "pause delay", "sleep <seconds>", "", "", "watch")
H("time", "t", "benchmark measure duration slow profile", "time <command>\ntime -v <command>\tand where the time went, step by step", "", "time -v calc 1+1", "ps")
// network
H("wifi", "n", "wlan internet connect network ssid hotspot",
  "wifi status\tconnection status\n"
  "wifi scan\tnearby networks\n"
  "wifi connect [-s] [ssid]\tjoin one; asks for the password\n"
  "wifi autoconnect [-s]\tthe strongest saved network\n"
  "wifi disconnect\tdrop the connection\n"
  "wifi list\tsaved networks\n"
  "wifi add <ssid>\tsave a network without joining\n"
  "wifi forget <ssid>\tremove a saved network\n"
  "wifi auto on|off\trejoin a saved network at boot\n"
  "wifi on | off\tpower the radio up or down\n"
  "wifi power [mode]\tpower saving: auto, off, balanced, save",
  "", "wifi scan\nwifi connect my home network", "net network radio")
H("net", "n", "wifi ip address dhcp static gateway netmask ethernet",
  "net status\twhat the connection looks like\n"
  "net dhcp\ttake the address from the network\n"
  "net static <ip> <mask> <gw>\tset it by hand\n"
  "net dns <server> [second]\twhich resolver to use\n"
  "net dns clear\tgo back to the network's own",
  "", "", "wifi ping nslookup")
H("network", "n", "wifi offline airplane disable block",
  "network [status]\nsudo network off\tWi-Fi, Bluetooth, SSH, the USB bridge\n"
  "sudo network on\tonly at the board's USB console", "", "", "radio wifi")
H("radio", "n", "offline rf wireless bluetooth",
  "radio [status]\nradio off\tlock every radio, across restarts\nradio on\trelease it", "", "", "network wifi bt")
H("ping", "n", "reach test latency icmp echo connectivity", "ping <host> [count]", "", "", "nslookup net")
H("nslookup", "n", "dns resolve lookup host", "nslookup <host>", "", "", "ping net")
H("ntp", "n", "time internet",
  "ntp [sync]\tset the clock\nntp show\tread the time, change nothing\n"
  "ntp server [host]\tshow or change it (pool.ntp.org)", "", "", "date")
H("lanscan", "n", "scan hosts discover lan",
  "lanscan [-p <port>] [-n]\tcheck another port than 22, or none", "", "", "ssh ping")
H("ssh", "n", "remote login secure shell server client key sshd",
  "ssh [-p <port>] [-T] user@host [command]\n"
  "ssh keygen | pubkey\tthis device's own key\n"
  "ssh server [status | fingerprint]\n"
  "sudo ssh server on | off | port <n> | rekey", "",
  "sudo ssh server on", "lanscan users")
H("wget", "n", "https fetch get web url", "wget <url> [file]", "", "", "curl runurl")
H("curl", "n", "http https web request api get post",
  "curl <url> [-v] [-s] [-I] [-o <file>]\n"
  "curl <url> -X <method> -d <data> -H 'Name: value'\n"
  "curl <url> --timeout <secs>", "", "", "wget")
H("runurl", "n", "remote install web",
  "runurl <url> [--keep] [-y]\t--keep the file; -y: do not ask", "", "", "wget script")
// packages
H("pkg", "p", "package uninstall app software repo upgrade add",
  "pkg update\trefresh the package list\n"
  "pkg search [text]\tlist or search available packages\n"
  "pkg info <name>\tdetails, and whether it verifies\n"
  "pkg install <name>\tinstall from the repository\n"
  "pkg install <path>\tinstall a file already here\n"
  "pkg upgrade\tupdate everything that has a newer version\n"
  "pkg remove <name>\tuninstall\n"
  "pkg list\twhat is installed\n"
  "pkg repo [add | remove]\twhich repositories to use\n"
  "pkg certs [install]\ttrusted roots for HTTPS\n"
  "stock\trestore a package built into the firmware",
  "", "pkg search\nsudo pkg install greet", "apps stock run")
H("apps", "p", "resident running memory", "apps [-v]\t-v: what each holds", "", "", "pkg unload freeup")
H("unload", "p", "free", "unload <package>", "", "", "apps")
H("run", "p", "execute launch start program",
  "run <app.app | script.rps> [arg]", "Loads and runs an app without installing it.", "", "pkg script")
H("stock", "p", "builtin reinstall default", "stock list\nstock <name>", "", "", "pkg")
H("pkgdisable", "p", "disable skip", "pkgdisable <name> | list", "", "", "pkgenable safeboot")
H("pkgenable", "p", "enable", "pkgenable <name>", "", "", "pkgdisable")
// users
H("whoami", "u", "account me name login", "", "", "", "users")
H("users", "u", "who", "", "", "", "mkacct whoami")
H("mkacct", "u", "add new user useradd adduser",
  "mkacct <name> [--admin] [--nopass]", "", "", "passwd usermod rmuser")
H("passwd", "u", "set", "passwd [user]", "", "", "usermod")
H("usermod", "u", "modify nopass",
  "usermod <user> passwd\nusermod <user> admin on|off\nusermod <user> nopass on|off", "", "", "mkacct passwd")
H("rmuser", "u", "delete user userdel", "rmuser <username>", "", "", "users")
H("logout", "u", "quit leave signout", "", "", "", "")
H("sudo", "u", "root admin privilege elevate superuser permission",
  "sudo <command>\tonce, with your password\nsudo -v | -k\task now | forget it\nsudo -l\twhat needs sudo",
  "Changing the system (packages, accounts, firmware, what starts at boot, "
  "anything in /os or /etc) needs sudo and your password. A pass lasts a few "
  "minutes.", "", "users")
H("autonomy", "u", "autologin kiosk boot",
  "autonomy [status]\nautonomy on [user]\tboot straight to a shell\nautonomy off\task for a login again",
  "", "", "users")
// devices
H("sd", "d", "sdcard storage mount fat",
  "sd status\tis there a card, and what is on it\n"
  "sd info\tpins, capacity, how the bus behaves\n"
  "sd pins [cs sck mosi miso]\tshow the SPI pins, or change them\n"
  "sd mount\tlook for a card now\n"
  "sd unmount\tlet go of it before pulling it out",
  "", "", "df swap")
H("bt", "d", "ble scan advertise pair",
  "bt status\nbt scan [le|classic] [secs]\nbt advertise name|raw|ping|stop ...\n"
  "bt link [on|off|list|revoke]\tthe link to RPC Studio", "", "", "btaudio radio")
H("btaudio", "d", "sound music wav headphones",
  "btaudio connect <address>\nbtaudio play <file.wav> | stop\n"
  "btaudio status | volume [0-100] | name [text]", "", "", "bt")
H("nfc", "d", "rfid card uid", "nfc status [<sda> <scl>]\nnfc read [<secs>] [<sda> <scl>]", "", "", "")
H("ibutton", "d", "1-wire onewire ds1990 dallas", "ibutton read [<gpio>] [<secs>]", "", "", "")
H("subghz", "d", "radio rf 433 315 868 915 remote ook",
  "subghz status | freq <mhz>\nsubghz rx [secs] | tx last | tx <timings|hex> | tx @<file>", "", "", "lora")
H("lora", "d", "radio long range mesh",
  "lora status\nlora config <mhz> <sf> <bw_khz> <cr>\nlora send <hex> | recv [secs]", "", "", "subghz")
H("hid", "d", "keystrokes type",
  "hid type <text>\nhid key <chord>\te.g. hid key GUI r\nhid status",
  "Keystrokes go to the computer's focused window, not this console.", "", "badusb usbmode")
H("badusb", "d", "ducky payload keyboard", "badusb <file>", "", "", "hid")
H("usbmode", "d", "mode console storage keyboard", "", "", "", "hid download")
H("link", "d", "protocol serial", "",
  "For RPC Studio and the computer tools; not for typing.", "", "")
// recovery
H("diag", "r", "crash diagnose debug status health", "", "", "", "logdump")
H("logdump", "r", "journal syslog errors",
  "logdump\tthe log, which survives a restart\nlogdump save <file>\nlogdump clear", "", "", "diag")
H("mpu", "r", "sandbox fault", "mpu [reset]", "", "", "")
H("compat", "r", "hardware capabilities support", "", "", "", "features")
H("inputstat", "r", "keys keyboard escape", "", "", "", "")
H("fscheck", "r", "fsck filesystem scan bad flash",
  "fscheck\tcheck and repair the OS layout\nfscheck --scan\tread every file, to find bad flash", "", "", "")
H("safeboot", "r", "safe mode recovery minimal",
  "safeboot\tno services, startup commands or packages\nsudo safeboot <command>\trun it with sudo at the next start",
  "", "", "pkgdisable fscheck")
H("regreset", "r", "reset settings defaults registry", "", "", "", "reg")
H("factoryreset", "r", "wipe format reset everything clean", "", "", "", "regreset")
H("failboot", "r", "bootloop", "", "", "", "safeboot")
// shell
H("help", "h", "manual commands docs",
  "help\tthe topics\nhelp <topic>\ta topic's commands\nhelp <command>\tone command in full\n"
  "help -s <word>\tsearch; apropos <word> too\nhelp -a\tevery command",
  "", "help paging\nhelp files", "")
H("alias", "h", "shortcut abbreviation", "alias\tlist them\nalias <name>=<command line>", "",
  "alias ll=ls -l", "unalias")
H("unalias", "h", "shortcut", "unalias <name>", "", "", "alias")
H("history", "h", "previous", "", "", "", "")
H("clear", "h", "cls", "", "", "", "")
H("which", "h", "type", "which <command>", "", "", "help")
H("echo", "h", "say text", "echo <text>", "", "", "")
// apps
H("fetch", "a", "screenfetch", "", "", "", "sysinfo")
// Work in progress elsewhere, so their pages are ready when the commands land.
H("tabs", "t", "multiplexer terminal screen tmux windows sessions",
  "tabs\tthen Ctrl+B ? lists the keys",
  "Several shells in this terminal (the console or an SSH login), each with its own "
  "screen, and a bar of tabs with the time, CPU, memory, free space and disk activity. "
  "Ctrl+B c opens a tab, Ctrl+B x closes one, Alt+1..9 or Ctrl+B n and p switch, "
  "Ctrl+B d leaves.", "", "ps")
H("iostat", "s", "io disk flash reads writes throughput busy activity",
  "iostat\tthe last second\niostat <secs>\tagain every secs, until Ctrl+C\n"
  "iostat -t [secs]\tand the totals since boot",
  "How busy the flash and the SD card were over the last second, and how much was "
  "read and written: the disk activity light. df says how full they are.", "iostat 1", "df")
;

#undef H
#undef DT
#undef F_
#undef R_

// --- reading kDb ---------------------------------------------------------------

struct Field { const char *p; unsigned n; };

static const char *rec_find(const char *name) {
    size_t n = strlen(name);
    for (const char *p = kDb; *p; ) {
        if (!strncmp(p, name, n) && p[n] == '\x1f') return p;
        p = strchr(p, '\x1e');
        if (!p) break;
        p++;
    }
    return nullptr;
}

static Field field(const char *rec, int i) {
    const char *p = rec;
    for (int k = 0; k < i; k++) { while (*p != '\x1f') p++; p++; }
    const char *e = p;
    while (*e != '\x1f' && *e != '\x1e') e++;
    return {p, (unsigned)(e - p)};
}

static char rec_topic(const char *rec) { return rec ? field(rec, F_TOPIC).p[0] : 'a'; }

static const Topic *topic_by_id(char id) {
    for (unsigned i = 0; i < N_TOPICS; i++) if (kTopics[i].id == id) return &kTopics[i];
    return &kTopics[N_TOPICS - 1];
}

// --- text matching ---------------------------------------------------------------

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

// Is `w` in p[0..n), ignoring case?
static bool has_ci(const char *p, unsigned n, const char *w) {
    unsigned wl = (unsigned)strlen(w);
    if (!wl || wl > n) return false;
    for (unsigned i = 0; i + wl <= n; i++) {
        unsigned j = 0;
        while (j < wl && lower(p[i + j]) == lower(w[j])) j++;
        if (j == wl) return true;
    }
    return false;
}

static bool alnum(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

// 2 when `w` is one of the words of p[0..n), 1 when one starts with it (three
// letters at least), 0 when neither. Anything but a letter or digit separates.
static int in_words(const char *p, unsigned n, const char *w) {
    unsigned wl = (unsigned)strlen(w);
    int best = 0;
    for (unsigned i = 0; i < n; ) {
        while (i < n && !alnum(p[i])) i++;
        unsigned s = i;
        while (i < n && alnum(p[i])) i++;
        unsigned l = i - s;
        if (!l || l < wl) continue;
        unsigned j = 0;
        while (j < wl && lower(p[s + j]) == lower(w[j])) j++;
        if (j < wl) continue;
        if (l == wl) return 2;
        if (wl >= 3) best = 1;
    }
    return best;
}

// Optimal string alignment distance, giving up past `max`: a swapped pair of
// letters (pign) is one edit, as a person typing makes it.
static int distance(const char *a, const char *b, int max) {
    int la = (int)strlen(a), lb = (int)strlen(b);
    if (la > 24 || lb > 24) return max + 1;
    if (la - lb > max || lb - la > max) return max + 1;
    int r0[25], r1[25], r2[25];
    int *pp = r0, *p = r1, *c = r2;
    for (int j = 0; j <= lb; j++) p[j] = j;
    for (int i = 1; i <= la; i++) {
        c[0] = i;
        int lo = c[0];
        for (int j = 1; j <= lb; j++) {
            int cost = lower(a[i - 1]) == lower(b[j - 1]) ? 0 : 1;
            int v = p[j] + 1;
            if (c[j - 1] + 1 < v) v = c[j - 1] + 1;
            if (p[j - 1] + cost < v) v = p[j - 1] + cost;
            if (i > 1 && j > 1 && lower(a[i - 1]) == lower(b[j - 2]) &&
                lower(a[i - 2]) == lower(b[j - 1]) && pp[j - 2] + 1 < v)
                v = pp[j - 2] + 1;
            c[j] = v;
            if (v < lo) lo = v;
        }
        if (lo > max) return max + 1;
        int *t = pp; pp = p; p = c; c = t;
    }
    return p[lb];
}

// --- what this image has -----------------------------------------------------------

static bool hidden(const Command *c) { return !c || !c->name || c->name[0] == '_'; }

// A package command noted while its package is not loaded.
static bool demand_find(const char *cmd, const char **help, const char **pkg) {
    const char *c, *h, *p;
    for (uint32_t i = 0; apps_demand_at(i, &c, &h, &p); i++) {
        if (strcmp(c, cmd)) continue;
        if (help) *help = h;
        if (pkg)  *pkg = p;
        return true;
    }
    return false;
}

static bool exists(const char *name) {
    const Command *c = cmd_resolve(name);
    return (c && !hidden(c)) || demand_find(name, nullptr, nullptr);
}

// Every package command once: the noted ones, then any loaded one not noted.
// `fn` gets the command, its help line, its package (nullptr if not known).
typedef void (*PkgCmdFn)(const char *cmd, const char *help, const char *pkg, void *ctx);
static void each_pkg_cmd(PkgCmdFn fn, void *ctx) {
    const char *c, *h, *p;
    for (uint32_t i = 0; apps_demand_at(i, &c, &h, &p); i++) fn(c, h, p, ctx);
    for (uint32_t i = 0; i < cmd_count(); i++) {
        const Command *k = cmd_at(i);
        if (hidden(k) || !k->owner || demand_find(k->name, nullptr, nullptr)) continue;
        fn(k->name, k->help, nullptr, ctx);
    }
}

// A built-in registered under a second name with the same function and help
// line (nano, vi and vim are edit): the first of them, or nullptr. Listed as
// another name for it rather than as a row of its own.
static const Command *twin_of(const Command *c) {
    for (uint32_t i = 0; i < cmd_count(); i++) {
        const Command *k = cmd_at(i);
        if (!k || k == c) return nullptr;
        if (!k->owner && k->fn == c->fn && k->help && c->help && !strcmp(k->help, c->help)) return k;
    }
    return nullptr;
}

static bool is_wasm_app(const char *cmd, const char *pkg) {
    return pkg && !strcmp(pkg, "wasm") && strcmp(cmd, "wasm");
}

// --- drawing ---------------------------------------------------------------------

// One listing row: name, its help line cut to fit, and an optional tag after.
static void row(const char *name, const char *help, const char *tag) {
    if (!help) help = "";
    if (!tag) tag = "";
    int nw = (int)strlen(name);
    if (nw < 12) nw = 12;
    int avail = HW - 3 - nw - (int)strlen(tag);
    if (avail < 8) avail = 8;
    if ((int)strlen(help) > avail)
        out_multi("  %s%-12s%s %.*s...%s%s%s", C_CYAN, name, C_RESET, avail - 3, help, C_GRAY, tag, C_RESET);
    else
        out_multi("  %s%-12s%s %s%s%s%s", C_CYAN, name, C_RESET, help, C_GRAY, tag, C_RESET);
}

// Words of p[0..n) filled to the width at `indent`; '\n' starts a new line.
static void wrap(const char *p, unsigned n, int indent) {
    char line[HW + 1];
    int len = 0;
    const int width = HW - 2;
    unsigned i = 0;
    while (i < n) {
        if (p[i] == '\n' || p[i] == ' ') {
            if (p[i] == '\n' && len) { line[len] = 0; out_multi("%s", line); len = 0; }
            i++;
            continue;
        }
        unsigned s = i;
        while (i < n && p[i] != ' ' && p[i] != '\n') i++;
        int wl = (int)(i - s);
        if (len && len + 1 + wl > width) { line[len] = 0; out_multi("%s", line); len = 0; }
        if (!len) { memset(line, ' ', (size_t)indent); len = indent; }
        else line[len++] = ' ';
        if (wl > HW - len) wl = HW - len;
        memcpy(line + len, p + s, (size_t)wl);
        len += wl;
    }
    if (len) { line[len] = 0; out_multi("%s", line); }
}

// Usage-shaped lines: "form<TAB>what it does", the second part lined up.
static void forms(Field f, bool gray) {
    unsigned col = 0;
    for (unsigned i = 0; i < f.n; i++) {
        unsigned s = i, tab = 0;
        while (i < f.n && f.p[i] != '\n') { if (f.p[i] == '\t' && !tab) tab = i; i++; }
        if (tab && tab - s > col) col = tab - s;
    }
    if (col > 34) col = 34;
    const char *g = gray ? C_GRAY : "", *r = gray ? C_RESET : "";
    for (unsigned i = 0; i < f.n; i++) {
        unsigned s = i, tab = 0;
        while (i < f.n && f.p[i] != '\n') { if (f.p[i] == '\t' && !tab) tab = i; i++; }
        int fl = (int)((tab ? tab : i) - s);
        if (!tab) { out_multi("  %.*s", fl, f.p + s); continue; }
        int dl = (int)(i - tab - 1);
        const char *d = f.p + tab + 1;
        if (fl > (int)col) {
            out_multi("  %.*s", fl, f.p + s);
            out_multi("  %*s  %s%.*s%s", (int)col, "", g, dl, d, r);
        } else {
            out_multi("  %-*.*s  %s%.*s%s", (int)col, fl, f.p + s, g, dl, d, r);
        }
    }
}

// The names in a space-separated list that this image has, joined by `sep`
// into `out` and cut with " ..." to fit `cap`. Returns how many were kept.
static int existing(const char *p, unsigned n, const char *sep, char *out, unsigned cap) {
    unsigned o = 0;
    int kept = 0;
    out[0] = 0;
    for (unsigned i = 0; i < n; ) {
        while (i < n && p[i] == ' ') i++;
        unsigned s = i;
        while (i < n && p[i] != ' ') i++;
        char w[24];
        unsigned l = i - s;
        if (!l || l >= sizeof(w)) continue;
        memcpy(w, p + s, l);
        w[l] = 0;
        if (!exists(w)) continue;
        unsigned need = (o ? (unsigned)strlen(sep) : 0) + l;
        if (o + need + 4 >= cap) { strcpy(out + o, " ..."); return kept; }
        o += (unsigned)snprintf(out + o, cap - o, "%s%s", o ? sep : "", w);
        kept++;
    }
    return kept;
}

// --- the pages -------------------------------------------------------------------

static void overview(void) {
    out_info("Help, by topic. After 'help', type a topic, a command or any word.");
    const unsigned room = HW - 2 - 10 - 1;
    char keys[HW];
    for (unsigned i = 0; i < N_TOPICS; i++) {
        const Topic *t = &kTopics[i];
        existing(t->keys, (unsigned)strlen(t->keys), " ", keys, room);
        if (t->id == 'a') {
            // What is installed, which no table can know.
            struct Ctx { char *out; unsigned cap; unsigned o; bool full; };
            Ctx x{keys, room, (unsigned)strlen(keys), false};
            each_pkg_cmd([](const char *c, const char *, const char *pkg, void *v) {
                Ctx *k = (Ctx *)v;
                if (k->full || (pkg && !strcmp(pkg, "wasm") && !strcmp(c, "wasm"))) return;
                unsigned l = (unsigned)strlen(c);
                if (k->o + 1 + l + 4 >= k->cap) {
                    strcpy(k->out + k->o, " ...");
                    k->full = true;
                    return;
                }
                k->o += (unsigned)snprintf(k->out + k->o, k->cap - k->o, "%s%s", k->o ? " " : "", c);
            }, &x);
        }
        out_multi("  %s%-10s%s %s", C_CYAN, t->key, C_RESET, keys);
    }
    out_blank();
    out_multi("  %shelp <topic>%s     its commands           %shelp <command>%s  one in full",
              C_CYAN, C_RESET, C_CYAN, C_RESET);
    out_multi("  %shelp <word>%s      search: help paging    %shelp -a%s        every command",
              C_CYAN, C_RESET, C_CYAN, C_RESET);
}

// A topic's built-ins in kDb's order, which puts the everyday ones first; for
// apps, then any built-in with no record, and the packages' commands.
static void topic_rows(const Topic *t) {
    for (const char *p = kDb; *p; ) {
        Field n = field(p, F_NAME);
        char name[24];
        if (field(p, F_TOPIC).p[0] == t->id && n.n < sizeof(name)) {
            memcpy(name, n.p, n.n);
            name[n.n] = 0;
            const Command *c = cmd_find(name);
            if (c && !c->owner && !twin_of(c)) row(c->name, c->help, nullptr);
        }
        p = strchr(p, '\x1e');
        if (!p) break;
        p++;
    }
    if (t->id != 'a') return;
    for (uint32_t i = 0; i < cmd_count(); i++) {
        const Command *c = cmd_at(i);
        if (!hidden(c) && !c->owner && !rec_find(c->name)) row(c->name, c->help, nullptr);
    }
    // Package commands, then WebAssembly apps (the commands of the 'wasm' package).
    for (int pass = 0; pass < 2; pass++) {
        struct Ctx { int pass; bool said; };
        Ctx x{pass, false};
        each_pkg_cmd([](const char *c, const char *h, const char *pkg, void *v) {
            Ctx *k = (Ctx *)v;
            bool wasm_app = is_wasm_app(c, pkg);
            if (wasm_app != (k->pass == 1)) return;
            if (!k->said) {
                out_multi("  %s%s%s", C_GRAY,
                          k->pass ? "WebAssembly apps:" : "From packages (each loads when used):", C_RESET);
                k->said = true;
            }
            char tag[28] = "";
            if (pkg && strcmp(pkg, c) && !wasm_app) snprintf(tag, sizeof(tag), "  (%s)", pkg);
            row(c, h, tag);
        }, &x);
    }
}

static void topic_page(const Topic *t, const char *typed) {
    out_info("%s", t->title);
    topic_rows(t);
    if (t->note) {
        out_blank();
        Field n{t->note, (unsigned)strlen(t->note)};
        if (strchr(t->note, '\t')) forms(n, false);
        else wrap(n.p, n.n, 2);
    }
    // What a package may do, on the boards where the answer is "everything".
    // Only there: a warning printed where it does not apply teaches people to
    // skip warnings.
    if (t->id == 'p' && !sandbox_supported()) {
        out_multi("  On this board a package runs with the OS's own privileges: install");
        out_multi("  only packages you trust. 'mpu' has the detail.");
    }
    if (typed && exists(typed))
        out_multi("  '%s' is a command too: 'man %s' is its page.", typed, typed);
}

static const Topic *find_topic(const char *w) {
    for (unsigned i = 0; i < N_TOPICS; i++) {
        const Topic *t = &kTopics[i];
        if (!strcmp(w, t->key) || in_words(t->also, (unsigned)strlen(t->also), w) == 2) return t;
    }
    return nullptr;
}

// Who may run it, from the level and forms the command registered with.
static void who_may(const Command *c) {
    const char *ft = perms_forms_text(c->forms);
    char line[200];
    if (c->level == LEVEL_SYSTEM)     snprintf(line, sizeof(line), "Needs sudo.");
    else if (c->level == LEVEL_ADMIN) snprintf(line, sizeof(line), "Admin accounts only%s%s%s",
                                               ft ? "; with sudo: " : ".", ft ? ft : "", ft ? "." : "");
    else if (ft)                      snprintf(line, sizeof(line), "Needs sudo: %s.", ft);
    else return;
    wrap(line, (unsigned)strlen(line), 2);
}

static void head_line(const char *name, const char *help) {
    if (!help || !help[0]) { out_info("%s", name); return; }
    if (4 + strlen(name) + 3 + strlen(help) <= HW) { out_info("%s - %s", name, help); return; }
    out_info("%s", name);
    wrap(help, (unsigned)strlen(help), 2);
}

static void detail_tail(const char *name, const char *rec) {
    // The other names that reach it.
    char line[HW + 1];
    unsigned o = 0;
    for (uint32_t i = 0; i < cmd_alias_count() + cmd_count(); i++) {
        const char *other = nullptr;
        if (i < cmd_alias_count()) {
            const Alias *a = cmd_alias_at(i);
            if (a && !strcmp(a->target, name)) other = a->name;
        } else {
            const Command *k = cmd_at(i - cmd_alias_count());
            const Command *t = k ? twin_of(k) : nullptr;
            if (t && !strcmp(t->name, name)) other = k->name;
        }
        if (!other) continue;
        if (o + strlen(other) + 2 > HW - 20) break;
        o += (unsigned)snprintf(line + o, sizeof(line) - o, "%s%s", o ? ", " : "", other);
    }
    if (o) out_multi("  Also typed as: %s", line);
    if (rec) {
        Field s = field(rec, F_SEE);
        char see[HW];
        if (s.n && existing(s.p, s.n, ", ", see, HW - 14)) out_multi("  See also: %s", see);
    }
    const Topic *t = topic_by_id(rec_topic(rec));
    out_multi("  Topic: %s%s%s ('help %s' for the rest)", C_CYAN, t->key, C_RESET, t->key);
}

static void detail_builtin(const Command *c, const char *typed) {
    if (typed && strcmp(typed, c->name)) out_info("'%s' is another name for %s.", typed, c->name);
    head_line(c->name, c->help);
    const char *rec = rec_find(c->name);
    if (rec) {
        Field u = field(rec, F_USAGE), a = field(rec, F_ABOUT), e = field(rec, F_EG);
        if (a.n) wrap(a.p, a.n, 2);
        if (u.n) { out_multi("Usage:"); forms(u, false); }
        if (e.n) { out_multi("Examples:"); forms(e, true); }
    }
    who_may(c);
    detail_tail(c->name, rec);
}

static void detail_pkg(const char *cmd, const char *help, const char *pkg) {
    head_line(cmd, help);
    if (is_wasm_app(cmd, pkg)) out_multi("  A WebAssembly app, run by the 'wasm' package.");
    else if (pkg)              out_multi("  From the package '%s', which loads when it is used.", pkg);
    else                       out_multi("  From a package that is loaded now.");
    out_multi("  Topic: %sapps%s ('help apps' for the rest)", C_CYAN, C_RESET);
}

// The page for `name` if it is a command of any kind. False if it is not.
static bool detail(const char *name) {
    const Command *c = cmd_resolve(name);
    if (c && !hidden(c)) {
        if (!c->owner) { detail_builtin(c, name); return true; }
        const char *pkg = nullptr;
        demand_find(c->name, nullptr, &pkg);
        detail_pkg(c->name, c->help, pkg);
        return true;
    }
    const char *h, *p;
    if (demand_find(name, &h, &p)) { detail_pkg(name, h, p); return true; }
    return false;
}

// --- search ------------------------------------------------------------------------

// How well a command matches `w`: 5 its name; 4 another name for it, or a
// word of its search words or its help line; 3 part of its name, or the start
// of one of those words; 2 inside its help line; 1 in its longer description.
// 0 is no match. A word already in the help line is not repeated in kDb.
static int score(const char *name, const char *help, const char *w) {
    if (!strcmp(name, w)) return 5;
    for (uint32_t i = 0; i < cmd_alias_count(); i++) {
        const Alias *a = cmd_alias_at(i);
        if (a && !strcmp(a->target, name) && !strcmp(a->name, w)) return 4;
    }
    if (!help) help = "";
    const char *rec = rec_find(name);
    Field k = rec ? field(rec, F_WORDS) : Field{"", 0};
    int m = in_words(k.p, k.n, w), mh = in_words(help, (unsigned)strlen(help), w);
    if (m == 2 || mh == 2) return 4;
    unsigned wl = (unsigned)strlen(w);
    if (m || mh || (wl >= 2 && has_ci(name, (unsigned)strlen(name), w))) return 3;
    if (wl >= 3 && has_ci(help, (unsigned)strlen(help), w)) return 2;
    if (wl >= 4 && rec) {
        Field a = field(rec, F_ABOUT);
        if (has_ci(a.p, a.n, w)) return 1;
    }
    return 0;
}

struct Hits { const char *w; int want; int n; const char *first; bool print; };

static void hit(Hits *h, const char *name, const char *help, const char *pkg) {
    if (score(name, help, h->w) != h->want) return;
    if (!h->n) h->first = name;
    h->n++;
    if (!h->print) return;
    char tag[28] = "";
    if (pkg && pkg[0] && strcmp(pkg, name)) snprintf(tag, sizeof(tag), "  (%s)", pkg);
    row(name, help, tag);
}

// Every match, best first; printed, or only counted. `first` gets the best one.
static int search(const char *w, bool print, const char **first) {
    int total = 0;
    for (int want = 5; want >= 1; want--) {
        Hits h{w, want, 0, nullptr, print};
        for (uint32_t i = 0; i < cmd_count(); i++) {
            const Command *c = cmd_at(i);
            if (hidden(c) || c->owner) continue;
            hit(&h, c->name, c->help, nullptr);
        }
        each_pkg_cmd([](const char *c, const char *hl, const char *pkg, void *v) {
            hit((Hits *)v, c, hl, pkg);
        }, &h);
        if (h.n && first && !*first) *first = h.first;
        total += h.n;
    }
    return total;
}

// Names a typo away from `w`: commands, other names, package commands, topics.
// Up to three of the closest go into `out`; returns how many.
static int near(const char *w, char *out, unsigned cap) {
    const int max = strlen(w) <= 4 ? 1 : 2;
    int best = max + 1, n = 0;
    unsigned o = 0;
    out[0] = 0;
    // Twice: once to find the closest distance, once to list everything at it.
    for (int pass = 0; pass < 2; pass++) {
        auto consider = [&](const char *name) {
            if (!name || name[0] == '_' || !strcmp(name, w)) return;
            int d = distance(w, name, max);
            if (pass == 0) { if (d < best) best = d; return; }
            if (d != best || n >= 3 || o + strlen(name) + 3 >= cap) return;
            for (const char *q = out; (q = strstr(q, name)) != nullptr; q++)   // once each
                if ((q == out || q[-1] == ' ') && (q[strlen(name)] == ',' || !q[strlen(name)])) return;
            o += (unsigned)snprintf(out + o, cap - o, "%s%s", o ? ", " : "", name);
            n++;
        };
        for (uint32_t i = 0; i < cmd_count(); i++) { const Command *c = cmd_at(i); if (c) consider(c->name); }
        for (uint32_t i = 0; i < cmd_alias_count(); i++) { const Alias *a = cmd_alias_at(i); if (a) consider(a->name); }
        const char *c, *h, *p;
        for (uint32_t i = 0; apps_demand_at(i, &c, &h, &p); i++) consider(c);
        for (unsigned i = 0; i < N_TOPICS; i++) consider(kTopics[i].key);
        if (best > max) return 0;
    }
    return n;
}

static int do_search(const char *w, bool fallback) {
    const char *first = nullptr;
    int n = search(w, false, &first);
    if (n == 1 && fallback) {
        out_info("'%s' is about %s:", w, first);
        detail(first);
        return 0;
    }
    if (n) {
        out_info("Commands for '%s':", w);
        search(w, true, nullptr);
        const Topic *t = find_topic(w);
        if (t) out_multi("  And the topic: help %s", t->key);
        return 0;
    }
    char sug[64];
    if (near(w, sug, sizeof(sug))) out_warn("Nothing about '%s'. Did you mean %s?", w, sug);
    else out_warn("Nothing about '%s'. 'help' has the topics; 'help -a' lists everything.", w);
    return 1;
}

// --- help -a -------------------------------------------------------------------

static void all(void) {
    for (unsigned i = 0; i < N_TOPICS; i++) {
        out_info("%s", kTopics[i].title);
        topic_rows(&kTopics[i]);
    }
    out_info("Other names");
    char line[HW + 1];
    unsigned o = 0;
    for (uint32_t i = 0; i < cmd_alias_count() + cmd_count(); i++) {
        const char *n = nullptr, *t = nullptr;
        if (i < cmd_alias_count()) {
            const Alias *a = cmd_alias_at(i);
            if (a) { n = a->name; t = a->target; }
        } else {
            const Command *k = cmd_at(i - cmd_alias_count());
            const Command *tw = k ? twin_of(k) : nullptr;
            if (tw) { n = k->name; t = tw->name; }
        }
        if (!n) continue;
        unsigned l = (unsigned)(strlen(n) + 1 + strlen(t));
        if (o && o + 2 + l > HW - 2) { out_multi("%s", line); o = 0; }
        o += (unsigned)snprintf(line + o, sizeof(line) - o, "  %s=%s", n, t);
    }
    if (o) out_multi("%s", line);
}

// --- the command -------------------------------------------------------------------

static int cmd_help(int argc, char **argv) {
    bool apropos = !strcmp(argv[0], "apropos");
    bool man = !strcmp(argv[0], "man");
    if (argc < 2) {
        if (apropos) { out_multi("Usage: apropos <word>   commands about a word"); return 1; }
        overview();
        return 0;
    }
    const char *w = argv[1];
    if (!strcmp(w, "-a") || !strcmp(w, "all") || !strcmp(w, "--all")) { all(); return 0; }
    if (apropos || !strcmp(w, "-s") || !strcmp(w, "-k")) {
        const char *q = apropos ? w : (argc >= 3 ? argv[2] : nullptr);
        if (!q) { out_multi("Usage: help -s <word>   commands about a word"); return 1; }
        return do_search(q, false);
    }
    // `help x` is the topic when x is a topic's own name and a command too;
    // `man x` is the command. A topic's other words (jobs, wasm) give way to a
    // command or another name that is spelt the same.
    const Topic *t = find_topic(w);
    if (t && !man && (!strcmp(w, t->key) || !exists(w))) { topic_page(t, w); return 0; }
    if (detail(w)) return 0;
    if (t) { topic_page(t, nullptr); return 0; }
    return do_search(w, true);
}

bool help_usage(const char *name) {
    const char *rec = rec_find(name);
    if (!rec) return false;
    Field u = field(rec, F_USAGE);
    if (!u.n) return false;
    out_multi("Usage:");
    forms(u, false);
    return true;
}

void help_suggest(const char *word) {
    if (!word || !word[0]) return;
    char sug[64];
    if (near(word, sug, sizeof(sug))) out_multi("  Did you mean %s?", sug);
}

void help_register(void) {
    static const Command c{"help", "find a command: help <topic | command | word>", cmd_help, nullptr};
    cmd_register(&c);
    cmd_alias("man", "help");
    cmd_alias("?",   "help");
    cmd_alias("apropos", "help");
}
