#!/usr/bin/env bash
# A git worktree that builds, in one command.
#
#   tools/worktree.sh <branch>                 .claude/worktrees/<branch>, a new branch from main
#   tools/worktree.sh <branch> <path>          somewhere else
#   tools/worktree.sh <branch> <path> --from <ref>   branch from <ref> instead of main
#   tools/worktree.sh --setup [<path>]         make an existing worktree build-ready (default: .)
#
# A fresh worktree has the source and nothing else: the Pico SDK (sdk/), littlefs
# (littlefs/) and the picotool the SDK needs are untracked checkouts in the main
# one, so ./build.sh in a new worktree stops at "pico-sdk not found", or fetches
# picotool from the network once per board. This links all three to the main
# checkout's copies:
#
#   sdk, littlefs                        -> <main>/sdk, <main>/littlefs
#   loader-spike/build/_deps/picotool    -> the main checkout's picotool (build.sh looks there)
#
# The build also reads two repositories BESIDE this one: ../RPCortex-repo (the
# package index baked into the Pico 2 images) and ../rpcortex-studio (the host
# suites' rpc_tools and web_link_js, and tools/pretest.py). Where the worktree's
# parent has neither, they are linked to the ones beside the main checkout. One
# that is already there is left alone and named, so a worktree is best given a
# directory of its own: <dir>/RPCortex-v2.
#
# Links are absolute and made only where nothing is in the way; nothing that is
# already there is replaced. Running it twice is harmless.

set -euo pipefail

usage() { sed -n '2,8p' "$0" | sed 's/^# \{0,1\}//'; exit "${1:-0}"; }

# The main checkout: the one whose .git the worktrees share.
main_of() {
    local common
    common=$(git -C "$1" rev-parse --path-format=absolute --git-common-dir)
    dirname "$common"
}

link() {     # link <target> <name>: made only when <name> is not there at all
    local target=$1 name=$2
    if [ -L "$name" ] || [ -e "$name" ]; then
        if [ "$(readlink -f "$name")" = "$(readlink -f "$target")" ]; then
            echo "  ok      $name"
        else
            echo "  kept    $name  (already there, not linked: $(readlink -f "$name"))"
        fi
        return
    fi
    if [ ! -e "$target" ]; then
        echo "  MISSING $name  (the main checkout has no $target)"
        return 1
    fi
    mkdir -p "$(dirname "$name")"
    ln -s "$target" "$name"
    echo "  linked  $name -> $target"
}

setup() {
    local wt main bad=0 pt=""
    wt=$(cd "$1" && git rev-parse --show-toplevel)
    main=$(main_of "$wt")
    echo "$wt  (main checkout: $main)"
    if [ "$wt" = "$main" ]; then
        echo "  this is the main checkout; nothing to link"
        return 0
    fi
    link "$main/sdk" "$wt/sdk" || bad=1
    link "$main/littlefs" "$wt/littlefs" || bad=1
    # The SDK wants picotool 2.3.0 and the system one is older; build.sh uses a
    # copy an earlier build fetched, from these places. A real directory with the
    # link inside it, never a link named loader-spike/build: .gitignore's
    # "loader-spike/build/" does not match a link, which would then be committable.
    for d in "$main"/loader-spike/build*/_deps/picotool "$main"/os/build_*/_deps/picotool; do
        [ -x "$d/picotool" ] && pt="$d" && break
    done
    if [ -n "$pt" ]; then
        link "$pt" "$wt/loader-spike/build/_deps/picotool" || bad=1
    else
        echo "  note    no picotool in the main checkout yet: the first build fetches one"
    fi
    # The neighbours. Linked only where the parent has none.
    local parent mparent r
    parent=$(dirname "$wt")
    mparent=$(dirname "$main")
    for r in RPCortex-repo rpcortex-studio; do
        if [ -e "$mparent/$r" ]; then
            link "$mparent/$r" "$parent/$r" || true
        else
            echo "  note    no $r beside the main checkout; the build uses its fallback"
        fi
    done
    [ "$bad" -eq 0 ] && echo "  ready: ./check --quick" || { echo "  NOT ready (see MISSING above)"; return 1; }
}

case "${1:-}" in
    ""|-h|--help) usage 0 ;;
    --setup) setup "${2:-.}"; exit $? ;;
    -*) echo "unknown option: $1" >&2; usage 1 ;;
esac

branch=$1; shift
path=""; from=main
while [ $# -gt 0 ]; do
    case "$1" in
        --from) from=${2:?--from needs a ref}; shift 2 ;;
        -*) echo "unknown option: $1" >&2; usage 1 ;;
        *) [ -z "$path" ] || usage 1; path=$1; shift ;;
    esac
done
here=$(cd "$(dirname "$0")/.." && pwd)
main=$(main_of "$here")
[ -n "$path" ] || path="$main/.claude/worktrees/$branch"
if git -C "$main" show-ref --verify --quiet "refs/heads/$branch"; then
    echo "branch $branch exists; checking it out at $path"
    git -C "$main" worktree add "$path" "$branch"
else
    git -C "$main" worktree add -b "$branch" "$path" "$from"
fi
setup "$path"
