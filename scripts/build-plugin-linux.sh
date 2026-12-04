#!/usr/bin/env bash
# build-plugin-linux.sh - build the agentbridge plugin on Linux.
# Needs g++, make, pkg-config, qtbase5-dev, libsamplerate0-dev and the
# LMMS 1.2.2 source tree for headers (default third_party/lmms-1.2.2,
# override with LMMS_SOURCE=<path>).
# Usage: scripts/build-plugin-linux.sh [make-args...]   (e.g. `clean`, `test`)
set -e

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ARGS=()
if [ -n "$LMMS_SOURCE" ]; then
	ARGS+=("LMMS=$(cd "$LMMS_SOURCE" && pwd)")
fi

exec make -f Makefile.linux -C "$ROOT/plugin/agentbridge" "${ARGS[@]}" "$@"
