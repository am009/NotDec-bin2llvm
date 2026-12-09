#!/usr/bin/env bash

set -euo pipefail

# Archive old logs into logs/archive/.
#
# Mimics /sn640/NotDec/logs/archive-old-logs.sh, with two adaptations for
# this repo:
#   * This script lives in scripts/ (with the other maintenance scripts)
#     instead of inside logs/, so log_dir is ../logs relative to it.
#   * logs/ here also contains date-prefixed log *directories* (e.g.
#     logs/20260529-01-.../), so directories whose names carry a
#     YYYYMMDD- prefix are archived alongside the *.md files; the
#     original script only matched '*.md' files.
#
# A --dry-run (-n) mode is available for a preview without moving.
#
# Usage: scripts/archive-old-logs.sh [--dry-run]

archive_old_logs() {
  local dry_run="${1:-0}"
  local log_dir archive_dir cutoff_date
  local name prefix target path
  local moved=0 skipped=0

  # 日志文件名用 `YYYYMMDD-XX-...` 这种前缀，所以直接按前 8 位日期筛。
  log_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../logs" && pwd)"
  archive_dir="$log_dir/archive"
  cutoff_date="$(date -d '10 days ago' +%Y%m%d)"

  if [[ "$dry_run" -eq 1 ]]; then
    printf 'dry-run: would archive logs dated on or before %s into %s\n' \
      "$cutoff_date" "$archive_dir"
  else
    mkdir -p "$archive_dir"
    printf 'archiving logs dated on or before %s into %s\n' \
      "$cutoff_date" "$archive_dir"
  fi

  while IFS= read -r -d '' path; do
    name="${path##*/}"
    prefix="${name%%-*}"

    [[ "$prefix" =~ ^[0-9]{8}$ ]] || continue

    # `10天前` 这里按“保留最近 10 天（含今天），第 10 天当天及更早的归档”处理。
    if (( 10#$prefix <= 10#$cutoff_date )); then
      target="$archive_dir/$name"

      if [[ -e "$target" ]]; then
        printf 'skip %s: %s already exists\n' "$name" "$target" >&2
        skipped=$((skipped + 1))
        continue
      fi

      if [[ "$dry_run" -eq 1 ]]; then
        printf 'would move %s\n' "$name"
      else
        mv -- "$path" "$target"
        printf 'moved %s\n' "$name"
      fi
      moved=$((moved + 1))
    fi
  done < <(find "$log_dir" -maxdepth 1 \( -type f -name '*.md' -o -type d \) -print0 | sort -z)

  if [[ "$dry_run" -eq 1 ]]; then
    printf 'dry-run: %d would move, %d skipped\n' "$moved" "$skipped"
  else
    printf 'done: %d moved, %d skipped\n' "$moved" "$skipped"
  fi
}

case "${1:-}" in
  -n|--dry-run)
    archive_old_logs 1
    ;;
  "")
    archive_old_logs 0
    ;;
  *)
    printf 'usage: %s [--dry-run]\n' "$0" >&2
    exit 2
    ;;
esac
