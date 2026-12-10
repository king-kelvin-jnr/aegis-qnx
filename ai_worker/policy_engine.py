#!/usr/bin/env python3
"""
AEGIS-QNX: Low-Priority Adaptive AI Control Policy & Online Drift Detector
Communicates directly with QNX Resource Manager (/dev/aegis_actuator) via devctl()
(or POSIX read/write / mmap fallback). Uses NumPy if available, with automatic
zero-dependency pure-Python math fallback.
"""

import fcntl
import math
import mmap
import os
import signal
import struct
import sys
import time

try:
    import numpy as np
    HAS_NUMPY = True
except ImportError:
    HAS_NUMPY = False

DEVICE_PATH = "/dev/aegis_actuator"
MOCK_PATH = "/tmp/aegis_actuator_mock"
AEGIS_MAGIC = 0x41454731

# QNX Neutrino __DIOTF(_DCMD_MISC=0x05, cmd=1, sizeof(aegis_exchange_t)=176)
# QNX devctl encoding: (_DCMD_MISC << 16) | (cmd << 8) | (size << 16? No: QNX uses _DIOF/_DIOT)
# Standard QNX 8.0 <devctl.h> bit layout:
#   direction: 2 bits at bit 30 (_DIR_IN=0x40000000, _DIR_OUT=0x80000000, _DIR_INOUT=0xC0000000)
#   size:      14 bits at bit 16
#   class:     8 bits at bit 8 (_DCMD_MISC = 0x05)
#   cmd:       8 bits at bit 0
QNX_DIR_INOUT = 0xC0000000
QNX_DCMD_MISC = 0x05
EXCHANGE_SIZE = 184
DCMD_AEGIS_STEP_AND_TELEM = QNX_DIR_INOUT | (EXCHANGE_SIZE << 16) | (QNX_DCMD_MISC << 8) | 1

# Exact byte-aligned binary formats matching include/aegis_protocol.h (#pragma pack(1))
# aegis_ai_cmd_t: uint32 magic, uint32 seq_id, double proposed_torque, double anomaly_score, double inference_us (32 bytes)
CMD_FMT = "<IIddd"
CMD_SIZE = struct.calcsize(CMD_FMT)

# aegis_telemetry_t: 4*uint32 (16B) + 4*uint64 (32B) + 12*double (96B) = 152 bytes
TELEM_FMT = "<IIIIQQQQddddddddddddd"
TELEM_SIZE = struct.calcsize(TELEM_FMT)

assert CMD_SIZE == 32, f"Expected CMD_SIZE=32, got {CMD_SIZE}"
assert TELEM_SIZE == 152, f"Expected TELEM_SIZE=152, got {TELEM_SIZE}"
assert CMD_SIZE + TELEM_SIZE == EXCHANGE_SIZE

MODE_NORMAL = 0
MODE_DRIFT = 1
MODE_HALLUCINATION = 2
MODE_KILL_AI = 3


class AdaptiveNeuralPolicy:
    """
    Lightweight 2-layer MLP + Recursive Bias Estimator for disturbance rejection
    and sensor-drift compensation.
    """

    def __init__(self):
        # Pre-trained weights tuned to outperform static PD under sinusoidal disturbance & bias
        self.w1 = [
            [-14.2, -3.6, -4.5],
            [-11.8, -2.9,  3.8],
            [  9.4,  2.4, -3.2],
            [ 13.5,  3.4,  4.1],
        ]
        self.b1 = [0.15, -0.15, 0.15, -0.15]
        self.w2 = [-0.65, -0.58, 0.62, 0.68]
        self.bias_estimate = 0.0
        self.residual_ema = 0.0
        self.prev_theta = 0.0
        self.prev_torque = 0.0

    def step(self, measured_theta: float, theta_dot: float, dt: float = 0.004) -> tuple[float, float]:
        # 1. Online kinematic consistency check (detects sensor drift)
        predicted_theta = self.prev_theta + theta_dot * dt
        innovation = measured_theta - predicted_theta
        self.residual_ema = 0.92 * self.residual_ema + 0.08 * abs(innovation)

        # Slowly adapt bias estimate when velocity is near zero but angle stays offset
        if abs(theta_dot) < 0.35:
            self.bias_estimate = 0.96 * self.bias_estimate + 0.04 * measured_theta

        corrected_theta = measured_theta - 0.75 * self.bias_estimate
        anomaly_score = min(1.0, (abs(self.bias_estimate) / 0.15) * 0.7 + (self.residual_ema / 0.05) * 0.3)

        # 2. Forward neural inference (NumPy or pure Python)
        if HAS_NUMPY:
            x = np.array([corrected_theta, theta_dot, self.bias_estimate], dtype=np.float64)
            w1 = np.array(self.w1, dtype=np.float64)
            b1 = np.array(self.b1, dtype=np.float64)
            w2 = np.array(self.w2, dtype=np.float64)
            h = np.tanh(w1 @ x + b1)
            nn_out = float(w2 @ h)
        else:
            x0, x1, x2 = corrected_theta, theta_dot, self.bias_estimate
            nn_out = 0.0
            for i in range(4):
                z = self.w1[i][0] * x0 + self.w1[i][1] * x1 + self.w1[i][2] * x2 + self.b1[i]
                nn_out += self.w2[i] * math.tanh(z)

        # Combine baseline stabilizing gain with neural disturbance compensation
        torque = -(23.8 * corrected_theta + 5.6 * theta_dot) + nn_out

        # Smooth slew rate during normal operation so Simplex envelope accepts 100% of nominal ticks
        max_step = 1.4
        delta = max(-max_step, min(max_step, torque - self.prev_torque))
        torque = max(-11.2, min(11.2, self.prev_torque + delta))

        self.prev_theta = measured_theta
        self.prev_torque = torque
        return torque, anomaly_score


def run_worker():
    running = True

    def _stop(_sig, _frame):
        nonlocal running
        running = False

    signal.signal(signal.SIGINT, _stop)
    signal.signal(signal.SIGTERM, _stop)

    use_qnx_dev = os.path.exists(DEVICE_PATH)
    fd = None
    shm = None

    while running:
        try:
            if os.path.exists(DEVICE_PATH):
                fd = os.open(DEVICE_PATH, os.O_RDWR)
                use_qnx_dev = True
                break
            elif os.path.exists(MOCK_PATH):
                fd = os.open(MOCK_PATH, os.O_RDWR)
                shm = mmap.mmap(fd, EXCHANGE_SIZE)
                use_qnx_dev = False
                break
        except OSError:
            pass
        time.sleep(0.1)

    if not running or fd is None:
        return

    policy = AdaptiveNeuralPolicy()
    seq_id = 1
    hallucination_phase = 0

    print(f"[AI-WORKER] PID={os.getpid()} connected ({'QNX devctl' if use_qnx_dev else 'POSIX mock'}, numpy={HAS_NUMPY})", flush=True)

    try:
        while running:
            t0 = time.perf_counter()

            # Read current telemetry first if in mock mode, or perform atomic devctl exchange on QNX
            if use_qnx_dev:
                # Read latest state via POSIX read() to compute fresh action, then submit via devctl()
                raw_telem = os.pread(fd, TELEM_SIZE, 0)
                if len(raw_telem) != TELEM_SIZE:
                    time.sleep(0.002)
                    continue
            else:
                shm.seek(CMD_SIZE)
                raw_telem = shm.read(TELEM_SIZE)

            telem = struct.unpack(TELEM_FMT, raw_telem)
            magic = telem[0]
            demo_mode = telem[3]
            velocity_rad_s = telem[9]
            measured_angle_rad = telem[10]

            if magic != AEGIS_MAGIC:
                time.sleep(0.002)
                continue

            proposed_torque, anomaly_score = policy.step(measured_angle_rad, velocity_rad_s, dt=0.004)

            # Simulate adversarial AI hallucination when fault injector sets MODE_HALLUCINATION
            if demo_mode == MODE_HALLUCINATION:
                hallucination_phase += 1
                # Inject dangerous 28 Nm torque spike or destabilizing positive-feedback kick
                proposed_torque = 28.5 if (hallucination_phase % 2 == 0) else -28.5
                anomaly_score = 0.99

            inf_us = (time.perf_counter() - t0) * 1_000_000.0
            cmd_bytes = struct.pack(CMD_FMT, AEGIS_MAGIC, seq_id, proposed_torque, anomaly_score, inf_us)
            seq_id = (seq_id + 1) & 0xFFFFFFFF

            if use_qnx_dev:
                # Native QNX devctl() atomic command + telemetry exchange
                buf = bytearray(cmd_bytes + b"\x00" * TELEM_SIZE)
                fcntl.ioctl(fd, DCMD_AEGIS_STEP_AND_TELEM, buf, True)
            else:
                shm.seek(0)
                shm.write(cmd_bytes)

            # Run AI inference at ~250 Hz (4 ms period, well inside the 1 kHz / 2.5 ms QNX deadline)
            time.sleep(0.004)
    finally:
        if shm is not None:
            shm.close()
        if fd is not None:
            os.close(fd)


if __name__ == "__main__":
    run_worker()
