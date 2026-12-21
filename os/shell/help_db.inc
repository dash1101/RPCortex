// The help records (shell/help.cpp has the format, the H macro and the topic
// letters). Kept apart so the build can pack them: tools/helppack.py deflates
// exactly what the compiler would have made of them, and help.cpp unpacks the
// table only while a help page is being drawn. Only H(...) records, string
// literals and // comments may appear here; the packer refuses anything else.

// files
H("ls", "f", "folder files contents", "ls [path]", "", "", "tree du cd")
H("cd", "f", "folder go home", "cd [path]\twith no path, your home folder", "", "", "pwd ls")
H("pwd", "f", "where folder current", "", "", "", "cd")
H("cat", "f", "show type display contents",
  "cat <file> [file...]", "", "", "head tail edit hex")
H("mkdir", "f", "folder create new", "mkdir <dir>", "", "", "rm ls")
H("rm", "f", "erase unlink folder",
  "rm <path>...\tfiles, or an empty folder\nrm -r <dir>\ta folder and everything in it",
  "There is no undo and no bin.", "", "mv ls")
H("mv", "f", "rename", "mv <from> <to>", "", "", "cp rename")
H("cp", "f", "duplicate", "cp <from> <to>", "", "", "mv")
H("rename", "f", "name move", "rename <path> <new name>\tin the same folder", "", "", "mv")
H("touch", "f", "new", "touch <file>", "", "", "edit")
H("tree", "f", "list folders", "tree [path]", "", "", "ls du")
H("df", "f", "disk space free storage full flash", "", "", "", "du sd")
H("du", "f", "space disk usage folder", "du [path]", "", "", "df")
H("edit", "f", "editor nano vi vim write change modify",
  "edit <file>", "A full-screen editor. nano, vi and vim open the same one.", "", "cat touch")
H("nano", "f", "editor", "nano <file>", "", "", "edit")
H("vi", "f", "editor", "vi <file>", "", "", "edit")
H("vim", "f", "editor", "vim <file>", "", "", "edit")
H("grep", "f", "find text match string pattern",
  "grep <text> <file>\nls | grep <text>\tfrom a pipe",
  "Plain text, not a pattern: every line that contains it, with its line number.",
  "logdump | grep error", "find wc")
H("wc", "f", "count", "wc [-l] [-w] [-c] <file>...", "", "", "grep")
H("head", "f", "start top", "head <file> [n]\tthe first n lines (10)", "", "", "tail cat")
H("tail", "f", "end bottom", "tail <file> [n]\tthe last n lines (10)", "", "", "head cat")
H("find", "f", "search locate where file", "find <text> [path]\tnames that contain it", "", "", "grep tree")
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
  "download [file...] [-y]\t-y: do not ask first (Pico 2, Pico 2 W)",
  "Shows the board to the computer as a USB drive. What is in /usb goes out; "
  "what is dropped on the drive comes into /usb. A key at the prompt ends it. "
  "On a Pico 2 or Pico 2 W the drive uses the other firmware partition, so it asks "
  "first when the previous firmware is kept there to roll back to.", "", "put sd")
// memory
H("meminfo", "m", "heap memory used fragmentation",
  "meminfo [-v]\t-v: the largest free blocks",
  "Free RAM, and the largest single block. A big allocation needs that block, "
  "so memory can be free and still too broken up to use.",
  "", "freeup swap apps")
H("swap", "m", "paging page pages paged virtual vm swapfile more extend auto automatic",
  "swap [status]\twhere it is, its size, how much is in use\n"
  "swap test [KB]\twrite a block through it and read it back\n"
  "swap auto\twhat Swap.Auto has paged out, and why not\n"
  "sudo swap auto on|off\tSwap.Auto (on unless turned off)\n"
  "sudo swap on [path] [KB]\tstart a swap file: /swap and 256 KB unless given\n"
  "sudo swap off\tstop it",
  "Memory that does not fit in RAM, kept on the flash or a microSD card. With "
  "Swap.Auto on, when RAM runs short the OS writes idle memory (a background "
  "tab's screen and history) to /os/page by itself, and brings it back when it "
  "is used; never while a file is being downloaded, never below a floor of free "
  "storage, and within a flash wear budget. A package that asks for swap gets "
  "one. A swap file of your own (swap on) starts again at every boot; a card is "
  "the better home for one written a lot.",
  "swap\thow it is doing\n"
  "sudo swap on\t256 KB in /swap, on the flash\n"
  "sudo swap on /sd/swap.bin 4096\t4 MB on a card",
  "meminfo freeup sd")
H("freeup", "m", "garbage collect reclaim free release unload",
  "", "Gives back the memory kept for packages and unloads the ones nobody is "
  "using; they load again when used.", "", "meminfo apps")
H("memfrag", "m", "fragmentation",
  "memfrag <KB>\tbreak the free heap into holes of about KB\nmemfrag off\tput it back",
  "A test aid: shows what the OS does when memory is free but not in one piece.", "", "meminfo")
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
  "update install --unsigned\taccept an unsigned release list\n"
  "update install --variant <name>\tanother image for this board\n"
  "update from-file <path> [--yes]\tapply an image already here\n"
  "update rollback\twhat is kept to go back to\n"
  "update rollback --now\tgo back to it\n"
  "update channel [stable|rolling|default]\tmilestones only, or every build\n"
  "update system\tthe system packages: top, fetch, settings\n"
  "update system install [name] [--unsigned]\tinstall this build's",
  "System packages are commands of the OS kept out of the firmware: each release "
  "publishes them, and they install with it.",
  "update check\nsudo update install\nsudo update channel stable\nsudo update system install",
  "ver features")
H("display", "s", "screen oled panel",
  "display\tthe driver and what it shows\n"
  "display console on|off\tthe console on it\n"
  "display test | on | off\ndisplay contrast <0-255> | invert on|off",
  "One display for every program: a driver package (oled) puts frames on its panel, "
  "and a program draws without knowing which panel it is. 'driver use display oled' "
  "chooses the driver.", "", "driver")
H("driver", "s", "hardware module pnp detect i2c",
  "driver [list] | info <name>\n"
  "sudo driver install|remove <name>\n"
  "sudo driver use <class> <name> [k=v]\tnow and at boot\n"
  "driver scan i2c <sda> <scl> [--id]\twhat is attached",
  "A driver is a package that serves a class of device (display, sensor, input, "
  "radio, storage); programs reach it through the firmware. scan reads the bus "
  "it is given and suggests drivers; it writes only an ID register's number "
  "where that is safe, and installs nothing.",
  "driver scan i2c 4 5\nsudo driver install oled\nsudo driver use display oled kind=ssd1309", "display pkg")
H("features", "s", "variant build modules add remove size",
  "features\teach feature, in or out, its flash and RAM\n"
  "features available\tthe release's images for this board\n"
  "sudo features add|remove <name>\tat the next restart\n"
  "sudo features cancel",
  "A feature is built into the firmware or left out, so adding one means another "
  "image. add and remove find the published image with that set (or the nearest "
  "with more), download and check it, and install it at the next reboot. Files and "
  "settings stay. Where none is published, it says how a computer builds one.",
  "sudo features add btclassic\nsudo features remove bluetooth\nsudo reboot", "update ver")
H("tips", "s", "advice recommend suggestions todo",
  "tips\ntips dismiss <id>\ntips reset", "", "", "")
H("iostat", "s", "io disk flash reads writes throughput busy activity",
  "iostat\tthe last second\niostat <secs>\tagain every secs, until Ctrl+C\n"
  "iostat -t [secs]\tand the totals since boot",
  "How busy the flash and the SD card were over the last second, and how much was "
  "read and written: the disk activity light. df says how full they are.", "iostat 1", "df")
// tasks
H("ps", "t", "processes top stalls hangs latency slow", "ps [-l]\t-l: where each was started from\nps -s [reset]\tthe longest a task held a core, and waited for one", "", "", "kill bg time")
H("top", "t", "taskmgr task manager monitor memory usage live processes",
  "top\tevery 2 s until Ctrl+C\ntop <secs>\tevery secs\ntop -n 1\tonce",
  "Memory (used, free, largest block, cached), the packages holding it, flash "
  "activity and the busiest tasks, redrawn in place. No full screen, so it runs "
  "where htop has no room.", "top 5", "ps meminfo iostat")
H("bus", "t", "message bus publish subscribe topic pubsub listen packages",
  "bus\tcounters, and every subscription\nbus pub <topic> <text>\tup to 64 bytes\nbus sub <pattern> [secs]\tuntil Ctrl+C, or for secs",
  "Packages talk over the bus: small messages on named topics (gps/fix), copied into "
  "each subscriber's queue of eight. A pattern may end in /* to take everything under "
  "it. A message that is not text prints as hex.", "bus sub gps/*", "ps")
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
  "Runs a file of shell commands, one per line. A path ending in .rps runs on its own too. "
  "Scripts also have set, if/else/end, while, capture and prompt; 'script' alone lists them.",
  "", "run startup")
H("sleep", "t", "pause delay", "sleep <seconds>", "", "", "watch")
H("time", "t", "benchmark measure duration slow profile", "time <command>\ntime -v <command>\tand where the time went, step by step", "", "time -v calc 1+1", "ps")
H("tabs", "t", "multiplexer terminal screen tmux windows sessions scrollback history",
  "tabs\tthen Ctrl+B ? lists the keys",
  "Several shells in this terminal (the console or an SSH login), each with its own "
  "screen, and a bar of tabs with the time, CPU, memory, free space and disk activity. "
  "Ctrl+B c opens a tab, Ctrl+B x closes one, Alt+1..9 or Ctrl+B n and p switch, "
  "Ctrl+B d leaves. The wheel or Ctrl+B [ scrolls back through a tab's history "
  "(Tabs.Scrollback KB each).", "", "ps")
// network
H("wifi", "n", "wlan internet connect network ssid hotspot",
  "wifi status\tthe connection\n"
  "wifi scan\tnearby networks\n"
  "wifi connect [-s] [ssid]\tjoin one; asks for the password\n"
  "wifi autoconnect [-s]\tthe strongest saved network\n"
  "wifi disconnect\n"
  "wifi list\tsaved networks\n"
  "wifi add <ssid>\tsave a network without joining\n"
  "wifi forget <ssid>\tremove a saved network\n"
  "wifi auto on|off\trejoin a saved network at boot\n"
  "wifi on | off\tthe radio\n"
  "wifi power [mode]\tpower saving: auto, off, balanced, save",
  "", "wifi scan\nwifi connect my home network", "net network radio")
H("net", "n", "wifi ip address dhcp static gateway netmask ethernet",
  "net status\tthe connection\n"
  "net dhcp\ttake the address from the network\n"
  "net static <ip> <mask> <gw>\tset it by hand\n"
  "net dns <server> [second]\twhich resolver to use\n"
  "net dns clear\tgo back to the network's own",
  "", "", "wifi ping nslookup")
H("network", "n", "wifi offline airplane disable block",
  "network [status]\nsudo network off\tWi-Fi, Bluetooth, SSH, the USB bridge\n"
  "sudo network on\tonly at the board's USB console", "", "", "radio wifi")
H("radio", "n", "offline rf wireless bluetooth",
  "radio [status]\nradio off\tlock every radio, across restarts\nradio on\trelease it",
  "Wi-Fi and Bluetooth only. 'network off' also stops SSH and the USB bridge.", "", "network wifi bt")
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
H("pkg", "p", "package uninstall app software repo upgrade add fat build target armv8m armv6m needs minos compatible",
  "pkg update\trefresh the package list\n"
  "pkg search [text]\twhat is available\n"
  "pkg info <name>\tdetails, what it needs, whether it verifies\n"
  "pkg install [-y] <name>\tinstall from the repository (-y: no question)\n"
  "pkg install <path>\tinstall a file already here (.app, .wasm)\n"
  "pkg upgrade\tupdate everything that has a newer version\n"
  "pkg remove <name>\tuninstall\n"
  "pkg list\twhat is installed\n"
  "pkg repo [add | remove]\twhich repositories to use\n"
  "pkg certs [install]\ttrusted roots for HTTPS\n"
  "stock\trestore a package built into the firmware",
  "A package can hold builds for several boards; only the one for this board's processor is installed. "
  "One that needs a newer RPCortex or a feature this image lacks is refused before downloading.",
  "pkg search\nsudo pkg install greet", "apps stock run")
H("apps", "p", "resident running memory", "apps [-v]\t-v: what each holds", "", "", "pkg unload freeup")
H("unload", "p", "free", "unload <package>", "", "", "apps")
H("run", "p", "execute launch start program",
  "run <app.app | script.rps> [arg]", "Loads and runs an app without installing it.", "", "pkg script")
H("stock", "p", "builtin reinstall default", "stock list\nstock <name>", "", "", "pkg")
H("pkgdisable", "p", "disable skip", "pkgdisable <name> | list",
  "For a package that stops the board starting. pkgenable undoes it.", "", "pkgenable safeboot")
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
H("compat", "r", "hardware capabilities support", "compat [-q]\t-q: skip the key-press check", "", "", "features")
H("inputstat", "r", "keys keyboard escape", "", "", "", "")
H("fscheck", "r", "fsck filesystem scan bad flash",
  "fscheck\tcheck the OS layout\nfscheck --fix\tput back what is missing\n"
  "fscheck --scan\tread every file, to find bad flash", "", "", "safeboot")
H("safeboot", "r", "safe mode recovery minimal",
  "safeboot\tno services, startup commands or packages\nsudo safeboot <command>\trun it with sudo at the next start",
  "", "", "pkgdisable fscheck")
H("regreset", "r", "reset settings defaults registry", "sudo regreset --yes",
  "Every setting back to its default. Accounts and files stay.", "", "reg factoryreset")
H("factoryreset", "r", "wipe format reset everything clean", "",
  "Removes every account, setting and package, and /home, /etc and /tmp. "
  "The OS stays. It asks before it erases anything.", "", "regreset")
H("failboot", "r", "bootloop ladder", "sudo failboot [n]\tas if n boots had failed (2)",
  "Tests the recovery ladder at the next restart: 2 reaches a start with "
  "nothing loaded, 3 puts back the saved firmware if one is kept.", "", "safeboot")
// shell
H("help", "h", "manual commands docs",
  "help\tthe topics\nhelp <topic>\ta topic's commands\nhelp <command>\tone command in full\n"
  "help -s <word>\tsearch; apropos <word> too\nhelp -a\tevery command",
  "", "help paging\nhelp files", "")
H("alias", "h", "shortcut abbreviation", "alias\tlist them\nalias <name>=<command line>",
  "An alias works in every account's shell, so making one needs an admin.",
  "alias up=update check", "unalias")
H("unalias", "h", "shortcut", "unalias <name>", "", "", "alias")
H("history", "h", "previous", "", "", "", "")
H("clear", "h", "cls", "", "", "", "")
H("which", "h", "type", "which <command>", "", "", "help")
H("echo", "h", "say text", "echo <text>", "", "", "")
// apps
H("fetch", "a", "screenfetch", "", "", "", "sysinfo")
