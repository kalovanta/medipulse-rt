/*
 * Host unit tests for the MediPulse RT portable core.
 * The same src/medipulse.c is compiled into the QNX target binary, so
 * green here means the safety logic that ships on QNX is verified.
 */
#include "medipulse.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures;
static int checks;

#define CHECK(cond) do {                                   \
    checks++;                                              \
    if (!(cond)) {                                         \
        failures++;                                        \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    }                                                      \
} while (0)

#define CHECK_NEAR(a, b, tol) CHECK(fabs((a) - (b)) <= (tol))

static void test_vitals_healthy_stays_healthy(void)
{
    vitals_t v; vitals_init(&v, 7u);
    faults_t f; memset(&f, 0, sizeof(f));
    for (int i = 0; i < 6000; i++) vitals_step(&v, &f, 10); /* 60 s */
    CHECK_NEAR(v.heart_rate_bpm, 72.0, 3.0);
    CHECK_NEAR(v.spo2_pct, 98.0, 1.0);
    CHECK_NEAR(v.resp_rate_brpm, 14.0, 2.0);
    CHECK(alarm_evaluate(&v).level == ALARM_NONE);
}

static void test_vitals_deterministic(void)
{
    vitals_t a, b;
    vitals_init(&a, 99u); vitals_init(&b, 99u);
    faults_t f; memset(&f, 0, sizeof(f)); f.spo2_drop = true;
    for (int i = 0; i < 1000; i++) {
        vitals_step(&a, &f, 10);
        vitals_step(&b, &f, 10);
    }
    CHECK(a.heart_rate_bpm == b.heart_rate_bpm);
    CHECK(a.spo2_pct == b.spo2_pct);
}

static void test_spo2_drop_reaches_critical(void)
{
    vitals_t v; vitals_init(&v, 1u);
    faults_t f; memset(&f, 0, sizeof(f)); f.spo2_drop = true;
    alarm_level_t worst = ALARM_NONE;
    for (int i = 0; i < 3000; i++) {           /* 30 s */
        vitals_step(&v, &f, 10);
        alarm_t a = alarm_evaluate(&v);
        if (a.level > worst) worst = a.level;
    }
    CHECK(v.spo2_pct < 90.0);
    CHECK(worst == ALARM_CRITICAL);
    CHECK(alarm_evaluate(&v).reasons & ALARM_REASON_SPO2_LOW);
}

static void test_tachycardia_and_apnea(void)
{
    vitals_t v; vitals_init(&v, 2u);
    faults_t f; memset(&f, 0, sizeof(f));
    f.tachycardia = true; f.apnea = true;
    for (int i = 0; i < 4000; i++) vitals_step(&v, &f, 10); /* 40 s */
    alarm_t a = alarm_evaluate(&v);
    CHECK(a.level == ALARM_CRITICAL);
    CHECK(a.reasons & ALARM_REASON_HR_HIGH);
    CHECK(a.reasons & ALARM_REASON_RESP_LOW);
}

static void test_alarm_threshold_boundaries(void)
{
    vitals_t v; vitals_init(&v, 3u);

    v.spo2_pct = 94.0;  CHECK(alarm_evaluate(&v).level == ALARM_NONE);
    v.spo2_pct = 93.9;  CHECK(alarm_evaluate(&v).level == ALARM_WARNING);
    v.spo2_pct = 90.0;  CHECK(alarm_evaluate(&v).level == ALARM_WARNING);
    v.spo2_pct = 89.9;  CHECK(alarm_evaluate(&v).level == ALARM_CRITICAL);
    v.spo2_pct = 98.0;

    v.heart_rate_bpm = 120.0; CHECK(alarm_evaluate(&v).level == ALARM_NONE);
    v.heart_rate_bpm = 130.0; CHECK(alarm_evaluate(&v).level == ALARM_WARNING);
    v.heart_rate_bpm = 131.0; CHECK(alarm_evaluate(&v).level == ALARM_CRITICAL);
    v.heart_rate_bpm = 40.0;  CHECK(alarm_evaluate(&v).level == ALARM_WARNING);
    v.heart_rate_bpm = 39.0;  CHECK(alarm_evaluate(&v).level == ALARM_CRITICAL);
}

static void beat_all(watchdog_t *w, uint64_t now)
{
    for (int i = 0; i < SENSOR_COUNT; i++)
        watchdog_heartbeat(w, (sensor_id_t)i, now);
}

static void test_watchdog_healthy_never_trips(void)
{
    watchdog_t w; watchdog_init(&w, 0);
    for (uint64_t now = 0; now <= 60000; now += 10) {
        /* heartbeat each sensor at its own period */
        for (int i = 0; i < SENSOR_COUNT; i++)
            if (now % sensor_period_ms[i] == 0)
                watchdog_heartbeat(&w, (sensor_id_t)i, now);
        CHECK(watchdog_update(&w, now) == 0);
    }
    CHECK(w.state == SUPERVISOR_NORMAL);
    CHECK(w.fault_count == 0);
}

static void test_watchdog_deadline_and_safe_state(void)
{
    watchdog_t w; watchdog_init(&w, 0);
    beat_all(&w, 0);
    /* ECG deadline = 2*100 + 50 = 250 ms.  At exactly 250: not late. */
    CHECK(!watchdog_sensor_late(&w, SENSOR_ECG, 250));
    CHECK(watchdog_sensor_late(&w, SENSOR_ECG, 251));

    uint32_t actions = watchdog_update(&w, 251);
    CHECK(w.state == SUPERVISOR_SAFE);
    CHECK(actions & WD_ACTION_RAISE_ALARM);
    CHECK(actions & WD_ACTION_HALT_PUMP);
    CHECK(actions & WD_ACTION_RESTART_SENSOR(SENSOR_ECG));
    CHECK(!(actions & WD_ACTION_RESTART_SENSOR(SENSOR_SPO2)));
    CHECK(w.restart_count[SENSOR_ECG] == 1);
    CHECK(w.fault_count == 1);

    /* Staying late must not re-fire the entry actions. */
    CHECK(watchdog_update(&w, 300) == 0);
    CHECK(w.fault_count == 1);
}

static void test_watchdog_recovery_hysteresis(void)
{
    watchdog_t w; watchdog_init(&w, 0);
    beat_all(&w, 0);
    watchdog_update(&w, 1000);                 /* everything late */
    CHECK(w.state == SUPERVISOR_SAFE);

    beat_all(&w, 1000);
    /* Fresh, but recovery needs 1000 ms of continuous freshness. */
    CHECK(watchdog_update(&w, 1000) == 0);
    beat_all(&w, 1500);
    beat_all(&w, 1750);
    beat_all(&w, 1999);
    CHECK(watchdog_update(&w, 1999) == 0);     /* 999 ms: not yet */
    CHECK(w.state == SUPERVISOR_SAFE);
    beat_all(&w, 2000);
    uint32_t actions = watchdog_update(&w, 2000);
    CHECK(actions & WD_ACTION_CLEAR_SAFE);
    CHECK(w.state == SUPERVISOR_NORMAL);
}

static void test_watchdog_flapping_resets_recovery(void)
{
    watchdog_t w; watchdog_init(&w, 0);
    beat_all(&w, 0);
    watchdog_update(&w, 1000);                 /* SAFE */
    beat_all(&w, 1000);
    watchdog_update(&w, 1000);                 /* fresh clock starts */
    beat_all(&w, 1400);
    /* ECG goes late again at 1400+251 while others stay fresh. */
    watchdog_heartbeat(&w, SENSOR_SPO2, 1651);
    watchdog_heartbeat(&w, SENSOR_RESP, 1651);
    watchdog_update(&w, 1651);                 /* late -> reset clock */
    beat_all(&w, 1700);
    watchdog_update(&w, 1700);
    beat_all(&w, 2699);
    CHECK(watchdog_update(&w, 2699) == 0);     /* 999 ms: not yet */
    beat_all(&w, 2700);
    CHECK(watchdog_update(&w, 2700) & WD_ACTION_CLEAR_SAFE);
}

static void test_watchdog_startup_grace(void)
{
    watchdog_t w; watchdog_init(&w, 0);
    /* No heartbeats at all yet: start-up must not trip the watchdog. */
    CHECK(watchdog_update(&w, 100000) == 0);
    CHECK(w.state == SUPERVISOR_NORMAL);
}

static void test_pump_interlock(void)
{
    pump_t p; pump_init(&p);
    CHECK(p.state == PUMP_RUNNING);
    CHECK(!pump_update(&p, SUPERVISOR_NORMAL, ALARM_WARNING));
    CHECK(pump_update(&p, SUPERVISOR_NORMAL, ALARM_CRITICAL));
    CHECK(p.state == PUMP_HALTED);
    CHECK(p.halt_count == 1);
    CHECK(pump_update(&p, SUPERVISOR_NORMAL, ALARM_NONE));
    CHECK(p.state == PUMP_RUNNING);
    CHECK(pump_update(&p, SUPERVISOR_SAFE, ALARM_NONE));
    CHECK(p.state == PUMP_HALTED);
    CHECK(p.halt_count == 2);
}

static void test_jitter_stats(void)
{
    jitter_stats_t j; jitter_init(&j);
    CHECK(jitter_mean_abs_error_ms(&j) == 0.0);
    jitter_record(&j, 100.0, 100.0);
    jitter_record(&j, 100.0, 110.0);
    jitter_record(&j, 100.0, 140.0);           /* >25 % late */
    CHECK(j.samples == 3);
    CHECK(j.late_samples == 1);
    CHECK_NEAR(j.max_abs_error_ms, 40.0, 1e-9);
    CHECK_NEAR(jitter_mean_abs_error_ms(&j), 50.0 / 3.0, 1e-9);
}

int main(void)
{
    test_vitals_healthy_stays_healthy();
    test_vitals_deterministic();
    test_spo2_drop_reaches_critical();
    test_tachycardia_and_apnea();
    test_alarm_threshold_boundaries();
    test_watchdog_healthy_never_trips();
    test_watchdog_deadline_and_safe_state();
    test_watchdog_recovery_hysteresis();
    test_watchdog_flapping_resets_recovery();
    test_watchdog_startup_grace();
    test_pump_interlock();
    test_jitter_stats();

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
