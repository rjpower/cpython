#!/usr/bin/env bash
# Run a command with a hard timeout inside a dedicated systemd user cgroup v2
# scope so every descendant process (including detached setsid(), forkserver,
# resource_tracker, or remote-pdb subprocesses) is atomically reaped on exit or
# timeout without breaking host /proc/<pid> visibility.
#
# Usage:
#   pyjit/tools/run_scoped.sh <timeout_seconds> <cmd> [args...]
set -euo pipefail

if [ "$#" -lt 2 ]; then
    echo "Usage: $0 <timeout_seconds> <cmd> [args...]" >&2
    exit 2
fi

TIMEOUT_SECS="$1"
shift

UNIT="pyjit-scoped-$$-$(date +%s%N)-$RANDOM"

cleanup() {
    systemctl --user kill --signal=SIGKILL "${UNIT}.scope" 2>/dev/null || true
    systemctl --user reset-failed "${UNIT}.scope" 2>/dev/null || true
}

if command -v systemd-run >/dev/null 2>&1 && systemctl --user is-system-running >/dev/null 2>&1; then
    trap cleanup EXIT INT TERM
    rc=0
    timeout -k 5 "$TIMEOUT_SECS" \
        systemd-run --user --scope --quiet --unit="$UNIT" -- "$@" </dev/null || rc=$?
    cleanup
    trap - EXIT INT TERM
    exit "$rc"
else
    # Fallback when no systemd user bus is available: isolate in a PID namespace.
    exec timeout -k 5 "$TIMEOUT_SECS" \
        unshare --user --pid --fork --kill-child -- "$@" </dev/null
fi
