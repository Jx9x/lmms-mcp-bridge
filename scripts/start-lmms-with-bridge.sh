#!/usr/bin/env bash
# start-lmms-with-bridge.sh - launch LMMS (Linux) with the agentbridge plugin
# directory and log path configured via environment. Linux counterpart of
# start-lmms-with-bridge.ps1.
#
# Refuses to start while any lmms process of this user is running: LMMS
# treats a second instance as a crash-recovery offer via recover.mmp, and the
# bridge socket is single-instance anyway.
#
# Usage: scripts/start-lmms-with-bridge.sh [project.mmp]
#   LMMS_EXE         lmms executable (default: lmms on PATH)
#   PLUGIN_DIRECTORY directory with libagentbridge.so (default: build/linux/lmms-plugins)
set -e

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
LMMS_EXE="${LMMS_EXE:-$(command -v lmms || true)}"
PLUGIN_DIRECTORY="${PLUGIN_DIRECTORY:-$ROOT/build/linux/lmms-plugins}"

if pgrep -u "$(id -u)" -x lmms >/dev/null; then
	echo "an lmms process is already running - close it first (bridge socket is single-instance and a second instance triggers recover.mmp handling)" >&2
	exit 2
fi
if [ -z "$LMMS_EXE" ] || [ ! -x "$LMMS_EXE" ]; then
	echo "lmms executable not found (install lmms or set LMMS_EXE)" >&2
	exit 2
fi
PLUGIN_DIRECTORY="$(cd "$PLUGIN_DIRECTORY" 2>/dev/null && pwd || true)"
if [ ! -f "$PLUGIN_DIRECTORY/libagentbridge.so" ]; then
	echo "libagentbridge.so not found in ${PLUGIN_DIRECTORY:-the plugin directory} - run scripts/build-plugin-linux.sh first" >&2
	exit 2
fi

LOG_DIR="$ROOT/runtime/logs"
mkdir -p "$LOG_DIR"
export LMMS_PLUGIN_DIR="$PLUGIN_DIRECTORY"
export LMMS_AGENT_BRIDGE_LOG="$LOG_DIR/agentbridge.log"

# LMMS is an interactive editor: detach it so its window outlives this shell
setsid "$LMMS_EXE" "$@" >"$LOG_DIR/lmms-stdout.log" 2>&1 < /dev/null &
echo "started lmms PID $!"
echo "plugin dir: $LMMS_PLUGIN_DIR"
echo "bridge log: $LMMS_AGENT_BRIDGE_LOG"
