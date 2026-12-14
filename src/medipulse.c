/*
 * MediPulse RT portable core — see include/medipulse.h.
 * Pure C11, no OS calls: identical code runs in the QNX target binary
 * and in the host unit tests.
 */
#include "medipulse.h"

#include <math.h>
#include <string.h>

const char *const sensor_name[SENSOR_COUNT] = { "ecg", "spo2", "resp" };
const uint32_t    sensor_period_ms[SENSOR_COUNT] = { 100u, 500u, 1000u };

/* ------------------------------------------------------------------ */
/* Vitals simulation                                                   */
/* ------------------------------------------------------------------ */

static double noise(vitals_t *v, double amplitude)
{
    /* Numerical Recipes LCG — deterministic across hosts and QNX. */
    v->rng_state = v->rng_state * 1664525u + 1013904223u;
    double unit = (double)(v->rng_state >> 8) / 16777216.0; /* [0,1) */
    return (unit - 0.5) * 2.0 * amplitude;
}

static double approach(double current, double target, double tau_ms,
                       uint32_t dt_ms)
{
    double k = 1.0 - exp(-(double)dt_ms / tau_ms);
    return current + (target - current) * k;
}

void vitals_init(vitals_t *v, uint32_t seed)
{
    v->heart_rate_bpm = 72.0;
    v->spo2_pct       = 98.0;
    v->resp_rate_brpm = 14.0;
    v->rng_state      = seed ? seed : 0x5EEDu;
}

void vitals_step(vitals_t *v, const faults_t *f, uint32_t dt_ms)
{
    double hr_target   = f->tachycardia ? 148.0 : 72.0;
    double spo2_target = f->spo2_drop   ? 84.0  : 98.0;
    double resp_target = f->apnea       ? 4.0   : 14.0;

    /* Time constants mimic monitor filtering: SpO2 is heavily damped,
     * which is exactly why a desaturation alarm must not wait for the
     * display value to bottom out. */
    v->heart_rate_bpm = approach(v->heart_rate_bpm, hr_target,   3000.0, dt_ms)
                      + noise(v, 0.15);
    v->spo2_pct       = approach(v->spo2_pct,       spo2_target, 8000.0, dt_ms)
                      + noise(v, 0.05);
    v->resp_rate_brpm = approach(v->resp_rate_brpm, resp_target, 5000.0, dt_ms)
                      + noise(v, 0.08);

    if (v->spo2_pct > 100.0) v->spo2_pct = 100.0;
    if (v->spo2_pct < 50.0)  v->spo2_pct = 50.0;
    if (v->heart_rate_bpm < 0.0)   v->heart_rate_bpm = 0.0;
    if (v->resp_rate_brpm < 0.0)   v->resp_rate_brpm = 0.0;
}

/* ------------------------------------------------------------------ */
/* Alarm evaluation                                                    */
/* ------------------------------------------------------------------ */

alarm_t alarm_evaluate(const vitals_t *v)
{
    alarm_t a = { ALARM_NONE, 0u };

    if (v->heart_rate_bpm < 40.0) {
        a.level = ALARM_CRITICAL; a.reasons |= ALARM_REASON_HR_LOW;
    } else if (v->heart_rate_bpm < 50.0) {
        if (a.level < ALARM_WARNING) a.level = ALARM_WARNING;
        a.reasons |= ALARM_REASON_HR_LOW;
    }
    if (v->heart_rate_bpm > 130.0) {
        a.level = ALARM_CRITICAL; a.reasons |= ALARM_REASON_HR_HIGH;
    } else if (v->heart_rate_bpm > 120.0) {
        if (a.level < ALARM_WARNING) a.level = ALARM_WARNING;
        a.reasons |= ALARM_REASON_HR_HIGH;
    }

    if (v->spo2_pct < 90.0) {
        a.level = ALARM_CRITICAL; a.reasons |= ALARM_REASON_SPO2_LOW;
    } else if (v->spo2_pct < 94.0) {
        if (a.level < ALARM_WARNING) a.level = ALARM_WARNING;
        a.reasons |= ALARM_REASON_SPO2_LOW;
    }

    if (v->resp_rate_brpm < 8.0) {
        a.level = ALARM_CRITICAL; a.reasons |= ALARM_REASON_RESP_LOW;
    } else if (v->resp_rate_brpm < 10.0) {
        if (a.level < ALARM_WARNING) a.level = ALARM_WARNING;
        a.reasons |= ALARM_REASON_RESP_LOW;
    }
    if (v->resp_rate_brpm > 30.0) {
        a.level = ALARM_CRITICAL; a.reasons |= ALARM_REASON_RESP_HIGH;
    } else if (v->resp_rate_brpm > 24.0) {
        if (a.level < ALARM_WARNING) a.level = ALARM_WARNING;
        a.reasons |= ALARM_REASON_RESP_HIGH;
    }

    return a;
}

const char *alarm_level_name(alarm_level_t level)
{
    switch (level) {
    case ALARM_NONE:     return "none";
    case ALARM_WARNING:  return "WARNING";
    case ALARM_CRITICAL: return "CRITICAL";
    }
    return "?";
}

/* ------------------------------------------------------------------ */
/* Deadline watchdog                                                   */
/* ------------------------------------------------------------------ */

void watchdog_init(watchdog_t *w, uint64_t now_ms)
{
    memset(w, 0, sizeof(*w));
    w->state = SUPERVISOR_NORMAL;
    for (int i = 0; i < SENSOR_COUNT; i++)
        w->last_heartbeat_ms[i] = now_ms;
}

void watchdog_heartbeat(watchdog_t *w, sensor_id_t id, uint64_t now_ms)
{
    w->last_heartbeat_ms[id] = now_ms;
    w->seen[id] = true;
}

bool watchdog_sensor_late(const watchdog_t *w, sensor_id_t id, uint64_t now_ms)
{
    if (!w->seen[id])
        return false;               /* grace period during start-up */
    if (now_ms < w->last_heartbeat_ms[id])
        return false;               /* clock stepped backwards      */
    return (now_ms - w->last_heartbeat_ms[id]) > watchdog_deadline_ms(id);
}

uint32_t watchdog_update(watchdog_t *w, uint64_t now_ms)
{
    uint32_t actions = 0;
    bool any_late = false;

    for (int i = 0; i < SENSOR_COUNT; i++)
        if (watchdog_sensor_late(w, (sensor_id_t)i, now_ms))
            any_late = true;

    if (w->state == SUPERVISOR_NORMAL) {
        if (any_late) {
            w->state = SUPERVISOR_SAFE;
            w->safe_since_ms = now_ms;
            w->all_fresh_since_ms = 0;
            w->fault_count++;
            actions |= WD_ACTION_RAISE_ALARM | WD_ACTION_HALT_PUMP;
            for (int i = 0; i < SENSOR_COUNT; i++) {
                if (watchdog_sensor_late(w, (sensor_id_t)i, now_ms)) {
                    actions |= WD_ACTION_RESTART_SENSOR(i);
                    w->restart_count[i]++;
                }
            }
        }
    } else { /* SUPERVISOR_SAFE */
        if (any_late) {
            w->all_fresh_since_ms = 0;      /* recovery clock resets */
        } else {
            if (w->all_fresh_since_ms == 0)
                w->all_fresh_since_ms = now_ms;
            if (now_ms - w->all_fresh_since_ms >= WATCHDOG_RECOVERY_MS) {
                w->state = SUPERVISOR_NORMAL;
                w->all_fresh_since_ms = 0;
                actions |= WD_ACTION_CLEAR_SAFE;
            }
        }
    }
    return actions;
}

/* ------------------------------------------------------------------ */
/* Pump interlock                                                      */
/* ------------------------------------------------------------------ */

void pump_init(pump_t *p)
{
    p->state = PUMP_RUNNING;
    p->halt_count = 0;
}

bool pump_update(pump_t *p, supervisor_state_t sup, alarm_level_t alarm)
{
    pump_state_t want = (sup == SUPERVISOR_NORMAL && alarm != ALARM_CRITICAL)
                      ? PUMP_RUNNING : PUMP_HALTED;
    if (want == p->state)
        return false;
    p->state = want;
    if (want == PUMP_HALTED)
        p->halt_count++;
    return true;
}

/* ------------------------------------------------------------------ */
/* Jitter statistics                                                   */
/* ------------------------------------------------------------------ */

void jitter_init(jitter_stats_t *j)
{
    memset(j, 0, sizeof(*j));
}

void jitter_record(jitter_stats_t *j, double period_ms, double actual_ms)
{
    double err = fabs(actual_ms - period_ms);
    j->samples++;
    j->sum_abs_error_ms += err;
    if (err > j->max_abs_error_ms)
        j->max_abs_error_ms = err;
    if (err > period_ms * 0.25)
        j->late_samples++;
}

double jitter_mean_abs_error_ms(const jitter_stats_t *j)
{
    return j->samples ? j->sum_abs_error_ms / (double)j->samples : 0.0;
}
