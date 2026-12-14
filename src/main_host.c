/*
 * MediPulse RT — host demonstration / logic exerciser.
 *
 * Runs the identical portable core (src/medipulse.c) that ships in the
 * QNX binary, on a simulated clock, so the safety behaviour can be
 * demonstrated and regression-tested without the QNX SDP.  On target,
 * src/main_qnx.c replaces this file: sensor threads are driven by
 * CLOCK_MONOTONIC timer pulses and commands arrive through the
 * /dev/medipulse resource manager instead of this scripted schedule.
 *
 * Usage: medipulse_host [--seconds N] [--quiet]
 * Default script: healthy -> SpO2 drop (critical alarm, pump halts)
 * -> fault clears -> ECG sensor stalls (watchdog safe state) ->
 * sensor recovers -> supervisor clears after the recovery hysteresis.
 */
#include "medipulse.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TICK_MS 10u

int main(int argc, char **argv)
{
    uint32_t seconds = 30;
    bool quiet = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc)
            seconds = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--quiet") == 0)
            quiet = true;
        else {
            fprintf(stderr, "usage: %s [--seconds N] [--quiet]\n", argv[0]);
            return 2;
        }
    }

    vitals_t   vitals;  vitals_init(&vitals, 42u);
    faults_t   faults;  memset(&faults, 0, sizeof(faults));
    watchdog_t wd;      watchdog_init(&wd, 0);
    pump_t     pump;    pump_init(&pump);
    jitter_stats_t jitter[SENSOR_COUNT];
    for (int i = 0; i < SENSOR_COUNT; i++) jitter_init(&jitter[i]);

    uint64_t next_beat[SENSOR_COUNT];
    for (int i = 0; i < SENSOR_COUNT; i++) next_beat[i] = sensor_period_ms[i];

    alarm_level_t prev_alarm = ALARM_NONE;
    printf("MediPulse RT host demo (%u s simulated)\n", seconds);
    printf(" t(s)   HR   SpO2  Resp  alarm     supervisor  pump\n");

    for (uint64_t now = 0; now <= (uint64_t)seconds * 1000u; now += TICK_MS) {
        /* Scripted fault schedule (the demo storyline). */
        faults.spo2_drop = (now >= 4000 && now < 14000);
        faults.sensor_stall[SENSOR_ECG] = (now >= 18000 && now < 22000);

        vitals_step(&vitals, &faults, TICK_MS);

        for (int i = 0; i < SENSOR_COUNT; i++) {
            if (now >= next_beat[i]) {
                if (!faults.sensor_stall[i]) {
                    watchdog_heartbeat(&wd, (sensor_id_t)i, now);
                    jitter_record(&jitter[i], sensor_period_ms[i],
                                  (double)sensor_period_ms[i]);
                }
                next_beat[i] += sensor_period_ms[i];
            }
        }

        uint32_t actions = watchdog_update(&wd, now);
        if (actions & WD_ACTION_RAISE_ALARM)
            printf("[%5.1f] WATCHDOG: deadline missed -> SAFE STATE, "
                   "alarm raised, pump halted\n", now / 1000.0);
        for (int i = 0; i < SENSOR_COUNT; i++)
            if (actions & WD_ACTION_RESTART_SENSOR(i))
                printf("[%5.1f] WATCHDOG: supervised restart of %s sensor "
                       "(count %u)\n", now / 1000.0, sensor_name[i],
                       wd.restart_count[i]);
        if (actions & WD_ACTION_CLEAR_SAFE)
            printf("[%5.1f] WATCHDOG: all sensors fresh for %u ms -> "
                   "supervisor NORMAL\n", now / 1000.0, WATCHDOG_RECOVERY_MS);

        alarm_t alarm = alarm_evaluate(&vitals);
        if (alarm.level != prev_alarm) {
            printf("[%5.1f] ALARM level %s (reasons 0x%02x)\n",
                   now / 1000.0, alarm_level_name(alarm.level), alarm.reasons);
            prev_alarm = alarm.level;
        }
        if (pump_update(&pump, wd.state, alarm.level))
            printf("[%5.1f] PUMP %s\n", now / 1000.0,
                   pump.state == PUMP_RUNNING ? "RUNNING" : "HALTED");

        if (!quiet && now % 1000u == 0)
            printf("%5.1f  %4.0f  %4.1f  %4.0f  %-9s %-11s %s\n",
                   now / 1000.0, vitals.heart_rate_bpm, vitals.spo2_pct,
                   vitals.resp_rate_brpm, alarm_level_name(alarm.level),
                   wd.state == SUPERVISOR_NORMAL ? "NORMAL" : "SAFE",
                   pump.state == PUMP_RUNNING ? "RUNNING" : "HALTED");
    }

    printf("summary: watchdog faults=%u restarts(ecg/spo2/resp)=%u/%u/%u "
           "pump halts=%u final pump=%s\n",
           wd.fault_count, wd.restart_count[0], wd.restart_count[1],
           wd.restart_count[2], pump.halt_count,
           pump.state == PUMP_RUNNING ? "RUNNING" : "HALTED");
    return (wd.fault_count == 1 && pump.halt_count == 2 &&
            pump.state == PUMP_RUNNING) ? 0 : 1;
}
