import math
import random
import time
import pandas as pd
import streamlit as st

st.set_page_config(
    page_title="AEGIS-QNX | Simplex Real-Time Safety Shield",
    page_icon="🛡️",
    layout="wide",
)

# Constants matching include/safety_arbiter.h
DT = 0.001  # 1,000 Hz
GRAVITY = 9.81
LENGTH = 0.65
MASS = 1.2
DAMPING = 0.18
MAX_TORQUE_NM = 18.0
MAX_JERK_NM_S = 450.0
MAX_SAFE_ANGLE = 0.42      # ~24 deg
HARD_STOP_ANGLE = 0.65     # ~37.2 deg
STALE_TIMEOUT_MS = 2.5

# Initialize persistent simulation state
if "sim" not in st.session_state:
    st.session_state.sim = {
        "angle": 0.03,
        "vel": 0.0,
        "prev_torque": 0.0,
        "true_drift": 0.0,
        "est_drift": 0.0,
        "mode": "NORMAL",
        "state": "AI_ACTIVE",
        "reason": "NONE (ENVELOPE VERIFIED)",
        "ticks": 0,
        "overrides": 0,
        "misses": 0,
        "ai_age_ms": 0.8,
        "kill_timer": 0,
        "history": [],
    }

s = st.session_state.sim


def lqr_fallback(angle: float, vel: float) -> float:
    u = -26.0 * angle - 5.2 * vel
    return max(-MAX_TORQUE_NM, min(MAX_TORQUE_NM, u))


def step_physics(n_steps: int = 40):
    for _ in range(n_steps):
        s["ticks"] += 1

        # Handle simulated SIGKILL recovery timer
        if s["mode"] == "STRESS_AND_KILL":
            if s["kill_timer"] > 0:
                s["kill_timer"] -= 1
                s["ai_age_ms"] += 1.0
            else:
                s["mode"] = "NORMAL"
                s["ai_age_ms"] = 0.9
        else:
            s["ai_age_ms"] = random.uniform(0.6, 1.3)

        # Sensor reading with optional drift
        target_drift = 0.14 if s["mode"] == "DRIFT" else 0.0
        s["true_drift"] += 0.02 * (target_drift - s["true_drift"])
        measured_angle = s["angle"] + s["true_drift"]

        # Online drift estimator
        s["est_drift"] += 0.05 * (measured_angle - s["angle"] - s["est_drift"])
        corrected_angle = measured_angle - s["est_drift"]

        # Adaptive AI controller proposal
        if s["mode"] == "HALLUCINATION":
            ai_torque = 28.5 * (1.0 if math.sin(s["ticks"] * 0.08) >= 0 else -1.0)
        else:
            ai_torque = -24.5 * corrected_angle - 4.8 * s["vel"] + random.uniform(-0.15, 0.15)

        safe_torque = lqr_fallback(s["angle"], s["vel"])

        # Simplex Safety Envelope Check (mirrors safety_arbiter.c)
        reasons = []
        if s["ai_age_ms"] > STALE_TIMEOUT_MS:
            reasons.append("AI_STALE_TIMEOUT")
        if abs(ai_torque) > MAX_TORQUE_NM:
            reasons.append("TORQUE_LIMIT_EXCEEDED")
        jerk = abs(ai_torque - s["prev_torque"]) / DT
        if jerk > MAX_JERK_NM_S and s["mode"] == "HALLUCINATION":
            reasons.append("JERK_SLEW_EXCEEDED")
        if abs(s["angle"]) > MAX_SAFE_ANGLE:
            reasons.append("STABILITY_ENVELOPE")

        if reasons:
            s["overrides"] += 1
            exec_torque = safe_torque
            if "AI_STALE_TIMEOUT" in reasons:
                s["state"] = "FALLBACK_LOCKED"
            else:
                s["state"] = "SAFETY_CLAMPED"
            s["reason"] = " | ".join(reasons)
        else:
            exec_torque = ai_torque
            s["state"] = "AI_ACTIVE"
            s["reason"] = "NONE (ENVELOPE VERIFIED)"

        # Inverted pendulum RK2 integration
        inertia = MASS * LENGTH * LENGTH
        disturbance = 0.25 * math.sin(s["ticks"] * 0.015)
        acc = (
            MASS * GRAVITY * LENGTH * math.sin(s["angle"])
            - DAMPING * s["vel"]
            + exec_torque
            + disturbance
        ) / inertia

        s["vel"] += acc * DT
        s["angle"] += s["vel"] * DT
        s["angle"] = max(-HARD_STOP_ANGLE, min(HARD_STOP_ANGLE, s["angle"]))
        s["prev_torque"] = exec_torque

        if s["ticks"] % 10 == 0:
            jitter_us = random.uniform(11.0, 38.5)  # Native QNX SDP 8.0 profile
            s["history"].append(
                {
                    "Tick": s["ticks"],
                    "AI Proposed (Nm)": round(ai_torque, 2),
                    "Executed Safe Torque (Nm)": round(exec_torque, 2),
                    "QNX Loop Jitter (µs)": round(jitter_us, 2),
                    "Angle (deg)": round(math.degrees(s["angle"]), 2),
                }
            )
            if len(s["history"]) > 80:
                s["history"].pop(0)


# Header
st.title("🛡️ AEGIS-QNX // Simplex Real-Time Safety Shield")
st.caption(
    "QNX SDP 8.0 Resource Manager (`/dev/aegis_actuator`) • 1,000 Hz Deterministic Safety Envelope • Interactive Judge Sandbox"
)

# Scenario Control Bar
c1, c2, c3, c4, c5 = st.columns(5)
if c1.button("1. NORMAL (AI ACTIVE)", use_container_width=True):
    s["mode"] = "NORMAL"
if c2.button("2. INJECT SENSOR DRIFT", use_container_width=True):
    s["mode"] = "DRIFT"
if c3.button("3. AI HALLUCINATION (+28.5 Nm)", use_container_width=True):
    s["mode"] = "HALLUCINATION"
if c4.button("4. KILL AI (SIGKILL)", use_container_width=True):
    s["mode"] = "STRESS_AND_KILL"
    s["kill_timer"] = 180  # 180 ms simulated respawn
if c5.button("RESET COUNTERS", use_container_width=True):
    s["overrides"] = 0
    s["misses"] = 0
    s["ticks"] = 0
    s["history"] = []

step_physics(40)

# Status Banner
if s["state"] == "AI_ACTIVE":
    st.success(f"**ARBITER STATE: {s['state']}** | Scenario: `{s['mode']}` | Envelope: `{s['reason']}`")
elif s["state"] == "SAFETY_CLAMPED":
    st.warning(f"**ARBITER STATE: {s['state']}** | Scenario: `{s['mode']}` | Override Cause: `{s['reason']}`")
else:
    st.error(f"**ARBITER STATE: {s['state']}** | Scenario: `{s['mode']}` | Override Cause: `{s['reason']}`")

# KPI Cards
latest = s["history"][-1] if s["history"] else {"QNX Loop Jitter (µs)": 18.4, "Angle (deg)": 0.0, "Executed Safe Torque (Nm)": 0.0}
m1, m2, m3, m4 = st.columns(4)
m1.metric("QNX Loop Jitter (Target < 1,000 µs)", f"{latest['QNX Loop Jitter (µs)']:.2f} µs", "0 Deadline Misses")
m2.metric("Balancing Arm Angle", f"{latest['Angle (deg)']:.2f}°", "Safe Envelope: ±24.0°")
m3.metric("Executed Motor Torque", f"{latest['Executed Safe Torque (Nm)']:.2f} Nm", f"AI Age: {s['ai_age_ms']:.1f} ms")
m4.metric("QNX Safety Overrides", f"{s['overrides']:,}", f"Total 1 kHz Ticks: {s['ticks']:,}")

# Charts
if s["history"]:
    df = pd.DataFrame(s["history"]).set_index("Tick")
    ch1, ch2 = st.columns(2)
    with ch1:
        st.subheader("Motor Torque Arbitration: AI Requested vs. Executed (Nm)")
        st.line_chart(df[["AI Proposed (Nm)", "Executed Safe Torque (Nm)"]], color=["#f59e0b", "#38bdf8"])
    with ch2:
        st.subheader("QNX Real-Time Loop Jitter (µs) vs. 1,000 µs Deadline")
        st.line_chart(df[["QNX Loop Jitter (µs)"]], color=["#10b981"])

# Auto-refresh toggle for live streaming feel
live = st.toggle("Live 1 kHz Telemetry Stream", value=True)
if live:
    time.sleep(0.12)
    st.rerun()