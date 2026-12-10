#!/usr/bin/env python3
"""
AEGIS-QNX: Zero-Dependency 20 Hz Real-Time ANSI Terminal HUD & HTTP Control Bridge
Reads sub-microsecond ClockCycles() telemetry directly from /dev/aegis_actuator
and serves both live JSON telemetry and one-click fault injection endpoints.
"""

import argparse
from collections import deque
import http.server
import json
import math
import mmap
import os
import socketserver
import struct
import subprocess
import sys
import threading
import time
import urllib.parse

DEVICE_PATH = "/dev/aegis_actuator"
MOCK_PATH = "/tmp/aegis_actuator_mock"
AEGIS_MAGIC = 0x41454731

CMD_SIZE = 32
TELEM_FMT = "<IIIIQQQQddddddddddddd"
TELEM_SIZE = struct.calcsize(TELEM_FMT)
EXCHANGE_SIZE = CMD_SIZE + TELEM_SIZE

STATE_NAMES = {
    0: ("\033[1;32mAI_ACTIVE       \033[0m", "AI_ACTIVE"),
    1: ("\033[1;33mSAFETY_CLAMPED  \033[0m", "SAFETY_CLAMPED"),
    2: ("\033[1;31mFALLBACK_LOCKED \033[0m", "FALLBACK_LOCKED"),
}

MODE_NAMES = {
    0: "NORMAL",
    1: "DRIFT",
    2: "HALLUCINATION",
    3: "STRESS_AND_KILL",
}

REASON_MAP = [
    (0x01, "AI_STALE_TIMEOUT"),
    (0x02, "TORQUE_LIMIT_EXCEEDED"),
    (0x04, "JERK_SLEW_EXCEEDED"),
    (0x08, "STABILITY_ENVELOPE"),
    (0x10, "NAN_OR_INF"),
    (0x20, "INJECTED_FAULT"),
]

LATEST_JSON = "{}"
JSON_LOCK = threading.Lock()
INJECTOR_SCRIPT = os.path.join(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
    "ai_worker",
    "fault_injector.py",
)


def decode_reasons(flags: int) -> str:
    if flags == 0:
        return "NONE (ENVELOPE VERIFIED)"
    active = [label for bit, label in REASON_MAP if (flags & bit)]
    return " | ".join(active) if active else f"0x{flags:02X}"


def render_sparkline(values, width: int = 44, lo: float = -0.5, hi: float = 0.5) -> str:
    blocks = " _.-~^*#@"
    if not values:
        return " " * width
    samples = list(values)[-width:]
    out = []
    span = max(1e-6, hi - lo)
    for v in samples:
        norm = max(0.0, min(1.0, (v - lo) / span))
        idx = int(norm * (len(blocks) - 1))
        out.append(blocks[idx])
    return "".join(out).ljust(width)


class TelemetryHTTPHandler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        parsed = urllib.parse.urlparse(self.path)
        if parsed.path == "/telemetry":
            with JSON_LOCK:
                body = LATEST_JSON.encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Access-Control-Allow-Origin", "*")
            self.end_headers()
            self.wfile.write(body)
        elif parsed.path == "/trigger":
            qs = urllib.parse.parse_qs(parsed.query)
            mode = qs.get("mode", ["NORMAL"])[0].upper()
            subprocess.Popen(
                [sys.executable, INJECTOR_SCRIPT, "--mode", mode],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            self.wfile.write(json.dumps({"ok": True, "mode": mode}).encode("utf-8"))
        elif parsed.path == "/" or parsed.path == "/index.html":
            html_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "index.html")
            if os.path.exists(html_path):
                with open(html_path, "rb") as f:
                    content = f.read()
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.end_headers()
                self.wfile.write(content)
            else:
                self.send_error(404)
        else:
            self.send_error(404)

    def log_message(self, format, *args):
        return


def start_web_bridge(port: int):
    socketserver.ThreadingTCPServer.allow_reuse_address = True
    server = socketserver.ThreadingTCPServer(("0.0.0.0", port), TelemetryHTTPHandler)
    t = threading.Thread(target=server.serve_forever, daemon=True)
    t.start()
    return server


def main():
    parser = argparse.ArgumentParser(description="AEGIS-QNX Live Telemetry HUD")
    parser.add_argument("--web-port", type=int, default=8080, help="Local HTTP telemetry bridge port (0 to disable)")
    args = parser.parse_args()

    if args.web_port > 0:
        start_web_bridge(args.web_port)

    fd = None
    shm = None
    use_qnx_dev = False

    while True:
        if os.path.exists(DEVICE_PATH):
            fd = os.open(DEVICE_PATH, os.O_RDONLY)
            use_qnx_dev = True
            break
        elif os.path.exists(MOCK_PATH):
            fd = os.open(MOCK_PATH, os.O_RDONLY)
            shm = mmap.mmap(fd, EXCHANGE_SIZE, access=mmap.ACCESS_READ)
            use_qnx_dev = False
            break
        print("Waiting for /dev/aegis_actuator ...", end="\r", flush=True)
        time.sleep(0.2)

    angle_hist = deque(maxlen=48)
    jitter_hist = deque(maxlen=48)

    sys.stdout.write("\033[2J\033[H")
    sys.stdout.flush()

    try:
        while True:
            if use_qnx_dev:
                raw = os.pread(fd, TELEM_SIZE, 0)
            else:
                shm.seek(CMD_SIZE)
                raw = shm.read(TELEM_SIZE)

            if len(raw) != TELEM_SIZE:
                time.sleep(0.05)
                continue

            t = struct.unpack(TELEM_FMT, raw)
            if t[0] != AEGIS_MAGIC:
                time.sleep(0.05)
                continue

            arbiter_state = t[1]
            reason_flags = t[2]
            demo_mode = t[3]
            tick_count = t[4]
            ai_accept = t[5]
            overrides = t[6]
            misses = t[7]

            angle_rad = t[8]
            vel_rad_s = t[9]
            ai_torque = t[11]
            safe_torque = t[12]
            exec_torque = t[13]
            anomaly_score = t[14]

            exec_us = t[15]
            jitter_cur = t[16]
            jitter_mean = t[17]
            jitter_p99 = t[18]
            jitter_max = t[19]
            ai_age_us = t[20]

            angle_hist.append(angle_rad)
            jitter_hist.append(jitter_cur)

            state_ansi, state_plain = STATE_NAMES.get(arbiter_state, ("UNKNOWN", "UNKNOWN"))
            mode_str = MODE_NAMES.get(demo_mode, "UNKNOWN")
            reason_str = decode_reasons(reason_flags)

            payload = {
                "arbiter_state": state_plain,
                "reason": reason_str,
                "demo_mode": mode_str,
                "tick_count": tick_count,
                "ai_accept_count": ai_accept,
                "override_count": overrides,
                "deadline_miss_count": misses,
                "angle_rad": angle_rad,
                "angle_deg": math.degrees(angle_rad),
                "velocity_rad_s": vel_rad_s,
                "ai_proposed_torque": ai_torque,
                "safe_fallback_torque": safe_torque,
                "executed_torque": exec_torque,
                "anomaly_score": anomaly_score,
                "loop_exec_us": exec_us,
                "jitter_cur_us": jitter_cur,
                "jitter_mean_us": jitter_mean,
                "jitter_p99_us": jitter_p99,
                "jitter_max_us": jitter_max,
                "ai_age_us": ai_age_us,
            }
            with JSON_LOCK:
                global LATEST_JSON
                LATEST_JSON = json.dumps(payload)

            angle_deg = math.degrees(angle_rad)
            angle_bar = render_sparkline(angle_hist, width=42, lo=-0.35, hi=0.35)
            jitter_bar = render_sparkline(jitter_hist, width=42, lo=0.0, hi=150.0)

            hud = (
                "\033[H"
                "========================================================================\n"
                "  AEGIS-QNX | 1 kHz Deterministic Simplex Safety Shield (QNX SDP 8.0)   \n"
                "========================================================================\n"
                f"  ARBITER STATE : {state_ansi}   DEMO MODE : \033[1;36m{mode_str:<15}\033[0m\n"
                f"  OVERRIDE CAUSE: {reason_str:<52}\n"
                "------------------------------------------------------------------------\n"
                "  [QNX REAL-TIME TIMING STABILITY - 1,000.0 us HARD DEADLINE]\n"
                f"  Current Jitter : {jitter_cur:7.2f} us   |   Compute Time : {exec_us:6.2f} us\n"
                f"  Mean Jitter    : {jitter_mean:7.2f} us   |   P99 Jitter   : {jitter_p99:6.2f} us\n"
                f"  Worst-Case Max : {jitter_max:7.2f} us   |   Deadline Miss: {misses:<8d}\n"
                f"  Jitter Trace   : [{jitter_bar}]\n"
                "------------------------------------------------------------------------\n"
                "  [SIMPLEX ACTUATION & STABILITY TELEMETRY]\n"
                f"  Plant Angle    : {angle_deg:+7.2f} deg   |   Angular Vel  : {vel_rad_s:+6.2f} rad/s\n"
                f"  AI Proposed    : {ai_torque:+7.2f} Nm    |   LQR Fallback : {safe_torque:+6.2f} Nm\n"
                f"  EXECUTED TORQUE: \033[1;37m{exec_torque:+7.2f} Nm\033[0m    |   AI Age       : {min(ai_age_us, 99999.0):7.1f} us\n"
                f"  Angle Trace    : [{angle_bar}]\n"
                "------------------------------------------------------------------------\n"
                f"  Ticks: {tick_count:<10d} | AI Accepted: {ai_accept:<9d} | QNX Overrides: {overrides:<8d}\n"
                f"  Drift Anomaly Score: {anomaly_score:4.2f}      | Web HUD: http://localhost:{args.web_port}\n"
                "========================================================================\n"
            )
            sys.stdout.write(hud)
            sys.stdout.flush()
            time.sleep(0.05)
    except KeyboardInterrupt:
        print("\n[HUD] Exiting telemetry monitor.")
    finally:
        if shm is not None:
            shm.close()
        if fd is not None:
            os.close(fd)


if __name__ == "__main__":
    main()