#!/bin/sh
# Local required check for agov, run from a clean export of the commit: every daemon and eval
# test module except those in scripts/smoke-ci-only.list. CI runs the complete suites.
set -eu
cd "$(dirname "$0")/.."

# Socket tests need a short temporary path.
out=$(mktemp -d /tmp/rerank-smoke.XXXXXX)
trap 'rm -rf "$out"' EXIT
mkdir "$out/tmp" "$out/logs"
export out PYTHONDONTWRITEBYTECODE=1

ls daemon/test_*.py eval/test_*.py >"$out/all"
sort -o "$out/all" "$out/all"
grep -v '^#' scripts/smoke-ci-only.list | sort >"$out/skip"
stale=$(comm -13 "$out/all" "$out/skip")
[ -z "$stale" ] || { echo "scripts/smoke-ci-only.list names missing files: $stale" >&2; exit 1; }
comm -23 "$out/all" "$out/skip" >"$out/run"
[ -s "$out/run" ] || { echo "no test modules to run" >&2; exit 1; }

# One process per module: they share no state, and a failure prints that module's log.
xargs -P 6 -n 1 sh -c '
  dir=${1%/*} file=${1##*/}
  tmp=$(mktemp -d "$out/tmp/XXXXXX") log=$out/logs/$dir.$file
  if TMPDIR=$tmp python3.11 -m unittest discover -s "$dir" -p "$file" >"$log" 2>&1 </dev/null; then
    echo "ok $1"
  else
    echo "FAILED $1"; tail -40 "$log"; exit 1
  fi
' smoke <"$out/run"
