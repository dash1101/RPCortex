# Contributing to RPCortex

RPCortex is built by one person, [dash1101](https://github.com/dash1101), and
help is welcome: a bug report with good steps, a package, a test on a board, a
fix. This page says where each kind of help goes and what makes a change easy to
take in.

## The licence first

RPCortex is source-available, not open source ([LICENSE](LICENSE)). Contributions
are accepted under its section 5: whoever submits one gives the author a
permanent, royalty-free right to use, change and distribute it as part of
RPCortex, and confirms it is theirs to give. Code copied from elsewhere needs a
licence that allows that, and a note saying where it came from. Reusing RPCortex
itself in another project needs written permission (support@phylaxlabs.app).

## Where things go

| What | Where |
|---|---|
| A bug in the OS, a command or a package built in this tree | [Issues](https://github.com/dash1101/RPCortex/issues/new/choose), the bug form |
| An idea | Issues, the feature form; the [roadmap](https://rpc.phylaxlabs.app/roadmap) has what is planned |
| A question | [Discord](https://discord.gg/hcEWwSNDBa) |
| A security problem | Email, never an issue: [SECURITY.md](SECURITY.md) |
| `rpc`, the desktop app, the browser tool, Android | [rpcortex-studio](https://github.com/dash1101/rpcortex-studio) |
| The package index, or a v1 (MicroPython) package | [RPCortex-repo](https://github.com/dash1101/RPCortex-repo) |

Package sources live in this repository (`os/apps/`); the built `.app` files and
the index devices read live in RPCortex-repo.

## Helping without code

- **Run a release on a board** and report what broke. `releases/boards.json` says
  which build was last run on each board; the ESP32-S3 has had the least time.
- **Write a package.** [PACKAGES.md](PACKAGES.md) starts from the smallest one
  that works. A package needs no firmware release and is the right home for most
  new commands.
- **Fix a doc** that was wrong or unclear when it was needed.

## Changing the code

[AGENTS.md](AGENTS.md) holds the rules that are not visible from the code; nearly
every one is a bug that already happened. Reading section 4 before touching the
scheduler, networking, the filesystem or sudo saves a lot of back and forth.

For anything larger than a fix, an issue first is worth it, and especially
for:

- the package ABI (`os/include/rpc_app.h`, `os/api.cpp`), which is append-only;
- the link protocol ([LINK.md](LINK.md)), which RPCortex Studio speaks too;
- the flash layout, the update path, release signing, the sandbox or anything
  else in [SECURITY.md](SECURITY.md)'s scope.

### Building and proving a change

```
./build.sh pico2_w           one board, then every host suite
./build.sh                   every board
./check                      every published image, the host suites and the room left
os/host/run_all.sh <words>   only the host suites with those words in their names
```

The SDK and littlefs are cloned into the tree as `sdk/` and `littlefs/`, at pinned
versions (README.md, "Building from source", and `.github/workflows/ci.yml`). Logic belongs in `os/core/`, which has no
hardware headers and is compiled by the host suites with ASan and UBSan, so it
can be proven without a board. [TESTING.md](TESTING.md) says what each suite
covers and what only a board can show. Anything that could not be run on
hardware is marked `DEVICE-UNCONFIRMED` in a comment beside it, rather than left
to look tested.

`build.sh` refuses an image that does not fit its board's firmware slot and
prints the headroom. Every Pico's standard image has only a few KB of its slot
left, so a change that costs flash says what it costs.

### Pull requests

- Against `main`, one change per pull request. CI builds all four Pico boards and
  runs the host suites on every pull request.
- A user-visible change adds a line to `CHANGELOG.md` under `## Unreleased`, in
  one of New, Improved, Fixed, Security, Changed or Known issues
  ([RELEASING.md](RELEASING.md)).
- Commit messages say what changed, in a sentence, led by the area where that
  helps (`storage: a write whose close fails is a failure`). The body says what
  was wrong, how it was found and how the fix was proven.
- Docs and comments are plain reference prose that explains why.
- Every push of `main` is a release, so a merged pull request ships with the next
  one rather than straight away. Its branch is deleted after the merge.

## Conduct

[CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md) applies in issues, pull requests and the
Discord.
