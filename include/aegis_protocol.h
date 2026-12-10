#ifndef AEGIS_PROTOCOL_H
#define AEGIS_PROTOCOL_H

#include <stdint.h>

#ifdef MOCK_POSIX_MODE
  #include <sys/ioctl.h>
  /* Emulate QNX devctl command encoding on POSIX hosts */
  #ifndef _DCMD_MISC
    #define _DCMD_MISC 0x05
  #endif
  #define AEGIS_CMD_CODE 1
  #define DCMD_AEGIS_STEP_AND_TELEM _IOWR('A', 1, aegis_exchange_t)
  #define DCMD_AEGIS_GET_TELEM      _IOR('A', 2, aegis_telemetry_t)
  #define DCMD_AEGIS_SET_FAULT      _IOW('A', 3, aegis_fault_cmd_t)
  #define DCMD_AEGIS_RESET_STATS    _IO('A', 4)
#else
  #include <devctl.h>
  #define AEGIS_CMD_CODE 1
  #define DCMD_AEGIS_STEP_AND_TELEM __DIOTF(_DCMD_MISC, AEGIS_CMD_CODE + 0, aegis_exchange_t)
  #define DCMD_AEGIS_GET_TELEM      __DIOF(_DCMD_MISC,  AEGIS_CMD_CODE + 1, aegis_telemetry_t)
  #define DCMD_AEGIS_SET_FAULT      __DIOT(_DCMD_MISC,  AEGIS_CMD_CODE + 2, aegis_fault_cmd_t)
  #define DCMD_AEGIS_RESET_STATS    __DION(_DCMD_MISC,  AEGIS_CMD_CODE + 3)
#endif

#define AEGIS_DEVICE_PATH "/dev/aegis_actuator"
#define AEGIS_MAGIC       0x41454731U /* "AEG1" */

/* Real-Time Timing & Physical Safety Envelope Constants */
#define AEGIS_CONTROL_HZ          1000U
#define AEGIS_PERIOD_NS           1000000ULL  /* 1,000 us hard deadline */
#define AEGIS_PERIOD_US           1000.0
#define AEGIS_AI_DEADLINE_NS      2500000ULL  /* 2.5 ms max staleness before fallback */

/* Physical Limits for Inverted Pendulum / 2-DOF Rotary Actuator */
#define AEGIS_MAX_ANGLE_RAD       0.65        /* +/- ~37.2 deg hard stop */
#define AEGIS_SAFE_ANGLE_RAD      0.42        /* +/- ~24.0 deg Simplex stability boundary */
#define AEGIS_MAX_VEL_RAD_S       6.0         /* rad/s angular velocity bound */
#define AEGIS_MAX_TORQUE_NM       12.0        /* +/- 12.0 Nm motor saturation limit */
#define AEGIS_MAX_JERK_NM_S       1800.0      /* Max torque slew rate (1.8 Nm per 1 ms tick) */
#define AEGIS_MAX_DELTA_TORQUE    (AEGIS_MAX_JERK_NM_S * 0.001)

/* Arbitration States */
typedef enum {
    AEGIS_STATE_AI_ACTIVE      = 0, /* AI action fresh & inside safety envelope */
    AEGIS_STATE_SAFETY_CLAMPED = 1, /* AI violated bounds; QNX Arbiter overrode torque */
    AEGIS_STATE_FALLBACK_LOCKED= 2  /* AI stale/dead; QNX LQR/PD running autonomously */
} aegis_arbiter_state_t;

/* Override / Fault Reason Bitmask */
typedef enum {
    AEGIS_REASON_NONE               = 0x00,
    AEGIS_REASON_AI_STALE_TIMEOUT   = 0x01,
    AEGIS_REASON_TORQUE_LIMIT       = 0x02,
    AEGIS_REASON_JERK_SLEW_LIMIT    = 0x04,
    AEGIS_REASON_STABILITY_ENVELOPE = 0x08,
    AEGIS_REASON_NAN_OR_INF         = 0x10,
    AEGIS_REASON_INJECTED_FAULT     = 0x20
} aegis_reason_flags_t;

/* Interactive Demo / Fault-Injection Scenarios */
typedef enum {
    AEGIS_MODE_NORMAL        = 0,
    AEGIS_MODE_DRIFT         = 1,
    AEGIS_MODE_HALLUCINATION = 2,
    AEGIS_MODE_KILL_AI       = 3
} aegis_demo_mode_t;

/*
 * Packed binary structures (exact byte alignment between C and Python struct)
 */
#pragma pack(push, 1)

/* AI Policy -> QNX Resource Manager command packet (32 bytes) */
typedef struct {
    uint32_t magic;             /* AEGIS_MAGIC */
    uint32_t seq_id;            /* Monotonic inference sequence number */
    double   proposed_torque;   /* Requested actuator torque (Nm) */
    double   anomaly_score;     /* Online drift/anomaly score [0.0 .. 1.0] */
    double   inference_us;      /* Measured AI inference duration (us) */
} aegis_ai_cmd_t;

/* QNX Resource Manager -> Telemetry snapshot (144 bytes) */
typedef struct {
    uint32_t magic;                 /* AEGIS_MAGIC */
    uint32_t arbiter_state;         /* aegis_arbiter_state_t */
    uint32_t reason_flags;          /* Bitmask of aegis_reason_flags_t */
    uint32_t demo_mode;             /* Current aegis_demo_mode_t */

    uint64_t tick_count;            /* Total 1 kHz ticks executed */
    uint64_t ai_accept_count;       /* Ticks where AI action passed safety shield */
    uint64_t override_count;        /* Ticks where QNX Arbiter overrode AI */
    uint64_t deadline_miss_count;   /* Ticks exceeding 1,000 us loop budget */

    /* Plant State & Actuation */
    double   angle_rad;             /* True pendulum angle (rad) */
    double   velocity_rad_s;        /* True angular velocity (rad/s) */
    double   measured_angle_rad;    /* Sensor angle (includes drift if injected) */
    double   ai_proposed_torque;    /* Last torque requested by AI (Nm) */
    double   safe_fallback_torque;  /* Computed LQR/PD fallback torque (Nm) */
    double   executed_torque;       /* Actual torque sent to actuator (Nm) */
    double   ai_anomaly_score;      /* Latest AI anomaly score */

    /* Sub-microsecond ClockCycles() Jitter Telemetry (us) */
    double   loop_exec_us;          /* Current tick compute time (us) */
    double   loop_period_jitter_us; /* |actual_period - 1000 us| (us) */
    double   jitter_mean_us;        /* Exponential moving average jitter (us) */
    double   jitter_p99_us;         /* Rolling window P99 jitter (us) */
    double   jitter_max_us;         /* Worst-case observed jitter (us) */
    double   ai_age_us;             /* Age of latest AI command at tick time (us) */
} aegis_telemetry_t;

/* Combined IN/OUT payload for atomic DCMD_AEGIS_STEP_AND_TELEM (176 bytes) */
typedef struct {
    aegis_ai_cmd_t    cmd;
    aegis_telemetry_t telem;
} aegis_exchange_t;

/* Fault injection command packet (16 bytes) */
typedef struct {
    uint32_t magic;
    uint32_t demo_mode;     /* aegis_demo_mode_t */
    double   param;         /* Optional disturbance / drift magnitude */
} aegis_fault_cmd_t;

#pragma pack(pop)

#endif /* AEGIS_PROTOCOL_H */