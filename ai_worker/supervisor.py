#!/usr/bin/env python3
"""
AEGIS-QNX: Fault-Tolerant AI Process Supervisor
Monitors policy_engine.py and automatically respawns it if terminated (e.g., SIGKILL),
demonstrating seamless QNX Simplex fallback and recovery without interrupting the 1 kHz loop.
"""

import os
import signal
import subprocess
import sys
import time

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
WORKER_PATH = os.path.join(SCRIPT_DIR, "policy_engine.py")
PID_FILE = "/tmp/aegis_ai_worker.pid"


def main():
    running = True

    def _shutdown(_sig, _frame):
        nonlocal running
        running = False

    signal.signal(signal.SIGINT, _shutdown)
    signal.signal(signal.SIGTERM, _shutdown)

    restarts = 0
    proc = None

    print("[SUPERVISOR] Starting AI Policy Supervisor...", flush=True)

    try:
        while running:
            if proc is None or proc.poll() is not None:
                if proc is not None:
                    rc = proc.returncode
                    restarts += 1
                    print(
                        f"[SUPERVISOR] ALERT: AI worker exited (rc={rc}). "
                        f"QNX Arbiter holding plant stable. Respawning in 1.2s (restart #{restarts})...",
                        flush=True,
                    )
                    # Brief pause so judges can visually observe FALLBACK_LOCKED on the HUD
                    time.sleep(1.2)
                    if not running:
                        break

                proc = subprocess.Popen([sys.executable, WORKER_PATH])
                with open(PID_FILE, "w", encoding="utf-8") as f:
                    f.write(str(proc.pid))
                print(f"[SUPERVISOR] AI worker active (PID={proc.pid})", flush=True)

            time.sleep(0.1)
    finally:
        if proc is not None and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                proc.kill()
        if os.path.exists(PID_FILE):
            os.remove(PID_FILE)


if __name__ == "__main__":
    main()