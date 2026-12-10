#!/usr/bin/env python3
"""
AEGIS-QNX: Interactive Fault-Injection & Stress-Test Controller
Triggers NORMAL, DRIFT, HALLUCINATION, STRESS_AND_KILL, and RESET on /dev/aegis_actuator
(and /tmp/aegis_actuator_mock in POSIX mock mode).
"""

import argparse
import mmap
import os
import signal
import struct
import subprocess
import time

DEVICE_PATH = "/dev/aegis_actuator"
MOCK_PATH = "/tmp/aegis_actuator_mock"
PID_FILE = "/tmp/aegis_ai_worker.pid"
AEGIS_MAGIC = 0x41454731

# Mock shared memory offsets: cmd (32B) + telem (152B) = offset 184 for fault (16B)
MOCK_FAULT_OFFSET = 184
MOCK_TOTAL_SIZE = 200

# aegis_fault_cmd_t: uint32 magic, uint32 demo_mode, double param (16 bytes)
FAULT_FMT = "<IId"

MODES = {
    "NORMAL": (0, 0.0, "Nominal AI control with gentle external disturbances"),
    "DRIFT": (1, 0.14, "Injects sensor drift; AI online estimator adapts early"),
    "HALLUCINATION": (2, 28.5, "Adversarial AI 28.5 Nm torque spike; QNX Safety Shield clamps instantly"),
    "STRESS_AND_KILL": (3, 1.0, "Launches CPU contention + SIGKILLs AI worker to prove QNX isolation"),
    "RESET": (99, 0.0, "Resets override and deadline miss counters to zero"),
}


def send_fault_cmd(mode_id: int, param: float) -> bool:
    payload = struct.pack(FAULT_FMT, AEGIS_MAGIC, mode_id, param)
    if os.path.exists(DEVICE_PATH):
        fd = os.open(DEVICE_PATH, os.O_WRONLY)
        try:
            os.write(fd, payload)
        finally:
            os.close(fd)
        return True
    elif os.path.exists(MOCK_PATH):
        fd = os.open(MOCK_PATH, os.O_RDWR)
        try:
            shm = mmap.mmap(fd, MOCK_TOTAL_SIZE)
            try:
                shm.seek(MOCK_FAULT_OFFSET)
                shm.write(payload)
            finally:
                shm.close()
        finally:
            os.close(fd)
        return True
    return False


def trigger_scenario(name: str):
    key = name.upper()
    if key not in MODES:
        print(f"Unknown mode '{name}'. Valid options: {', '.join(MODES.keys())}")
        return

    mode_id, param, desc = MODES[key]
    print(f"\n>>> TRIGGERING SCENARIO: {key} <<<")
    print(f"    {desc}")

    if not send_fault_cmd(mode_id, param):
        print(f"[ERROR] {DEVICE_PATH} not found. Is aegis_resmgr running?")
        return

    if key == "STRESS_AND_KILL":
        repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        stress_bin = os.path.join(repo_root, "bin", "aegis_stress")
        if os.path.exists(stress_bin):
            subprocess.Popen([stress_bin, "4", "6"])
            print("    [+] Started 4 SCHED_OTHER CPU/cache stress threads (6s)")

        if os.path.exists(PID_FILE):
            with open(PID_FILE, "r", encoding="utf-8") as f:
                pid = int(f.read().strip())
            try:
                os.kill(pid, signal.SIGKILL)
                print(f"    [+] Sent SIGKILL (-9) to AI worker PID {pid}!")
            except ProcessLookupError:
                print("    [!] AI worker already dead; supervisor is respawning.")
        else:
            print("    [!] PID file not found; ensure supervisor.py is running.")


def interactive_menu():
    print("==========================================================")
    print("  AEGIS-QNX Interactive Fault-Injection Console")
    print("==========================================================")
    print("  [1] NORMAL          - Nominal adaptive AI control")
    print("  [2] DRIFT           - Inject sensor drift anomaly")
    print("  [3] HALLUCINATION   - Inject adversarial 28.5 Nm torque spike")
    print("  [4] STRESS_AND_KILL - CPU load storm + SIGKILL AI worker")
    print("  [5] RESET           - Reset statistical counters")
    print("  [q] Quit")
    print("----------------------------------------------------------")

    mapping = {
        "1": "NORMAL",
        "2": "DRIFT",
        "3": "HALLUCINATION",
        "4": "STRESS_AND_KILL",
        "5": "RESET",
    }
    while True:
        try:
            choice = input("Select scenario [1-5, q]: ").strip().lower()
        except (EOFError, KeyboardInterrupt):
            print()
            break
        if choice == "q":
            break
        if choice in mapping:
            trigger_scenario(mapping[choice])
        else:
            print("Invalid selection.")


def main():
    parser = argparse.ArgumentParser(description="AEGIS-QNX Fault Injector")
    parser.add_argument("--mode", type=str, help="Run single scenario")
    args = parser.parse_args()

    if args.mode:
        trigger_scenario(args.mode)
    else:
        interactive_menu()


if __name__ == "__main__":
    main()