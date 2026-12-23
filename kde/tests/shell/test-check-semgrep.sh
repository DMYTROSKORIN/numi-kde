#!/usr/bin/env bash
# scripts/check-semgrep.sh with stubbed semgrep binaries: rule findings must
# fail, while a semgrep that crashes (semgrep-core SIGSEGV), hangs or is
# missing must only warn - it may never break a build or block a commit.
set -uo pipefail

here=$(cd "$(dirname "$0")" && pwd)
script="$here/../../../scripts/check-semgrep.sh"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
printf 'int main() { return 0; }\n' > "$work/ok.cpp"

stub() { # name exit-code [body]
    printf '#!/bin/sh\n%s\nexit %s\n' "${3:-:}" "$2" > "$work/$1"
    chmod +x "$work/$1"
}
stub clean 0
stub findings 1 'echo "strcpy is forbidden"'
stub crash 2 'echo "semgrep-core exited with -11" >&2'
stub hang 0 'exec sleep 30'
# Records the stack limit semgrep was started with.
stub stack 0 "ulimit -s > \"$work/stack\""

fail=0
expect() { # description expected-rc env...
    local desc=$1 want=$2; shift 2
    env "$@" SEMGREP_CONFIG="$here/../../../.semgrep.yml" bash "$script" "$work/ok.cpp" >"$work/out" 2>&1
    local rc=$?
    if [[ $rc -eq $want ]]; then echo "  ok   $desc"; else echo "  FAIL $desc (rc=$rc, want $want)"; sed 's/^/       /' "$work/out"; fail=1; fi
}

expect "clean scan passes" 0 SEMGREP_BIN="$work/clean"
expect "rule findings fail" 1 SEMGREP_BIN="$work/findings"
expect "crashing semgrep only warns" 0 SEMGREP_BIN="$work/crash"
grep -q WARNING "$work/out" || { echo "  FAIL crash produced no warning"; fail=1; }
expect "crashing semgrep fails with SEMGREP_STRICT=1" 2 SEMGREP_BIN="$work/crash" SEMGREP_STRICT=1
expect "missing semgrep only warns" 0 SEMGREP_BIN="$work/does-not-exist"
expect "hanging semgrep times out with a warning" 0 SEMGREP_BIN="$work/hang" SEMGREP_TIMEOUT_SECONDS=1
expect "stack limit raised for semgrep-core" 0 SEMGREP_BIN="$work/stack"
hard=$(ulimit -Hs)
if [[ "$(cat "$work/stack" 2>/dev/null)" == "$hard" ]]; then echo "  ok   stack limit = hard limit ($hard)"; else echo "  FAIL stack limit $(cat "$work/stack" 2>/dev/null), want $hard"; fail=1; fi

exit $fail
