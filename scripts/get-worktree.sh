#!/usr/bin/env bash
set -euo pipefail

# Manage pooled git worktrees under worktrees/NotDec-bin2llvm{1,2,...}
# with a global flock mutex to prevent concurrent allocation races.

SCRIPT_PATH="$(readlink -f "${BASH_SOURCE[0]}")"
SCRIPT_DIR="$(dirname "$SCRIPT_PATH")"

# If invoked from inside a pooled worktree, resolve back to the primary repo's root.
if [[ "$SCRIPT_DIR" =~ ^(.+)/worktrees/NotDec-bin2llvm[0-9]+/scripts$ ]]; then
  MAIN_REPO="${BASH_REMATCH[1]}"
else
  MAIN_REPO="$(dirname "$SCRIPT_DIR")"
fi

WORKTREES_DIR="$MAIN_REPO/worktrees"
GLOBAL_LOCK_FILE="$WORKTREES_DIR/.get-worktree.lock"

usage() {
  cat >&2 <<'EOF'
Usage:
  scripts/get-worktree.sh allocate [-f|--force] <branch-name>
      Allocate an unlocked worktree (reusing an existing free slot or creating
      worktrees/NotDec-bin2llvmN), reset it to main's latest commit,
      create/switch to <branch-name>, create LOCK, and print the worktree path.

  scripts/get-worktree.sh free <worktree-path-or-name>
      Remove the LOCK file from the given worktree so it can be allocated again.
      Accepts either the full path or the slot name (e.g. NotDec-bin2llvm1).

  scripts/get-worktree.sh status
      Show all pooled worktree slots and their lock/branch state.
EOF
}

die() {
  printf 'get-worktree.sh: error: %s\n' "$*" >&2
  exit 1
}

acquire_global_lock() {
  mkdir -p "$WORKTREES_DIR"
  exec 9>"$GLOBAL_LOCK_FILE"
  flock -x 9
}

branch_checked_out_path() {
  local target_ref="refs/heads/$1"
  local wt_path=""
  while IFS= read -r line; do
    case "$line" in
      "worktree "*)
        wt_path="${line#worktree }"
        ;;
      "branch "*)
        if [[ "${line#branch }" == "$target_ref" ]]; then
          printf '%s\n' "$wt_path"
          return 0
        fi
        ;;
      "")
        wt_path=""
        ;;
    esac
  done < <(git -C "$MAIN_REPO" worktree list --porcelain)
  return 1
}

abort_in_progress_git_ops() {
  local slot="$1"
  local gitdir
  gitdir="$(git -C "$slot" rev-parse --git-dir 2>/dev/null || true)"
  [[ -n "$gitdir" ]] || return 0
  if [[ "$gitdir" != /* ]]; then
    gitdir="$slot/$gitdir"
  fi
  if [[ -d "$gitdir/rebase-merge" || -d "$gitdir/rebase-apply" ]]; then
    git -C "$slot" rebase --abort >/dev/null 2>&1 || true
  fi
  if [[ -f "$gitdir/MERGE_HEAD" ]]; then
    git -C "$slot" merge --abort >/dev/null 2>&1 || true
  fi
  if [[ -f "$gitdir/CHERRY_PICK_HEAD" ]]; then
    git -C "$slot" cherry-pick --abort >/dev/null 2>&1 || true
  fi
}

cmd_allocate() {
  local force=0
  local branch=""

  while [[ $# -gt 0 ]]; do
    case "$1" in
      -f|--force)
        force=1
        shift
        ;;
      -h|--help)
        usage
        exit 0
        ;;
      -*)
        die "unknown option for allocate: $1"
        ;;
      *)
        if [[ -n "$branch" ]]; then
          die "unexpected extra argument: $1"
        fi
        branch="$1"
        shift
        ;;
    esac
  done

  [[ -n "$branch" ]] || { usage; die "allocate requires <branch-name>"; }
  [[ "$branch" != "main" ]] || die "refusing to allocate reserved branch name 'main'"
  git -C "$MAIN_REPO" check-ref-format --branch "$branch" >/dev/null 2>&1 || \
    die "invalid git branch name: '$branch'"

  acquire_global_lock

  local main_sha
  main_sha="$(git -C "$MAIN_REPO" rev-parse --verify refs/heads/main 2>/dev/null)" || \
    die "cannot resolve refs/heads/main in $MAIN_REPO"

  # Prune stale git worktree administrative metadata before checking slots.
  git -C "$MAIN_REPO" worktree prune >/dev/null 2>&1 || true

  local branch_exists=0
  if git -C "$MAIN_REPO" show-ref --verify --quiet "refs/heads/$branch"; then
    branch_exists=1
    if [[ "$force" -eq 0 ]]; then
      die "branch '$branch' already exists (pick a new name, delete it, or pass --force)"
    fi
  fi

  local checked_out_in=""
  if checked_out_in="$(branch_checked_out_path "$branch")"; then
    if [[ "$force" -eq 0 ]]; then
      die "branch '$branch' is currently checked out in '$checked_out_in'"
    fi
    if [[ -e "$checked_out_in/LOCK" || "$checked_out_in" == "$MAIN_REPO" ]]; then
      die "branch '$branch' is actively locked or checked out in '$checked_out_in'"
    fi
    # Detach the unlocked stale worktree holding the branch before re-creating it.
    git -C "$checked_out_in" checkout --detach "$main_sha" >/dev/null 2>&1 || \
      die "failed to detach '$branch' from '$checked_out_in'"
  fi

  local idx=1
  local slot=""
  while true; do
    slot="$WORKTREES_DIR/NotDec-bin2llvm${idx}"
    if [[ ! -e "$slot/LOCK" ]]; then
      break
    fi
    idx=$((idx + 1))
  done

  if [[ -d "$slot" && ! -e "$slot/.git" ]]; then
    if [[ -z "$(ls -A "$slot")" ]]; then
      rmdir "$slot"
    else
      die "slot directory '$slot' exists and is non-empty, but is not a git worktree"
    fi
  fi

  if [[ ! -e "$slot" ]]; then
    if [[ "$branch_exists" -eq 1 ]]; then
      git -C "$MAIN_REPO" branch -f "$branch" "$main_sha" >&2
      git -C "$MAIN_REPO" worktree add "$slot" "$branch" >&2
    else
      git -C "$MAIN_REPO" worktree add -b "$branch" "$slot" "$main_sha" >&2
    fi
  else
    git -C "$slot" rev-parse --is-inside-work-tree >/dev/null 2>&1 || \
      die "'$slot' is not a valid git worktree"
    abort_in_progress_git_ops "$slot"
    # Detach first so checkout -B works cleanly even if reusing the same branch name.
    git -C "$slot" checkout --detach --force "$main_sha" >&2
    git -C "$slot" reset --hard "$main_sha" >&2
    # Preserve build directories for incremental C++ rebuild speed.
    git -C "$slot" clean -fd -e build -e build-asan -e LOCK >&2
    git -C "$slot" checkout -B "$branch" "$main_sha" >&2
  fi

  {
    printf 'branch=%s\n' "$branch"
    printf 'base_commit=%s\n' "$main_sha"
    printf 'allocated_at=%s\n' "$(date -Iseconds)"
    printf 'pid=%s\n' "$$"
  } > "$slot/LOCK"

  printf '%s\n' "$slot"
}

cmd_free() {
  [[ $# -eq 1 ]] || { usage; die "free requires <worktree-path-or-name>"; }
  local arg="$1"
  [[ "$arg" != "-h" && "$arg" != "--help" ]] || { usage; exit 0; }

  acquire_global_lock

  local slot=""
  if [[ "$arg" == */* ]]; then
    slot="$(readlink -m "$arg")"
  else
    slot="$WORKTREES_DIR/$arg"
  fi

  local base
  base="$(basename "$slot")"
  if [[ "$(dirname "$slot")" != "$WORKTREES_DIR" || ! "$base" =~ ^NotDec-bin2llvm[0-9]+$ ]]; then
    die "refusing to free path outside pooled worktrees: '$arg' (resolved: '$slot')"
  fi
  [[ -d "$slot" ]] || die "worktree does not exist: '$slot'"
  [[ -e "$slot/LOCK" ]] || die "worktree is not locked (no LOCK file): '$slot'"

  # Detach HEAD if clean (ignoring LOCK itself) so the merged branch can be deleted from main immediately.
  if git -C "$slot" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    if [[ -z "$(git -C "$slot" status --porcelain -- ':!LOCK' 2>/dev/null)" ]]; then
      local main_sha
      main_sha="$(git -C "$MAIN_REPO" rev-parse --verify refs/heads/main 2>/dev/null || true)"
      if [[ -n "$main_sha" ]]; then
        git -C "$slot" checkout --detach "$main_sha" >/dev/null 2>&1 || true
      fi
    else
      printf 'get-worktree.sh: warning: freeing worktree with uncommitted changes: %s\n' "$slot" >&2
    fi
  fi

  rm -f "$slot/LOCK"
  printf 'freed %s\n' "$slot" >&2
}

cmd_status() {
  acquire_global_lock
  printf '%-20s %-8s %-36s %-10s %s\n' "SLOT" "STATE" "BRANCH" "HEAD" "ALLOCATED_AT"
  local found=0
  local slot
  while IFS= read -r slot; do
    [[ -d "$slot" ]] || continue
    found=1
    local name state branch head alloc_at
    name="$(basename "$slot")"
    if [[ -e "$slot/LOCK" ]]; then
      state="LOCKED"
      alloc_at="$(awk -F= '$1=="allocated_at"{print $2}' "$slot/LOCK" 2>/dev/null || true)"
    else
      state="FREE"
      alloc_at="-"
    fi
    branch="$(git -C "$slot" symbolic-ref --short HEAD 2>/dev/null || echo '(detached)')"
    head="$(git -C "$slot" rev-parse --short HEAD 2>/dev/null || echo '?')"
    printf '%-20s %-8s %-36s %-10s %s\n' "$name" "$state" "$branch" "$head" "${alloc_at:-"-"}"
  done < <(find "$WORKTREES_DIR" -mindepth 1 -maxdepth 1 -type d -name 'NotDec-bin2llvm*' | sort -V)

  if [[ "$found" -eq 0 ]]; then
    printf '(no pooled worktrees yet)\n'
  fi
}

main() {
  [[ $# -ge 1 ]] || { usage; exit 1; }
  local subcmd="$1"
  shift
  case "$subcmd" in
    allocate) cmd_allocate "$@" ;;
    free)     cmd_free "$@" ;;
    status)   cmd_status "$@" ;;
    -h|--help|help) usage ;;
    *) die "unknown subcommand: '$subcmd'" ;;
  esac
}

main "$@"
