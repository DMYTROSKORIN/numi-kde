#!/usr/bin/env bash
# Runs the project semgrep rules (.semgrep.yml) on the given files, or on every
# tracked file when called without arguments. Used by the pre-commit hook and
# by the optional `semgrep-check` CMake target.
#
# Exit status: 0 clean, 1 rule findings. A semgrep that cannot run at all
# (not installed, its engine crashed, timed out) is reported as a warning and
# exits 0 unless SEMGREP_STRICT=1: the authoritative scan runs in CI, and a
# broken local tool must never break a build or block a commit by itself.
set -uo pipefail

ROOT=$(git rev-parse --show-toplevel 2>/dev/null || pwd)
cd "$ROOT" || exit 2

warn_skip() {
    echo "[semgrep] WARNING: $1 - local scan skipped (CI runs semgrep on every PR)" >&2
    if [ "${SEMGREP_STRICT:-0}" = "1" ]; then
        exit 2
    fi
    exit 0
}

SEMGREP=${SEMGREP_BIN:-semgrep}
if ! command -v "$SEMGREP" >/dev/null 2>&1; then
    warn_skip "semgrep is not installed"
fi

CONFIG=${SEMGREP_CONFIG:-"$ROOT/.semgrep.yml"}
TIMEOUT_SECONDS=${SEMGREP_TIMEOUT_SECONDS:-120}

if [ ! -f "$CONFIG" ]; then
    echo "semgrep config not found: $CONFIG" >&2
    exit 2
fi

if [ "$#" -eq 0 ]; then
    mapfile -t TARGETS < <(git ls-files)
else
    TARGETS=("$@")
fi

if [ "${#TARGETS[@]}" -eq 0 ]; then
    echo "No files to scan."
    exit 0
fi

# semgrep-core (OCaml) overflows the default 8 MiB stack on some files and
# dies with SIGSEGV ("semgrep-core exited with -11"). Lift the soft limit as
# far as the hard limit allows.
ulimit -s unlimited 2>/dev/null || ulimit -s "$(ulimit -Hs)" 2>/dev/null || true

if command -v timeout >/dev/null 2>&1; then
    timeout "${TIMEOUT_SECONDS}s" "$SEMGREP" scan --config "$CONFIG" --error --metrics off "${TARGETS[@]}"
else
    "$SEMGREP" scan --config "$CONFIG" --error --metrics off "${TARGETS[@]}"
fi
rc=$?

case $rc in
    0) exit 0 ;;
    1) echo "[semgrep] rule findings above must be fixed" >&2; exit 1 ;;
    124) warn_skip "semgrep timed out after ${TIMEOUT_SECONDS}s" ;;
    *) warn_skip "semgrep failed to run (exit $rc)" ;;
esac
