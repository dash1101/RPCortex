#!/usr/bin/env python3
"""Leave a board running and write down what it does.

    tools/soak.py                          # /dev/ttyACM0, 72 hours, soak.log
    tools/soak.py --hours 8 --log run.log --ssid mynet
    tools/soak.py --interval 120 --check-every 1800
    tools/soak.py --port P --hours 4 --load --user dash --ssid mynet \\
                  --ssh dash@10.1.1.17 --ssh-key key --ssh-known-hosts kh
    tools/soak.py --all --hours 8 --load   # every board in the board config at once
    tools/soak.py --all --hours 8 --load --exclude BFBD45F87576C0AD

EVERY BOARD AT ONCE (--all)
---------------------------
Reads the board config tools/boards.py uses (accounts, passwords, the network to
join) and runs one soak per attached board, each in its own process with its own
log in --log-dir (soak-logs/<board>-<serial>.log). A board is left out when the
config says soak = false or v2 = false, when --exclude names it (a serial or a
type, repeatable), or when somebody else has claimed it or has its port open.
Each board is claimed for the run (--owner, or $RPC_CLAIM_OWNER) and given back
at the end. Every --summary-every seconds one line per board says how it is
doing; at the end (or on Ctrl+C, which every child is passed so each writes its
END line) a table gives each board's END: resets, the free-memory ranges and
every STUCK, FAIL, NO HTTPS, SLOW and RESET counted from its log. The options
after --hours (--load, --interval, --pause, ...) are passed to every board; --ssid
comes from each board's config entry, and is given to Wi-Fi boards only.

An ESP32-S3 is soaked on its own USB port; give its /dev/serial/by-id/ name,
which stays the same when a reset makes the port come back under another
ttyACM number.

One line per sample, flushed as it is written, so the log survives whatever
happens to the host. A sample is `uptime`, `meminfo`, `df`, `ps` and the tail of
`logdump` (with --load also `meminfo -v` and `ps -s`); once an hour
(--check-every) it also makes an HTTPS request, which needs about 45 KB of free
heap and is therefore the first thing a slow leak breaks.

WITH --load
-----------
Between samples the board is used the way a person uses it, one action at a time,
picked at random from what the board can do:

  * help pages and searches, `ls -R`, `ps`, `meminfo`, `history`;
  * a file written with a redirect, copied eight times, each copy compared and removed;
  * full-screen apps started and dropped: htop and tuidemo (when installed) and
    the editor (a line typed and saved);
  * `tabs`: a second tab opened, output scrolled through it, closed, left;
  * a package reinstalled from a copy on the board (`sudo pkg install`): a
    native one (.app), or on a board that runs only WebAssembly, a .wasm app;
  * with Wi-Fi (--ssid): `pkg update`, `update check`, and the link dropped and
    joined again with an HTTPS request straight after (logged as JOIN+HTTPS);
  * with --ssh: SSH sessions opened and closed in the background, one or two at
    a time, each running a few commands and often htop, paused while Wi-Fi is
    down.

An action that does not get back to a prompt is logged as STUCK and the console
is sent Ctrl+C; one that fails is logged as FAIL with what it printed. A core
held longer than --hold-alarm ms (from `ps -s`) is logged as SLOW, once per new
record.

WHAT IT LOOKS FOR
-----------------
  * RESET        uptime went backwards. The log and any crash report are
                 copied into the soak log at once, before the next reset can
                 push them out of the ring.
  * FS FULL      the filesystem reads 0 KB free. Nothing is deleted and nothing
                 is written: the state is the evidence (see PAR-63).
  * NO HTTPS     the hourly request failed. The free heap at that moment is
                 logged beside it.
  * LOGIN        the board is asking for a password and none was given (--user
                 and $RPC_PASSWORD answer it, at the start and after a reset).
  * END          the run finished, or was stopped early, with a summary: the
                 range of free heap, largest block, task counts and core holds,
                 resets, and each action's passes out of its tries.
  * NEW [!]      a new warning or error line in the log ring.

It does not cover what soak.py cannot see from the console: a package that is
slowly wrong rather than slowly leaking, flash wear, or anything needing
hardware attached.

REQUIREMENTS
------------
pyserial. The serial port is held for the whole run, so nothing else can use it
meanwhile. --ssh needs OpenSSH and a key the board's account accepts (its public
half in ~/.ssh/authorized_keys on the board).
"""

import argparse
import os
import random
import re
import signal
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import devsmoke  # noqa: E402  (Board, PROMPT, ANSI)

try:
    import serial
except ImportError:
    serial = None        # a soak on a board needs it (main() says so); --all and the tests do not


# What the board asks when it wants a name or a password: the login prompt and
# sudo ("Password for dash, to use sudo:").
# Every question ends in the console's "••>" prompt (out.cpp); older builds used ":".
ASK_USER = re.compile(r"(?:^|\n)\s*Username\s*(?::|•*>)?\s*$")
ASK_PASS = re.compile(r"Password(?: for [^\n]*)?\s*(?::|•*>)?\s*$")
ASK_YN = re.compile(r"\((?:y/n|yes/no)\)\s*\??\s*$", re.I)

CTRL_B = b"\x02"
CTRL_C = b"\x03"


class Slow(devsmoke.Board):
    """The same console, typed one character at a time.

    A whole line arriving in one burst right after a boot was seen to come in
    reordered once, so every command here is typed.
    """

    user = None
    password = None
    stuck = False           # the last command never got back to a prompt
    last_raw = ""           # what the last command's line brought back, echo included

    def type(self, text, gap=0.01):
        for ch in text:
            self.ser.write(ch.encode())
            self.ser.flush()
            time.sleep(gap)

    def keys(self, data, pause=0.3):
        """Raw bytes, for a full-screen app: no Enter, no waiting for a prompt.

        The port is read (and what came discarded) through the pause, as a
        terminal would. Left unread, the host's buffer fills after about 6 KB, the
        board's USB stdout drops what it cannot send, and a prompt printed in
        that time never arrives: a STUCK no person at a terminal would see."""
        self.ser.write(data)
        self.ser.flush()
        end = time.time() + pause
        while True:
            left = end - time.time()
            if left <= 0:
                break
            n = self.ser.in_waiting
            if n:
                self.ser.read(n)
            time.sleep(min(0.05, left))

    def collect(self, wait=20.0, settle=0.8, answer=True, yes=False):
        """Read until the shell's prompt has been quiet for `settle` seconds,
        answering a login or password question on the way. Returns the text
        with ANSI removed; self.stuck says whether the prompt ever came."""
        buf = bytearray()
        start = last = time.time()
        answered = 0
        self.stuck = True
        while time.time() - start < wait:
            chunk = self.ser.read(4096)
            if chunk:
                buf.extend(chunk)
                last = time.time()
                continue
            clean = devsmoke.ANSI.sub(b"", bytes(buf)).decode("utf-8", "replace")
            tail = clean.split("\n")[-1]
            if devsmoke.PROMPT.search(tail.encode()) and time.time() - last >= settle:
                self.stuck = False
                break
            if answer and answered < 4 and time.time() - last >= 0.3:
                if self.user and ASK_USER.search(clean[-80:]):
                    self.type(self.user + "\r")
                    answered += 1
                    last = time.time()
                elif self.password and ASK_PASS.search(clean[-120:]):
                    self.type(self.password + "\r", gap=0.03)
                    answered += 1
                    last = time.time()
                elif yes and ASK_YN.search(clean[-120:]):
                    self.type("y")
                    answered += 1
                    last = time.time()
        return devsmoke.ANSI.sub(b"", bytes(buf)).decode("utf-8", "replace")

    def send(self, cmd, wait=20.0, settle=0.8, yes=False):
        self.ser.reset_input_buffer()
        self.type(cmd)
        self.ser.write(b"\r")
        self.ser.flush()
        text = self.collect(wait, settle, yes=yes)
        self.last_raw = text                 # echo included, for a failure worth explaining
        m = re.search(re.escape(cmd) + r"\r?\n", text)
        if m:
            text = text[m.end():]
        lines = [ln.rstrip("\r") for ln in text.split("\n")]
        while lines and (not lines[-1].strip() or devsmoke.PROMPT.search(lines[-1].encode())):
            lines.pop()
        return "\n".join(ln for ln in lines if ln.strip()).strip()

    def unstick(self):
        """Get back to a prompt from whatever holds the console, recorded first by
        the caller. Escape then y (a full-screen app's quit, and its "Leave?"),
        Ctrl+X twice (the editor, unsaved), Ctrl+C, Enter. Each is harmless at a
        prompt: Ctrl+C there abandons the line. True when a prompt came back."""
        for _ in range(3):
            self.keys(b"\x1b", 1.2)           # alone: an Escape only counts after a pause
            self.keys(b"y", 0.5)
            self.keys(b"\x18\x18", 0.5)
            self.keys(CTRL_C, 0.5)
            self.ser.write(b"\r")
            self.ser.flush()
            self.collect(8, 0.6)
            if not self.stuck:
                return True
        return False


def stamp():
    return time.strftime("%Y-%m-%d %H:%M:%S")


class Log:
    def __init__(self, path):
        self.f = open(path, "a", buffering=1)
        self.lock = threading.Lock()

    def line(self, text):
        with self.lock:
            self.f.write("{}  {}\n".format(stamp(), text))
            self.f.flush()
            os.fsync(self.f.fileno())

    def block(self, title, body):
        with self.lock:
            self.f.write("{}  {}\n".format(stamp(), title))
            for ln in body.splitlines():
                self.f.write("    " + ln + "\n")
            self.f.flush()
            os.fsync(self.f.fileno())


def parse_uptime(text):
    m = re.search(r"Uptime:\s*(?:(\d+)d\s*)?(?:(\d+)h\s*)?(?:(\d+)m\s*)?(\d+)s", text)
    if not m:
        return None
    d, h, mi, s = (int(x or 0) for x in m.groups())
    return ((d * 24 + h) * 60 + mi) * 60 + s


def update_checked(out):
    """`update check` reached the release list and read it: it names the
    installed version, or (a board no release lists yet) says there is none
    for it, which takes the same HTTPS fetch and signature check. A final build
    before the first milestone is published reads a stable list that is not
    there yet and says so: the fetch reached the server, so that counts too."""
    return ("Installed" in out or "No release listed for this board" in out
            or "No stable release has been published yet" in out)


def num(pattern, text):
    m = re.search(pattern, text)
    return int(m.group(1)) if m else None


def longest_hold(pss):
    """The longest any task held a core, from `ps -s`: milliseconds, and its line."""
    m = re.search(r"Longest without yielding[^\n]*\n\s*([\d.]+)\s*ms\s+([^\n]*)", pss)
    if not m:
        return None, ""
    return float(m.group(1)), m.group(2).strip()


class Stats:
    """Ranges and pass counts, for the END line."""

    def __init__(self):
        self.lo = {}
        self.hi = {}
        self.ok = {}
        self.bad = {}
        self.lock = threading.Lock()

    def see(self, name, v):
        if v is None:
            return
        self.lo[name] = min(self.lo.get(name, v), v)
        self.hi[name] = max(self.hi.get(name, v), v)

    def result(self, name, ok):
        with self.lock:
            d = self.ok if ok else self.bad
            d[name] = d.get(name, 0) + 1

    def summary(self):
        out = ["{} {:g}..{:g}".format(k, self.lo[k], self.hi[k]) for k in sorted(self.lo)]
        acts = sorted(set(self.ok) | set(self.bad))
        if acts:
            out.append("passed " + ", ".join(
                "{} {}/{}".format(a, self.ok.get(a, 0), self.ok.get(a, 0) + self.bad.get(a, 0))
                for a in acts))
        return "; ".join(out)


class SshLoad(threading.Thread):
    """SSH sessions opened and closed against the board, in the background.

    Each session runs a few commands, often htop for a few seconds, then exits;
    now and then two run at once. A session whose output never shows what its
    commands print is logged as SSH FAIL with the end of it. Paused while
    `quiet` is set (Wi-Fi going down and coming back)."""

    def __init__(self, soak, target, key, known_hosts, every):
        super().__init__(daemon=True)
        self.soak = soak
        self.target = target
        self.key = key
        self.kh = known_hosts
        self.every = every
        self.quiet = threading.Event()
        self.done = threading.Event()

    def argv(self):
        a = ["ssh", "-tt", "-o", "BatchMode=yes", "-o", "ConnectTimeout=15",
             "-o", "ServerAliveInterval=15", "-o", "IdentitiesOnly=yes",
             "-o", "StrictHostKeyChecking=accept-new"]
        if self.key:
            a += ["-i", self.key]
        if self.kh:
            a += ["-o", "UserKnownHostsFile=" + self.kh]
        return a + [self.target]

    def session(self, n):
        p = subprocess.Popen(self.argv(), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT)
        out = bytearray()

        def reader():
            while True:
                b = p.stdout.read1(4096)
                if not b:
                    break
                out.extend(b)
        t = threading.Thread(target=reader, daemon=True)
        t.start()

        def put(data, pause):
            try:
                p.stdin.write(data)
                p.stdin.flush()
            except (BrokenPipeError, OSError):
                pass
            time.sleep(pause)

        time.sleep(5)                          # key exchange and login
        put(b"ls /\r", 1.5)
        put(b"ps\r", 1.5)
        put(b"help files\r", 1.5)
        if random.random() < 0.6:
            put(b"htop\r", random.uniform(3, 8))
            put(b"q", 1.5)
            put(b"\x03", 0.5)                  # a 'q' left at the prompt if htop did not start
        put(b"meminfo\r", 2)
        put(b"exit\r", 2)
        try:
            p.wait(timeout=20)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()
        t.join(2)
        text = devsmoke.ANSI.sub(b"", bytes(out)).decode("utf-8", "replace")
        ok = "Total" in text and "PID" in text
        if self.quiet.is_set():
            return                             # Wi-Fi went down under it: not a verdict
        self.soak.stats.result("ssh", ok)
        if not ok:
            self.soak.log.block("SSH FAIL  session {} (exit {})".format(n, p.returncode), text[-1200:])

    def run(self):
        n = 0
        while not self.done.wait(random.uniform(self.every * 0.5, self.every * 1.5)):
            if self.quiet.is_set():
                continue
            n += 1
            if random.random() < 0.25:
                both = [threading.Thread(target=self.session, args=(n,)),
                        threading.Thread(target=self.session, args=(n + 1,))]
                n += 1
                for t in both:
                    t.start()
                for t in both:
                    t.join()
            else:
                self.session(n)


class Soak:
    def __init__(self, args):
        self.a = args
        self.log = Log(args.log)
        self.board = Slow(args.port)
        self.board.user = args.user
        self.board.password = os.environ.get("RPC_PASSWORD") if args.user else None
        self.last_up = None
        self.seen = set()
        self.full_noted = False
        self.stats = Stats()
        self.features = []
        self.installed = set()
        self.reinstall = None
        self.hold_noted = 0.0
        self.ssh = None
        self.resets = 0

    def connect(self):
        self.board.close()
        self.board.open(tries=120)
        self.board.wake()
        # A board asking for a login is answered here when --user was given.
        self.board.ser.write(b"\r")
        self.board.ser.flush()
        self.board.collect(15, 0.8)

    def cmd(self, c, wait=20.0, yes=False):
        """Run one command; reconnect once if the port went away under it."""
        for attempt in (0, 1):
            try:
                out = self.board.send(c, wait=wait, yes=yes)
                if c not in ("logdump",) and re.search(r"^\[!\].*(is not a command|unknown option)",
                                                      out[:400], re.M):
                    self.log.line("SOAK ERROR  the board does not take '{}': {}".format(
                        c, out.strip().splitlines()[-1][:120]))
                if self.board.stuck:
                    self.log.block("STUCK  '{}' did not return to the prompt in {:.0f} s".format(c, wait),
                                   out[-1500:])
                    if not self.board.unstick():
                        self.log.line("STUCK  Ctrl+C did not bring a prompt back")
                return out
            except (OSError, serial.SerialException):
                if attempt:
                    raise
                time.sleep(5)
                self.connect()
        return ""

    # --- sampling -----------------------------------------------------------

    def sample(self):
        up_t = self.cmd("uptime", 15)
        if re.search(r"(?i)password|login:|username", up_t) and "Uptime" not in up_t:
            self.log.line("LOGIN  the board is asking for a password; stopping")
            return False
        up = parse_uptime(up_t)
        mem = self.cmd("meminfo -v" if self.a.load else "meminfo", 15)
        df = self.cmd("df", 15)
        ps = self.cmd("ps", 15)
        pss = self.cmd("ps -s", 15) if self.a.load else ""

        free = num(r"Free\s*:\s*(\d+)\s*KB", mem)
        big = num(r"Largest block\s*:\s*(\d+)\s*KB", mem)
        fsfree = num(r"Free\s*:\s*(\d+)\s*KB", df)
        fsuse = num(r"\((\d+)%\)", df)
        tasks = num(r"(\d+)\s+tasks", ps)
        cpu = num(r"CPU\s+(\d+)%", ps)
        done = len(re.findall(r"^\s*\d+\s+\S+\s+done\b", ps, re.M))
        hold, hold_at = longest_hold(pss)

        if self.last_up is not None and up is not None and up < self.last_up:
            self.resets += 1
            self.log.line("RESET  uptime {}s -> {}s".format(self.last_up, up))
            self.log.block("logdump after the reset:", self.cmd("logdump", 30))
            self.log.block("crash report:", self.cmd("cat /os/crash.log", 30)[-2500:])
            self.hold_noted = 0.0
        if up is not None:
            self.last_up = up

        if fsfree == 0 and not self.full_noted:
            self.full_noted = True
            self.log.line("FS FULL  df reports 0 KB free. Nothing is being removed.")
            self.log.block("df:", df)
            self.log.block("ls /os:", self.cmd("ls /os", 15))
        elif fsfree:
            self.full_noted = False

        for k, v in (("heap_free_kb", free), ("largest_kb", big), ("tasks", tasks),
                     ("done_tasks", done), ("fs_free_kb", fsfree), ("hold_ms", hold)):
            self.stats.see(k, v)
        self.log.line("up={}s heap_free={}KB largest={}KB fs_free={}KB fs_used={}% "
                      "tasks={} done={} cpu={}%{}".format(
                          up, free, big, fsfree, fsuse, tasks, done, cpu,
                          " hold={:.0f}ms".format(hold) if hold is not None else ""))
        if (hold is not None and self.a.hold_alarm and hold > self.a.hold_alarm
                and hold > self.hold_noted):
            self.hold_noted = hold
            self.log.block("SLOW  a task held a core for {:.0f} ms: {}".format(hold, hold_at), pss)

        ld = self.cmd("logdump", 30)
        for ln in ld.splitlines():
            # A board no release lists yet says so at every update check; not news.
            if "[!]" in ln and ln not in self.seen and "No release listed for this board" not in ln:
                self.seen.add(ln)
                self.log.line("NEW [!]  " + ln.strip())
        return True

    def https_check(self):
        if self.features and "wifi" not in self.features:
            return
        status = self.cmd("wifi status", 15)
        if re.search(r"(?i)radio\s*:\s*off|not connected|disconnected", status):
            if not self.a.ssid:
                self.log.line("NO WIFI  the radio is off and no --ssid was given")
                return
            out = self.cmd("wifi connect " + self.a.ssid, 60)
            if "Connected" not in out:
                self.log.line("NO WIFI  could not join '{}'".format(self.a.ssid))
                return
        mem = self.cmd("meminfo", 15)
        free = num(r"Free\s*:\s*(\d+)\s*KB", mem)
        out = self.cmd("update check", 90)
        ok = update_checked(out)
        self.stats.result("https", ok)
        if ok:
            self.log.line("HTTPS ok  (heap free before: {} KB)".format(free))
        else:
            self.log.block("NO HTTPS  heap free before: {} KB".format(free), out[-800:])

    # --- load ---------------------------------------------------------------

    def setup_load(self):
        pl = self.cmd("pkg list", 15)
        self.installed = set(re.findall(r"^\s*([\w-]+)\s+\d+\.\d+", pl, re.M))
        wasm = set(re.findall(r"^\s*([\w-]+)\s+\S+\s+WebAssembly", pl, re.M))
        if "soak" not in self.cmd("ls /", 10):
            self.cmd("mkdir /soak", 10)
        # A package to reinstall: a copy of one already installed, kept in /soak.
        for name in ("calc", "greet", "tuidemo", "htop", "hello", "hello-rs"):
            if name not in self.installed:
                continue
            f = name + (".wasm" if name in wasm else ".app")
            self.cmd("cp /os/pkg/{0} /soak/{0}".format(f), 15)
            if f in self.cmd("ls /soak", 10):
                self.reinstall = f
                break
        self.log.line("LOAD  features: {}; packages: {}; reinstalls {}".format(
            " ".join(self.features), " ".join(sorted(self.installed)) or "none", self.reinstall))

    def act_help(self):
        c = random.choice(["help", "help files", "help -s memory", "help ls", "help network",
                           "apropos delete", "help -a"])
        out = self.cmd(c, 30)
        return bool(out) and not self.board.stuck and "not a command" not in out

    def act_shell(self):
        c = random.choice(["tree /os", "ps", "meminfo", "history", "df", "ls -l /", "iostat",
                           "ver", "apps", "echo one two | wc -w"])
        out = self.cmd(c, 30)
        return not self.board.stuck and "not a command" not in out

    def act_files(self):
        # A redirect keeps at most 2047 bytes (shell.cpp, PIPE_BUF), so the file is
        # made once that way and then copied: eight copies, each compared with the
        # original by lines, words and bytes (the shell has no checksum command).
        said = [self.cmd("help -a > /soak/blob", 30)]
        a = self.cmd("wc /soak/blob", 15).split()[:3]
        ok = len(a) == 3 and a[2].isdigit() and int(a[2]) > 0
        for i in range(8):
            said.append(self.cmd("cp /soak/blob /soak/blob.{}".format(i), 60))
            raw = self.board.last_raw
            b = self.cmd("wc /soak/blob.{}".format(i), 15).split()[:3]
            if b != a:
                ok = False
                said.append("copy {} reads {}, the original {}".format(i, b, a))
                # Was it the filesystem, or the line as it arrived? The echo
                # says what the shell received; ls and history what it did.
                self.log.block("COPY MISSING  blob.{}: the cp line as the console showed it, then ls and history".format(i),
                               repr(raw[-400:]) + "\n" + self.cmd("ls /soak", 15) + "\n" +
                               self.cmd("ls /", 15) + "\n" + "\n".join(self.cmd("history", 15).splitlines()[-12:]))
        said.append(self.cmd("rm /soak/blob.0 /soak/blob.1 /soak/blob.2 /soak/blob.3", 30))
        said.append(self.cmd("rm /soak/blob.4 /soak/blob.5 /soak/blob.6 /soak/blob.7 /soak/blob", 30))
        if not ok:
            self.log.block("FAIL  files; what the steps said:", "\n".join(x for x in said if x)[-800:])
        return ok

    def back_to_prompt(self, what):
        b = self.board
        b.ser.write(b"\r")
        b.ser.flush()
        seen = b.collect(15, 0.8)
        if b.stuck:
            self.log.block("STUCK  {} did not return to the prompt; the screen's last text:".format(what),
                           seen[-600:])
            if not b.unstick():
                self.log.line("STUCK  still no prompt after Escape, y, Ctrl+X and Ctrl+C")
            return False
        return True

    def act_fullscreen(self):
        apps = [x for x in ("htop", "tuidemo") if x in self.installed] + ["edit"]
        app = random.choice(apps)
        b = self.board
        b.ser.reset_input_buffer()
        saved = True
        if app == "edit":
            # The note gains a line an edit; started over well before the editor's
            # 400-line limit, where a newline is refused and the run would test
            # only a full file.
            self.edits = getattr(self, "edits", 0) + 1
            if self.edits % 150 == 1:
                self.cmd("rm /soak/note.txt", 15)
            mark = "soak line {}".format(int(time.time()))
            b.type("edit /soak/note.txt\r")
            b.keys(b"", 2)
            b.type(mark + "\r", gap=0.02)
            b.ser.reset_input_buffer()
            b.keys(b"\x13", 1.5)           # Ctrl+S
            shown = devsmoke.ANSI.sub(b"", b.ser.read(65536)).decode("utf-8", "replace")
            b.keys(b"\x18", 1.0)           # Ctrl+X
            b.keys(b"\x18", 1.0)           # again, should a failed save have left it unsaved
            # Whether it saved is read from the file, not the screen: the screen
            # is sent as a diff, so "saved 399 lines" over "saved 398 lines"
            # arrives as "9" and the word is never on the wire.
            if not self.back_to_prompt(app):
                return False
            # The OS's grep prints a match as "<line>: <text>"; the command echoed
            # back has the mark too, but no line number in front of it.
            found = self.cmd("grep '{}' /soak/note.txt".format(mark), 15)
            if not re.search(r"\d+:\s*" + re.escape(mark), found):
                self.log.block("FAIL  edit: the line typed is not in the file after Ctrl+S; "
                               "the screen said, then grep:", shown[-300:] + "\n" + found[-200:])
                saved = False
        else:
            b.type(app + "\r")
            b.keys(b"", random.uniform(3, 8))
            b.keys(b"q" if app == "htop" else CTRL_C, 1.0)
            return self.back_to_prompt(app)
        # An edit that did not save is a failed step, not only a logged one: the
        # summary said "fullscreen 31/31" over a run where every edit failed.
        return saved

    def act_tabs(self):
        b = self.board
        b.ser.reset_input_buffer()
        b.type("tabs\r")
        b.keys(b"", 2)
        b.keys(CTRL_B + b"c", 1.5)          # a second tab
        b.type("tree /os ; ps ; help -a\r")
        b.keys(b"", 4)
        b.keys(CTRL_B + b"n", 1.0)          # back to the first
        b.type("meminfo\r")
        b.keys(b"", 1.5)
        b.keys(CTRL_B + b"n", 1.0)
        b.keys(CTRL_B + b"x", 1.0)          # close the second
        b.keys(b"y", 1.0)
        b.keys(CTRL_B + b"d", 1.0)          # leave
        b.keys(b"y", 1.0)
        b.keys(CTRL_C, 0.5)                 # a 'y' nobody asked for, left at the prompt
        return self.back_to_prompt("tabs")

    def act_reinstall(self):
        if not self.reinstall:
            return None
        out = self.cmd("sudo pkg install /soak/{}".format(self.reinstall), 90, yes=True)
        ok = bool(re.search(r"(?i)installed|updated|already", out))
        if not ok:
            self.log.block("FAIL  reinstall {}".format(self.reinstall), out[-600:])
        return ok

    def act_net(self):
        c = random.choice(["pkg update", "update check"])
        out = self.cmd(c, 90)
        ok = update_checked(out) if c == "update check" else bool(
            re.search(r"(?i)packages|index|up to date", out)) and "rror" not in out
        if not ok:
            self.log.block("FAIL  {}".format(c), out[-800:])
        return ok

    def act_rejoin(self):
        """Wi-Fi down and up again, then an HTTPS request at once: the first
        request after a join, the one that used to fail now and then."""
        if self.ssh:
            self.ssh.quiet.set()
            time.sleep(1)
        try:
            self.cmd("wifi off", 30)
            time.sleep(random.uniform(1, 5))
            out = self.cmd("wifi connect {} ; update check".format(self.a.ssid), 120)
            ok = update_checked(out)
            self.stats.result("join+https", ok)
            if ok:
                self.log.line("JOIN+HTTPS ok")
            else:
                ld = self.cmd("logdump", 30)
                self.log.block("JOIN+HTTPS FAIL", out[-1200:] + "\n-- logdump tail --\n" +
                               "\n".join(ld.splitlines()[-12:]))
            return None                        # counted above, under its own name
        finally:
            if self.ssh:
                time.sleep(3)
                self.ssh.quiet.clear()

    def load_round(self):
        acts = [("help", self.act_help, 3), ("shell", self.act_shell, 4), ("files", self.act_files, 2),
                ("fullscreen", self.act_fullscreen, 3), ("reinstall", self.act_reinstall, 1)]
        if "tabs" in self.features:
            acts.append(("tabs", self.act_tabs, 2))
        if "wifi" in self.features and self.a.ssid:
            acts.append(("net", self.act_net, 1))
            acts.append(("rejoin", self.act_rejoin, 1))
        name, fn, _ = random.choices(acts, weights=[w for _, _, w in acts])[0]
        try:
            ok = fn()
        except (OSError, serial.SerialException):
            raise
        except Exception as exc:               # a bug in this script, not the board
            self.log.line("SOAK ERROR  {} raised {!r}".format(name, exc))
            return
        if ok is not None:
            self.stats.result(name, ok)

    # --- the run ------------------------------------------------------------

    def finish(self, why):
        if self.ssh:
            self.ssh.done.set()
        self.log.line("END  {}; resets {}; {}".format(why, self.resets, self.stats.summary()))

    def run(self):
        # Stopped early (SIGTERM, or Ctrl+C): say so in the log rather than just stopping.
        def stop(signum, _frame):
            self.finish("stopped early (signal %d)" % signum)
            sys.exit(0)
        signal.signal(signal.SIGTERM, stop)
        signal.signal(signal.SIGINT, stop)
        self.connect()
        t0 = time.time()
        end = t0 + self.a.hours * 3600
        next_check = t0 + 60
        next_sample = t0
        self.log.line("START  port={} interval={}s hours={} check-every={}s load={}".format(
            self.a.port, self.a.interval, self.a.hours, self.a.check_every, self.a.load))
        ver = self.cmd("version", 15)
        self.log.block("version:", ver)
        m = re.search(r"Features:\s*(.*)", ver)
        self.features = (m.group(1) if m else "").split()
        # What the ring already held is old news: only lines added from here are reported.
        self.seen.update(ln for ln in self.cmd("logdump", 30).splitlines() if "[!]" in ln)
        if self.a.load:
            self.setup_load()
            if self.a.ssh:
                self.ssh = SshLoad(self, self.a.ssh, self.a.ssh_key, self.a.ssh_known_hosts,
                                   self.a.ssh_every)
                self.ssh.start()
        while time.time() < end:
            try:
                if time.time() >= next_sample:
                    if not self.sample():
                        self.finish("the console asked for a login")
                        return 2
                    next_sample = time.time() + self.a.interval
                if time.time() >= next_check:
                    self.https_check()
                    next_check = time.time() + self.a.check_every
                if self.a.load:
                    self.load_round()
                    time.sleep(random.uniform(1, self.a.pause))
                else:
                    time.sleep(max(0, min(next_sample, next_check) - time.time()))
            except (OSError, serial.SerialException) as exc:
                self.log.line("PORT  {}; reconnecting".format(exc))
                try:
                    self.connect()
                except SystemExit as e:
                    self.log.line("PORT  gave up: {}".format(e))
                    self.finish("the port went away")
                    return 3
        self.finish("{} hours elapsed".format(self.a.hours))
        return 0


# --- every board at once ----------------------------------------------------

PROBLEMS = ("RESET", "STUCK", "FAIL", "NO HTTPS", "SLOW", "NO WIFI", "LOGIN", "PORT", "SOAK ERROR", "SSH FAIL",
            "JOIN+HTTPS FAIL")


def read_log(path):
    """What a soak log says so far: the last sample, problem counts, the END line."""
    res = {"last": None, "counts": {}, "end": None, "start": None, "https_ok": 0}
    try:
        f = open(path, errors="replace")
    except OSError:
        return res
    with f:
        for line in f:
            if line.startswith("    ") or len(line) < 21:
                continue
            body = line[21:].rstrip("\n")
            ts = line[:19]
            if body.startswith("START"):
                res["start"] = ts
            elif body.startswith("up="):
                res["last"] = body
            elif body.startswith("END"):
                res["end"] = body[3:].strip()
            elif body.startswith("HTTPS ok") or body.startswith("JOIN+HTTPS ok"):
                res["https_ok"] += 1
            else:
                for p in PROBLEMS:
                    if body.startswith(p):
                        key = "FAIL" if p in ("JOIN+HTTPS FAIL", "SSH FAIL") else p
                        res["counts"][key] = res["counts"].get(key, 0) + 1
                        break
    return res


def field(sample, name):
    m = re.search(r"\b%s=(\S+)" % re.escape(name), sample or "")
    return m.group(1) if m else "-"


def status_rows(runs):
    rows = []
    for r in runs:
        info = read_log(r["log"])
        alive = r["proc"].poll() is None
        probs = " ".join("%s %d" % (k, v) for k, v in sorted(info["counts"].items())) or "none"
        rows.append((r["board"], r["serial"], "running" if alive else "exit %s" % r["proc"].returncode,
                     field(info["last"], "up"), field(info["last"], "heap_free"), field(info["last"], "largest"),
                     info["https_ok"], probs))
    return rows


def end_rows(runs):
    rows = []
    for r in runs:
        info = read_log(r["log"])
        end = info["end"] or "no END line (exit %s)" % r["proc"].returncode
        why = end.split(";")[0]
        resets = re.search(r"resets (\d+)", end)
        heap = re.search(r"heap_free_kb ([\d.]+\.\.[\d.]+)", end)
        big = re.search(r"largest_kb ([\d.]+\.\.[\d.]+)", end)
        probs = " ".join("%s %d" % (k, v) for k, v in sorted(info["counts"].items())) or "none"
        rows.append((r["board"], r["serial"], why, resets.group(1) if resets else "-",
                     heap.group(1) if heap else "-", big.group(1) if big else "-", info["https_ok"], probs))
    return rows


def run_all(a):
    """--all: one soak per attached board, a running summary, an END table."""
    import boards as B
    sys.stdout.reconfigure(line_buffering=True)     # a summary is read as it comes, often from a file
    cfg = B.load_config(B.config_path(a.config))
    owner = B.owner_of(a.owner)
    B.ensure_pyserial(cfg)
    names = B.by_id_names()
    d = B.lock_dir(cfg)
    secrets_ = B.passwords(cfg)
    os.makedirs(a.log_dir, exist_ok=True)
    runs, left_out = [], []
    minutes = int(a.hours * 60) + 30
    for b in cfg["board"]:
        port = B.console_for(b["serial"], names)
        why = None
        if b["serial"] in a.exclude or b["board"] in a.exclude:
            why = "--exclude"
        elif b.get("soak") is False:
            why = "soak = false in the config"
        elif b.get("v2") is False:
            why = "not running v2"
        elif not port:
            why = "not attached"
        else:
            why = B.busy(d, b, port, owner)
        if not why:
            ok, got = B.claim(d, b["serial"], owner, minutes)
            why = None if ok else "claimed by " + B.describe_claim(got)
        if why:
            left_out.append((b["board"], b["serial"], why))
            continue
        log = os.path.join(a.log_dir, "%s-%s.log" % (b["board"], b["serial"].replace(":", "")))
        cmd = [sys.executable, os.path.abspath(__file__), "--port", port, "--log", log,
               "--hours", str(a.hours), "--interval", str(a.interval), "--check-every", str(a.check_every),
               "--pause", str(a.pause), "--hold-alarm", str(a.hold_alarm)]
        if a.load:
            cmd.append("--load")
        if b.get("user"):
            cmd += ["--user", b["user"]]
        if b.get("ssid") and b["board"] in ("pico_w", "pico2_w"):
            cmd += ["--ssid", b["ssid"]]
        env = dict(os.environ)
        env.pop("RPC_PASSWORD", None)
        if b.get("password"):
            env["RPC_PASSWORD"] = b["password"]
        # The child's own output (a crash, a usage error) to a file beside its log: a
        # pipe nobody reads for days would fill and stop it.
        out = open(log + ".out", "w")
        proc = subprocess.Popen(cmd, env=env, stdout=out, stderr=subprocess.STDOUT)
        out.close()
        runs.append({"board": b["board"], "serial": b["serial"], "log": log, "proc": proc})
        print("soak  %-8s %s  %s  log %s" % (b["board"], b["serial"], port, log))
    for board, serial_, why in left_out:
        print("left  %-8s %s  %s" % (board, serial_, why))
    if not runs:
        print("soak --all: no board to run on")
        return 1

    def drain():
        # A child's own output (a crash, a usage error) is short; passed through, passwords blanked.
        for r in runs:
            if r["proc"].poll() is not None and not r.get("drained"):
                r["drained"] = True
                try:
                    text = open(r["log"] + ".out", errors="replace").read().strip()
                except OSError:
                    text = ""
                if text:
                    print("[%s] %s" % (r["board"], B.redact(text, secrets_)[-2000:]))
    stopping = []

    def stop(signum, _frame):
        stopping.append(signum)
        for r in runs:
            if r["proc"].poll() is None:
                r["proc"].send_signal(signal.SIGTERM)
    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    heads = ("board", "serial", "state", "up", "heap", "largest", "https ok", "problems")
    next_summary = time.time() + a.summary_every
    try:
        while any(r["proc"].poll() is None for r in runs):
            time.sleep(2)
            drain()
            if time.time() >= next_summary and not stopping:
                next_summary = time.time() + a.summary_every
                print("\n" + stamp())
                print("\n".join(B.table(status_rows(runs), heads)))
                sys.stdout.flush()
        drain()
    finally:
        for r in runs:
            if r["proc"].poll() is None:
                r["proc"].send_signal(signal.SIGTERM)
                try:
                    r["proc"].wait(30)
                except subprocess.TimeoutExpired:
                    r["proc"].kill()
            B.release(d, r["serial"], owner)
    print("\nEND  " + stamp())
    print("\n".join(B.table(end_rows(runs), ("board", "serial", "end", "resets", "heap KB", "largest KB",
                                              "https ok", "problems"))))
    bad = any(info["counts"].get("RESET") for info in (read_log(r["log"]) for r in runs))
    return 1 if bad or any(r["proc"].returncode not in (0, None) for r in runs) else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--all", action="store_true", help="every board in the board config, each in its own process")
    ap.add_argument("--exclude", action="append", default=[], help="with --all: a serial or type to leave out")
    ap.add_argument("--log-dir", default="soak-logs", help="with --all: where each board's log goes")
    ap.add_argument("--config", help="with --all: the board config (tools/boards.py)")
    ap.add_argument("--owner", help="with --all: who claims the boards (default $RPC_CLAIM_OWNER)")
    ap.add_argument("--summary-every", type=float, default=600.0,
                    help="with --all: seconds between the running summaries")
    ap.add_argument("--port", default="/dev/ttyACM0")
    ap.add_argument("--log", default="soak.log")
    ap.add_argument("--hours", type=float, default=72.0)
    ap.add_argument("--interval", type=int, default=300, help="seconds between samples")
    ap.add_argument("--check-every", type=int, default=3600,
                    help="seconds between HTTPS requests")
    ap.add_argument("--ssid", default="",
                    help="a saved network to join for the HTTPS check (none: use what is up)")
    ap.add_argument("--user", help="the account to sign in as when the console asks; "
                    "its password from $RPC_PASSWORD (it answers sudo too)")
    ap.add_argument("--load", action="store_true", help="use the board between samples (see above)")
    ap.add_argument("--pause", type=float, default=8.0,
                    help="with --load, the longest pause between actions, in seconds")
    ap.add_argument("--hold-alarm", type=float, default=2000.0,
                    help="with --load, log a core held longer than this many ms (0: never)")
    ap.add_argument("--ssh", help="with --load, user@host to open SSH sessions to")
    ap.add_argument("--ssh-key", help="private key for --ssh")
    ap.add_argument("--ssh-known-hosts", help="known_hosts file for --ssh (a new key is accepted)")
    ap.add_argument("--ssh-every", type=float, default=90.0, help="seconds between SSH sessions")
    args = ap.parse_args()
    if args.all:
        return run_all(args)
    if serial is None:
        sys.exit("soak needs pyserial: pip install pyserial")
    return Soak(args).run()


if __name__ == "__main__":
    sys.exit(main())
