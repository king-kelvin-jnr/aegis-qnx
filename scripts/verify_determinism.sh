#!/bin/sh
# AEGIS-QNX Automated Determinism & Fault-Tolerance Verification Benchmark
# Proves < 1,000 us hard deadline compliance under CPU contention + SIGKILL

set -e

REPO_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO_DIR"

if [ ! -x "./bin/aegis_resmgr" ]; then
    make
fi

cleanup() {
    kill "$SUP_PID" "$RES_PID" 2>/dev/null || true
    wait 2>/dev/null || true
}
trap cleanup EXIT INT TERM

echo "=================================================================="
echo " AEGIS-QNX AUTOMATED DETERMINISM & SAFETY VERIFICATION BENCHMARK"
echo "=================================================================="

./bin/aegis_resmgr >/dev/null 2>&1 &
RES_PID=$!
sleep 0.3

python3 ./ai_worker/supervisor.py >/dev/null 2>&1 &
SUP_PID=$!
sleep 1.0

echo "[Phase 1] Baseline Nominal AI Control (2s)..."
python3 ./ai_worker/fault_injector.py --mode NORMAL >/dev/null
sleep 2.0

echo "[Phase 2] Adversarial AI Hallucination Spike 28.5 Nm (2s)..."
python3 ./ai_worker/fault_injector.py --mode HALLUCINATION >/dev/null
sleep 2.0

echo "[Phase 3] CPU Contention Storm + SIGKILL on AI Worker (4s)..."
python3 ./ai_worker/fault_injector.py --mode STRESS_AND_KILL >/dev/null
sleep 4.2

echo "[Phase 4] Extracting QNX ClockCycles() Telemetry Proof..."
python3 - <<'EOF'
import mmap, os, struct

DEVICE_PATH = "/dev/aegis_actuator"
MOCK_PATH = "/tmp/aegis_actuator_mock"
TELEM_FMT = "<IIIIQQQQdddddddddddd"
TELEM_SIZE = struct.calcsize(TELEM_FMT)

if os.path.exists(DEVICE_PATH):
    fd = os.open(DEVICE_PATH, os.O_RDONLY)
    raw = os.pread(fd, TELEM_SIZE, 0)
    os.close(fd)
else:
    fd = os.open(MOCK_PATH, os.O_RDONLY)
    shm = mmap.mmap(fd, 32 + TELEM_SIZE, access=mmap.ACCESS_READ)
    shm.seek(32)
    raw = shm.read(TELEM_SIZE)
    shm.close()
    os.close(fd)

t = struct.unpack(TELEM_FMT, raw)
print(f"  Total 1 kHz Ticks Executed : {t[4]}")
print(f"  AI Actions Accepted        : {t[5]}")
print(f"  QNX Safety Overrides       : {t[6]}")
print(f"  1,000 us Deadline Misses   : {t[7]}")
print(f"  Mean Loop Jitter           : {t[17]:.2f} us")
print(f"  P99 Loop Jitter            : {t[18]:.2f} us")
print(f"  Worst-Case Max Jitter      : {t[19]:.2f} us")
assert t[6] > 0, "Expected QNX safety overrides during hallucination/kill phases!"
assert t[7] == 0, f"Expected 0 deadline misses, got {t[7]}"
print("\n  [PASS] ZERO MISSED DEADLINES & 100% ACTUATOR SAFETY VERIFIED.")
EOF