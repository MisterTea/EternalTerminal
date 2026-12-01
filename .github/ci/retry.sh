#!/usr/bin/env bash
# Retry a command with linear backoff to survive transient CI network errors
# (e.g., GitHub Releases HTTP 618 during vcpkg bootstrap/downloads, Ubuntu
# mirror 503s/timeouts, OpenWrt feed/opkg hiccups).
#
# Usage: retry.sh [max_attempts] [initial_delay_sec] -- <cmd> [args...]
set -euo pipefail

max_attempts=3
delay=15

if [[ $# -ge 1 && "$1" =~ ^[0-9]+$ ]]; then
  max_attempts="$1"
  shift
fi
if [[ $# -ge 1 && "$1" =~ ^[0-9]+$ ]]; then
  delay="$1"
  shift
fi
if [[ "${1:-}" == "--" ]]; then
  shift
fi

if [[ $# -eq 0 ]]; then
  echo "usage: $0 [max_attempts] [initial_delay_sec] -- <command> [args...]" >&2
  exit 2
fi

attempt=1
while true; do
  rc=0
  "$@" || rc=$?
  if (( rc == 0 )); then
    exit 0
  fi
  if (( attempt >= max_attempts )); then
    echo "retry.sh: command failed after ${attempt} attempts (exit ${rc}): $*" >&2
    exit "${rc}"
  fi
  sleep_for=$(( delay * attempt ))
  echo "retry.sh: attempt ${attempt}/${max_attempts} failed (exit ${rc}); retrying in ${sleep_for}s: $*" >&2
  sleep "${sleep_for}"
  attempt=$(( attempt + 1 ))
done
