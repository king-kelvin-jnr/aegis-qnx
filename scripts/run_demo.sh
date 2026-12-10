#!/bin/sh
# AEGIS-QNX One-Command Demo Launcher (QNX SDP 8.0 & Mock Host Compatible)

set -e

REPO_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO_DIR"

if [ ! -x "./bin/aegis_resmgr" ]; then
    echo "[BUILD] Compiling AEGIS-QNX..."
    make
fi

cleanup() {
    echo ""
    echo "[SHUTDOWN] Stopping AEGIS-QNX processes..."
    [ -n "$SUP_PID" ] && kill "$SUP_PID" 2>/dev/null || true
    [ -n "$RES_PID" ] && kill "$RES_PID" 2>/dev/null || true
    wait 2>/dev/null || true
}
trap cleanup EXIT INT TERM

echo "[1/3] Starting QNX Resource Manager (/dev/aegis_actuator)..."
./bin/aegis_resmgr &
RES_PID=$!
sleep 0.4

echo "[2/3] Starting Fault-Tolerant AI Policy Supervisor..."
python3 ./ai_worker/supervisor.py >/tmp/aegis_supervisor.log 2>&1 &
SUP_PID=$!
sleep 0.4

echo "[3/3] Launching Real-Time Telemetry HUD (Open another terminal to run: python3 ai_worker/fault_injector.py)"
python3 ./dashboard/tui_monitor.py --web-port 8080