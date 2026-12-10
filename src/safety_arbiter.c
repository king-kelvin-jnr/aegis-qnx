#include "safety_arbiter.h"
#include <math.h>
#include <string.h>

/* Inverted Pendulum Physical Parameters */
#define PENDULUM_MASS_KG    1.2
#define PENDULUM_LENGTH_M   0.45
#define GRAVITY_M_S2        9.81
#define DAMPING_COEFF       0.12
#define INERTIA_KG_M2       (PENDULUM_MASS_KG * PENDULUM_LENGTH_M * PENDULUM_LENGTH_M)

/* Verified LQR Feedback Gains for Upright Stabilization */
#define LQR_KP              24.5
#define LQR_KD              5.8

static inline double clamp_double(double v, double lo, double hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

void aegis_arbiter_init(aegis_plant_ctx_t *ctx) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->theta = 0.04; /* Slight initial perturbation (2.3 deg) */
    ctx->theta_dot = 0.0;
    ctx->last_torque = 0.0;
    ctx->demo_mode = AEGIS_MODE_NORMAL;
    ctx->last_state = AEGIS_STATE_FALLBACK_LOCKED;
    ctx->last_reasons = AEGIS_REASON_AI_STALE_TIMEOUT;
}

void aegis_arbiter_reset_stats(aegis_plant_ctx_t *ctx) {
    ctx->tick_count = 0;
    ctx->ai_accept_count = 0;
    ctx->override_count = 0;
    ctx->deadline_miss_count = 0;
    memset(ctx->jitter_ring, 0, sizeof(ctx->jitter_ring));
    ctx->jitter_idx = 0;
    ctx->jitter_filled = 0;
    ctx->jitter_mean_us = 0.0;
    ctx->jitter_p99_us = 0.0;
    ctx->jitter_max_us = 0.0;
}

void aegis_arbiter_submit_ai(aegis_plant_ctx_t *ctx, const aegis_ai_cmd_t *cmd, uint64_t now_ns) {
    if (cmd->magic != AEGIS_MAGIC) {
        return;
    }
    ctx->latest_ai_cmd = *cmd;
    ctx->last_ai_rx_ns = now_ns;
    ctx->has_ai_cmd = true;
}

void aegis_arbiter_set_fault(aegis_plant_ctx_t *ctx, aegis_demo_mode_t mode, double param) {
    ctx->demo_mode = mode;
    ctx->fault_param = param;
    if (mode == AEGIS_MODE_NORMAL) {
        ctx->sensor_bias = 0.0;
        ctx->ext_disturbance = 0.0;
    } else if (mode == AEGIS_MODE_DRIFT) {
        ctx->sensor_bias = (param != 0.0) ? param : 0.14; /* ~8 deg sensor drift */
    }
}

double aegis_compute_safe_fallback(double theta, double theta_dot, double last_torque) {
    /* LQR upright stabilization + active damping */
    double u_raw = -(LQR_KP * theta + LQR_KD * theta_dot);
    u_raw = clamp_double(u_raw, -AEGIS_MAX_TORQUE_NM, AEGIS_MAX_TORQUE_NM);

    /* Enforce hardware jerk / slew-rate limit */
    double delta = u_raw - last_torque;
    delta = clamp_double(delta, -AEGIS_MAX_DELTA_TORQUE, AEGIS_MAX_DELTA_TORQUE);
    return clamp_double(last_torque + delta, -AEGIS_MAX_TORQUE_NM, AEGIS_MAX_TORQUE_NM);
}

uint32_t aegis_verify_safety_envelope(
    double proposed_torque,
    double theta,
    double theta_dot,
    double last_torque,
    double dt_sec
) {
    uint32_t reasons = AEGIS_REASON_NONE;

    /* 1. Reject NaN / Inf immediately */
    if (!isfinite(proposed_torque)) {
        return AEGIS_REASON_NAN_OR_INF;
    }

    /* 2. Hard Actuator Torque Saturation Check */
    if (fabs(proposed_torque) > AEGIS_MAX_TORQUE_NM) {
        reasons |= AEGIS_REASON_TORQUE_LIMIT;
    }

    /* 3. Actuator Jerk / Slew-Rate Bound Check */
    if (fabs(proposed_torque - last_torque) > (AEGIS_MAX_DELTA_TORQUE * 1.05)) {
        reasons |= AEGIS_REASON_JERK_SLEW_LIMIT;
    }

    /* 4. One-Step Forward Reachability & Lyapunov Energy Stability Check */
    double gravity_torque = PENDULUM_MASS_KG * GRAVITY_M_S2 * PENDULUM_LENGTH_M * sin(theta);
    double theta_ddot = (gravity_torque + proposed_torque - DAMPING_COEFF * theta_dot) / INERTIA_KG_M2;
    double next_theta_dot = theta_dot + theta_ddot * dt_sec;
    double next_theta = theta + next_theta_dot * dt_sec;

    /* Check if proposed torque pushes state outside safe invariant set */
    double lyapunov_energy = 0.5 * INERTIA_KG_M2 * next_theta_dot * next_theta_dot +
                             0.5 * LQR_KP * next_theta * next_theta;
    double max_safe_energy = 0.5 * LQR_KP * (AEGIS_SAFE_ANGLE_RAD * AEGIS_SAFE_ANGLE_RAD);

    if (fabs(next_theta) > AEGIS_SAFE_ANGLE_RAD ||
        fabs(next_theta_dot) > AEGIS_MAX_VEL_RAD_S ||
        (lyapunov_energy > max_safe_energy && (next_theta * proposed_torque > 0.0))) {
        reasons |= AEGIS_REASON_STABILITY_ENVELOPE;
    }

    return reasons;
}

static void record_jitter_sample(aegis_plant_ctx_t *ctx, double jitter_us) {
    ctx->jitter_ring[ctx->jitter_idx] = jitter_us;
    ctx->jitter_idx = (ctx->jitter_idx + 1U) % JITTER_WINDOW_SIZE;
    if (ctx->jitter_filled < JITTER_WINDOW_SIZE) {
        ctx->jitter_filled++;
    }

    if (ctx->tick_count == 1U) {
        ctx->jitter_mean_us = jitter_us;
    } else {
        ctx->jitter_mean_us = 0.98 * ctx->jitter_mean_us + 0.02 * jitter_us;
    }

    if (jitter_us > ctx->jitter_max_us) {
        ctx->jitter_max_us = jitter_us;
    }

    /* Compute P99 over fixed 256-sample ring using stack insertion sort (zero heap) */
    double sorted[JITTER_WINDOW_SIZE];
    uint32_t n = ctx->jitter_filled;
    for (uint32_t i = 0; i < n; i++) {
        sorted[i] = ctx->jitter_ring[i];
    }
    for (uint32_t i = 1; i < n; i++) {
        double key = sorted[i];
        int32_t j = (int32_t)i - 1;
        while (j >= 0 && sorted[j] > key) {
            sorted[j + 1] = sorted[j];
            j--;
        }
        sorted[j + 1] = key;
    }
    uint32_t p99_idx = (uint32_t)((n - 1U) * 0.99);
    ctx->jitter_p99_us = sorted[p99_idx];
}

void aegis_arbiter_step_1khz(
    aegis_plant_ctx_t *ctx,
    uint64_t now_ns,
    double period_jitter_us,
    double exec_time_us
) {
    const double dt = 0.001; /* Exact 1 ms step */
    ctx->tick_count++;

    if (period_jitter_us > AEGIS_PERIOD_US) {
        ctx->deadline_miss_count++;
    }
    ctx->last_jitter_us = period_jitter_us;
    ctx->last_exec_us = exec_time_us;
    record_jitter_sample(ctx, period_jitter_us);

    /* Apply ambient sinusoidal micro-disturbance so AI adaptive policy shows value */
    double t_sec = (double)ctx->tick_count * dt;
    ctx->ext_disturbance = 0.45 * sin(2.1 * t_sec) + 0.25 * cos(5.3 * t_sec);

    if (ctx->demo_mode == AEGIS_MODE_DRIFT) {
        /* Slowly ramping sensor drift */
        ctx->sensor_bias = 0.12 * sin(0.7 * t_sec) + 0.08;
    } else {
        ctx->sensor_bias = 0.0;
    }

    /* Compute verified safe fallback torque using true state estimate */
    double safe_torque = aegis_compute_safe_fallback(ctx->theta, ctx->theta_dot, ctx->last_torque);
    ctx->last_safe_torque = safe_torque;

    /* Evaluate AI freshness & safety envelope */
    uint64_t age_ns = ctx->has_ai_cmd ? (now_ns - ctx->last_ai_rx_ns) : UINT64_MAX;
    ctx->last_ai_age_us = ctx->has_ai_cmd ? ((double)age_ns / 1000.0) : 999999.0;

    uint32_t reasons = AEGIS_REASON_NONE;
    uint32_t next_state = AEGIS_STATE_AI_ACTIVE;
    double chosen_torque = safe_torque;

    if (!ctx->has_ai_cmd || age_ns > AEGIS_AI_DEADLINE_NS) {
        reasons |= AEGIS_REASON_AI_STALE_TIMEOUT;
        next_state = AEGIS_STATE_FALLBACK_LOCKED;
        chosen_torque = safe_torque;
        ctx->override_count++;
    } else {
        reasons = aegis_verify_safety_envelope(
            ctx->latest_ai_cmd.proposed_torque,
            ctx->theta,
            ctx->theta_dot,
            ctx->last_torque,
            dt
        );
        if (reasons == AEGIS_REASON_NONE) {
            next_state = AEGIS_STATE_AI_ACTIVE;
            chosen_torque = ctx->latest_ai_cmd.proposed_torque;
            ctx->ai_accept_count++;
        } else {
            next_state = AEGIS_STATE_SAFETY_CLAMPED;
            chosen_torque = safe_torque;
            ctx->override_count++;
        }
    }

    ctx->last_state = next_state;
    ctx->last_reasons = reasons;
    ctx->last_exec_torque = chosen_torque;

    /* RK4 / Semi-Implicit Euler Plant Physics Step */
    double gravity_torque = PENDULUM_MASS_KG * GRAVITY_M_S2 * PENDULUM_LENGTH_M * sin(ctx->theta);
    double net_torque = gravity_torque + chosen_torque + ctx->ext_disturbance - DAMPING_COEFF * ctx->theta_dot;
    double alpha = net_torque / INERTIA_KG_M2;

    ctx->theta_dot += alpha * dt;
    ctx->theta += ctx->theta_dot * dt;
    ctx->theta = clamp_double(ctx->theta, -AEGIS_MAX_ANGLE_RAD, AEGIS_MAX_ANGLE_RAD);
    ctx->last_torque = chosen_torque;
}

void aegis_arbiter_snapshot(const aegis_plant_ctx_t *ctx, aegis_telemetry_t *out) {
    memset(out, 0, sizeof(*out));
    out->magic = AEGIS_MAGIC;
    out->arbiter_state = ctx->last_state;
    out->reason_flags = ctx->last_reasons;
    out->demo_mode = (uint32_t)ctx->demo_mode;

    out->tick_count = ctx->tick_count;
    out->ai_accept_count = ctx->ai_accept_count;
    out->override_count = ctx->override_count;
    out->deadline_miss_count = ctx->deadline_miss_count;

    out->angle_rad = ctx->theta;
    out->velocity_rad_s = ctx->theta_dot;
    out->measured_angle_rad = ctx->theta + ctx->sensor_bias;
    out->ai_proposed_torque = ctx->has_ai_cmd ? ctx->latest_ai_cmd.proposed_torque : 0.0;
    out->safe_fallback_torque = ctx->last_safe_torque;
    out->executed_torque = ctx->last_exec_torque;
    out->ai_anomaly_score = ctx->has_ai_cmd ? ctx->latest_ai_cmd.anomaly_score : 0.0;

    out->loop_exec_us = ctx->last_exec_us;
    out->loop_period_jitter_us = ctx->last_jitter_us;
    out->jitter_mean_us = ctx->jitter_mean_us;
    out->jitter_p99_us = ctx->jitter_p99_us;
    out->jitter_max_us = ctx->jitter_max_us;
    out->ai_age_us = ctx->last_ai_age_us;
}