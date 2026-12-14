/*
 * MediPulse RT — simulated patient-monitor safety supervisor for QNX 8.0.
 *
 * This header is the portable core: vitals simulation, alarm thresholds,
 * the deadline watchdog state machine, jitter statistics and the pump
 * interlock.  It has NO operating-system dependencies so the exact same
 * logic that runs on QNX can be unit-tested on any host with gcc.
 *
 * The QNX-specific layer (resource manager /dev/medipulse, timer pulses,
 * priority-inheritance mutex, slog2) lives in src/main_qnx.c.
 */
#ifndef MEDIPULSE_H
#define MEDIPULSE_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Sensors                                                             */
/* ------------------------------------------------------------------ */

typedef enum {
    SENSOR_ECG = 0,     /* heart rate,        period  100 ms */
    SENSOR_SPO2,        /* blood oxygen,      period  500 ms */
    SENSOR_RESP,        /* respiration rate,  period 1000 ms */
    SENSOR_COUNT
} sensor_id_t;

extern const char *const sensor_name[SENSOR_COUNT];
extern const uint32_t    sensor_period_ms[SENSOR_COUNT];

/* A sensor is "late" once its heartbeat is older than this many periods
 * (plus a fixed slack).  Two missed periods is the classic bedside-monitor
 * rule: one late sample is jitter, two is a fault. */
#define WATCHDOG_MISS_PERIODS   2u
#define WATCHDOG_SLACK_MS       50u
/* After a fault clears, every sensor must report fresh heartbeats for
 * this long before the supervisor leaves the safe state (hysteresis, so
 * a flapping sensor cannot bounce the pump on and off). */
#define WATCHDOG_RECOVERY_MS    1000u

static inline uint32_t watchdog_deadline_ms(sensor_id_t id)
{
    return sensor_period_ms[id] * WATCHDOG_MISS_PERIODS + WATCHDOG_SLACK_MS;
}

/* ------------------------------------------------------------------ */
/* Simulated vitals                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    double   heart_rate_bpm;    /* ECG channel                    */
    double   spo2_pct;          /* pulse-oximeter channel         */
    double   resp_rate_brpm;    /* respiration channel            */
    uint32_t rng_state;         /* deterministic LCG (reproducible
                                   demos and unit tests)          */
} vitals_t;

/* Faults that can be injected from the console / /dev/medipulse. */
typedef struct {
    bool spo2_drop;             /* patient desaturating           */
    bool tachycardia;           /* heart rate climbing            */
    bool apnea;                 /* respiration stopping           */
    bool sensor_stall[SENSOR_COUNT]; /* sensor task stops reporting */
} faults_t;

void vitals_init(vitals_t *v, uint32_t seed);
/* Advance the simulation by dt_ms of simulated time.  Values move
 * smoothly toward their (fault-dependent) targets with small
 * deterministic noise, like a real filtered monitor trace. */
void vitals_step(vitals_t *v, const faults_t *f, uint32_t dt_ms);

/* ------------------------------------------------------------------ */
/* Alarm evaluation                                                    */
/* ------------------------------------------------------------------ */

typedef enum {
    ALARM_NONE = 0,
    ALARM_WARNING,
    ALARM_CRITICAL
} alarm_level_t;

#define ALARM_REASON_HR_LOW     (1u << 0)
#define ALARM_REASON_HR_HIGH    (1u << 1)
#define ALARM_REASON_SPO2_LOW   (1u << 2)
#define ALARM_REASON_RESP_LOW   (1u << 3)
#define ALARM_REASON_RESP_HIGH  (1u << 4)

typedef struct {
    alarm_level_t level;
    uint32_t      reasons;      /* ALARM_REASON_* bitmask         */
} alarm_t;

/* Thresholds (adult bedside-monitor defaults):
 *   HR    warning <50 or >120 bpm,  critical <40 or >130 bpm
 *   SpO2  warning <94 %,            critical <90 %
 *   Resp  warning <10 or >24 /min,  critical <8  or >30 /min   */
alarm_t alarm_evaluate(const vitals_t *v);
const char *alarm_level_name(alarm_level_t level);

/* ------------------------------------------------------------------ */
/* Deadline watchdog supervisor                                        */
/* ------------------------------------------------------------------ */

typedef enum {
    SUPERVISOR_NORMAL = 0,  /* every sensor inside its deadline   */
    SUPERVISOR_SAFE         /* fault: pump halted, alarm raised   */
} supervisor_state_t;

/* Actions the platform layer must carry out after watchdog_update(). */
#define WD_ACTION_RAISE_ALARM       (1u << 0)
#define WD_ACTION_HALT_PUMP         (1u << 1)
#define WD_ACTION_CLEAR_SAFE        (1u << 2)
#define WD_ACTION_RESTART_SENSOR(i) (1u << (3 + (i)))

typedef struct {
    supervisor_state_t state;
    uint64_t last_heartbeat_ms[SENSOR_COUNT];
    bool     seen[SENSOR_COUNT];        /* first heartbeat arrived */
    uint32_t restart_count[SENSOR_COUNT];
    uint64_t safe_since_ms;
    uint64_t all_fresh_since_ms;        /* 0 = not currently fresh */
    uint32_t fault_count;               /* total safe-state entries */
} watchdog_t;

void watchdog_init(watchdog_t *w, uint64_t now_ms);
void watchdog_heartbeat(watchdog_t *w, sensor_id_t id, uint64_t now_ms);
/* Evaluate deadlines at now_ms.  Returns a WD_ACTION_* bitmask.
 * Entering SAFE raises the alarm, halts the pump and requests a
 * supervised restart of each offending sensor.  Leaving SAFE requires
 * WATCHDOG_RECOVERY_MS of continuously fresh heartbeats. */
uint32_t watchdog_update(watchdog_t *w, uint64_t now_ms);
bool watchdog_sensor_late(const watchdog_t *w, sensor_id_t id, uint64_t now_ms);

/* ------------------------------------------------------------------ */
/* Pump interlock                                                      */
/* ------------------------------------------------------------------ */

typedef enum {
    PUMP_RUNNING = 0,
    PUMP_HALTED
} pump_state_t;

typedef struct {
    pump_state_t state;
    uint32_t     halt_count;
} pump_t;

void pump_init(pump_t *p);
/* The pump may run only when the supervisor is NORMAL *and* no critical
 * patient alarm is active.  Returns true if the state changed. */
bool pump_update(pump_t *p, supervisor_state_t sup, alarm_level_t alarm);

/* ------------------------------------------------------------------ */
/* Period-jitter statistics (the "observatory")                        */
/* ------------------------------------------------------------------ */

typedef struct {
    uint64_t samples;
    double   sum_abs_error_ms;
    double   max_abs_error_ms;
    uint64_t late_samples;      /* period error > 25 % of period  */
} jitter_stats_t;

void   jitter_init(jitter_stats_t *j);
void   jitter_record(jitter_stats_t *j, double period_ms, double actual_ms);
double jitter_mean_abs_error_ms(const jitter_stats_t *j);

#ifdef __cplusplus
}
#endif
#endif /* MEDIPULSE_H */
