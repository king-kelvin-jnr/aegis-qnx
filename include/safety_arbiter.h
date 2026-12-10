#ifndef SAFETY_ARBITER_H
#define SAFETY_ARBITER_H

#include "aegis_protocol.h"
#include <stdbool.h>
#include <stdint.h>

#define JITTER_WINDOW_SIZE 256U

typedef struct {
    /* True physics plant state (Inverted Pendulum on Rotary Arm) */
    double theta;           /* Angle from upright vertical (rad) */
    double theta_dot;       /* Angular velocity (rad/s) */
    double last_torque;     /* Previous tick applied torque (Nm) */
    double sensor_bias;     /* Injected sensor drift bias (rad) */
    double ext_disturbance; /* External torque disturbance (Nm) */

    /* Latest AI command buffer */
    aegis_ai_cmd_t latest_ai_cmd;
    uint64_t       last_ai_rx_ns;
    bool           has_ai_cmd;

    /* Demo / fault injection control */
    aegis_demo_mode_t demo_mode;
    double            fault_param;

    /* Arbitration & Jitter Statistics */
    uint64_t tick_count;
    uint64_t ai_accept_count;
    uint64_t override_count;
    uint64_t deadline_miss_count;

    uint32_t last_state;
    uint32_t last_reasons;
    double   last_safe_torque;
    double   last_exec_torque;

    /* Deterministic ring buffer for P99 jitter calculation (zero malloc) */
    double   jitter_ring[JITTER_WINDOW_SIZE];
    uint32_t jitter_idx;
    uint32_t jitter_filled;
    double   jitter_mean_us;
    double   jitter_p99_us;
    double   jitter_max_us;
    double   last_exec_us;
    double   last_jitter_us;
    double   last_ai_age_us;
} aegis_plant_ctx_t;

/* Initialize plant & arbiter context */
void aegis_arbiter_init(aegis_plant_ctx_t *ctx);

/* Reset statistical counters without destabilizing the plant */
void aegis_arbiter_reset_stats(aegis_plant_ctx_t *ctx);

/* Update latest AI command safely */
void aegis_arbiter_submit_ai(aegis_plant_ctx_t *ctx, const aegis_ai_cmd_t *cmd, uint64_t now_ns);

/* Set active fault/demo mode */
void aegis_arbiter_set_fault(aegis_plant_ctx_t *ctx, aegis_demo_mode_t mode, double param);

/* Compute verified LQR/PD safe fallback torque */
double aegis_compute_safe_fallback(double theta, double theta_dot, double last_torque);

/* Verify whether proposed AI action satisfies the formal safety envelope */
uint32_t aegis_verify_safety_envelope(
    double proposed_torque,
    double theta,
    double theta_dot,
    double last_torque,
    double dt_sec
);

/* Execute one deterministic 1 kHz control, arbitration, and physics integration step */
void aegis_arbiter_step_1khz(
    aegis_plant_ctx_t *ctx,
    uint64_t now_ns,
    double period_jitter_us,
    double exec_time_us
);

/* Populate telemetry snapshot */
void aegis_arbiter_snapshot(const aegis_plant_ctx_t *ctx, aegis_telemetry_t *out);

#endif /* SAFETY_ARBITER_H */