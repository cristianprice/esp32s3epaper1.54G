#!/usr/bin/env bash
# Removes the worktrees and branches of the parallel phases once they are merged into main.
#
#   tools/cleanup_worktrees.sh                 # dry run: print what would be done (default)
#   tools/cleanup_worktrees.sh --run           # do it (local worktrees and branches only)
#   tools/cleanup_worktrees.sh --run --remote  # also delete the merged branches on origin
#   options: --base <ref> (default origin/main), --no-fetch
#
# Run it from the main checkout (~/workspace/esp32s3epaper1.54G), on branch main. A worktree or
# branch is removed only when
#   - its branch is fully merged into <base> (git merge-base --is-ancestor), and
#   - the worktree has no uncommitted or untracked changes, and
#   - it is not the worktree the script runs in.
# Everything else is listed as skipped, with the reason. Nothing is forced: `git worktree
# remove` and `git branch -d` (not -D) refuse anything git itself considers unsafe, so a
# mistake fails instead of losing work. Remote branches are deleted only with --remote.
set -u

RUN=0
REMOTE=0
FETCH=1
BASE=origin/main
while [ $# -gt 0 ]; do
    case "$1" in
        --run) RUN=1 ;;
        --remote) REMOTE=1 ;;
        --no-fetch) FETCH=0 ;;
        --base) BASE=$2; shift ;;
        -h|--help) sed -n '2,17p' "$0"; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done

PROTECTED_BRANCHES="main master"

top=$(git rev-parse --show-toplevel 2>/dev/null) || { echo "not in a git checkout" >&2; exit 2; }
cd "$top" || exit 2
here=$(pwd -P)

# Push and fetch use the desktop keyring agent on the build host (see AGENT_BRIEF.md).
if [ -z "${SSH_AUTH_SOCK:-}" ] && [ -S "/run/user/$(id -u)/gcr/ssh" ]; then
    export SSH_AUTH_SOCK=/run/user/$(id -u)/gcr/ssh
fi

# Run a command with --run (counting failures in FAILED), else only print it (dry run).
do_cmd() {
    if [ "$RUN" -eq 1 ]; then
        echo "+ $*"
        "$@" || { echo "  FAILED: $*" >&2; FAILED=$((FAILED + 1)); }
    else
        echo "$*"
    fi
}
FAILED=0
SKIPPED=0
# Report something left alone, with the reason.
skip() { echo "# skip $1: $2"; SKIPPED=$((SKIPPED + 1)); }

if [ "$FETCH" -eq 1 ]; then
    git fetch --prune origin >/dev/null 2>&1 || echo "# warning: git fetch origin failed; using the refs as they are" >&2
fi
git rev-parse --verify -q "$BASE" >/dev/null || { echo "base ref $BASE not found" >&2; exit 2; }

echo "# base: $BASE = $(git rev-parse --short "$BASE")"
[ "$RUN" -eq 1 ] || echo "# dry run: these commands would run (use --run to execute them)"
echo

merged() { git merge-base --is-ancestor "$1" "$BASE" 2>/dev/null; }
protected() { case " $PROTECTED_BRANCHES " in *" $1 "*) return 0 ;; esac; return 1; }

# 1. worktrees (git worktree list --porcelain: "worktree <path>" then "branch refs/heads/<b>")
DONE_BRANCHES=" "
main_wt=""
wt=""
branch=""
# Handle the worktree entry collected so far ($wt, $branch): remove it if it is safe.
flush_wt() {
    [ -n "$wt" ] || return 0
    if [ -z "$main_wt" ]; then
        main_wt=$wt          # the first entry is the main checkout: never removed
        return 0
    fi
    local p
    p=$(cd "$wt" 2>/dev/null && pwd -P || echo "$wt")
    if [ "$p" = "$here" ]; then
        skip "$wt" "the script runs in it (run it from the main checkout)"
        return 0
    fi
    if [ -z "$branch" ]; then
        skip "$wt" "detached HEAD (no branch)"
        return 0
    fi
    if protected "$branch"; then
        skip "$wt" "branch $branch is protected"
        return 0
    fi
    if [ ! -d "$wt" ]; then
        echo "# $wt is gone: prune"
        do_cmd git worktree prune
    elif [ -n "$(git -C "$wt" status --porcelain 2>/dev/null)" ]; then
        skip "$wt ($branch)" "uncommitted or untracked changes"
        return 0
    elif ! merged "refs/heads/$branch"; then
        skip "$wt ($branch)" "not merged into $BASE ($(git rev-list --count "$BASE..refs/heads/$branch") commits ahead)"
        return 0
    else
        do_cmd git worktree remove "$wt"
    fi
    DONE_BRANCHES="$DONE_BRANCHES$branch "
}
while IFS= read -r line; do
    case "$line" in
        "worktree "*) flush_wt; wt=${line#worktree }; branch="" ;;
        "branch refs/heads/"*) branch=${line#branch refs/heads/} ;;
    esac
done < <(git worktree list --porcelain)
flush_wt

# 2. local branches (those whose worktree was removed above, and any others already merged)
echo
cur=$(git symbolic-ref --short -q HEAD || true)
for b in $(git for-each-ref --format='%(refname:short)' refs/heads/); do
    if protected "$b" || [ "$b" = "$cur" ]; then
        continue
    fi
    # still checked out in a worktree that was skipped?
    if git worktree list --porcelain | grep -qx "branch refs/heads/$b" && \
       [ "${DONE_BRANCHES#* $b }" = "$DONE_BRANCHES" ]; then
        continue
    fi
    if merged "refs/heads/$b"; then
        do_cmd git branch -d "$b"
    else
        skip "branch $b" "not merged into $BASE"
    fi
done

# 3. remote branches (opt-in)
echo
for rb in $(git for-each-ref --format='%(refname:short)' refs/remotes/origin/); do
    b=${rb#origin/}
    if [ "$b" = "HEAD" ] || [ "$rb" = "origin" ] || protected "$b"; then
        continue
    fi
    if merged "refs/remotes/$rb"; then
        if [ "$REMOTE" -eq 1 ]; then
            do_cmd git push origin --delete "$b"
        else
            echo "# merged on origin (add --remote to delete): git push origin --delete $b"
        fi
    else
        skip "origin/$b" "not merged into $BASE"
    fi
done

do_cmd git worktree prune

cat <<'EOF'

# Leftovers outside git (check by hand; never deleted by this script):
#   /tmp/snmpvenv, /tmp/sa/x                 temporary SNMP test tools on the build host
#   SD card: /http/lab (50 MB www/big.bin), test images in /images, /soak (soak.py leftovers)
#   PLAN.md and PROGRESS.md stay untracked in the main checkout
EOF
echo "# $SKIPPED skipped, $FAILED failed"
[ "$FAILED" -eq 0 ]
