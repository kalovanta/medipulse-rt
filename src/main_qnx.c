/*
 * MediPulse RT — QNX 8.0 target application.
 *
 * Architecture (the QNX-native part of the project):
 *
 *   sensor threads (ECG 100 ms / SpO2 500 ms / Resp 1000 ms)
 *       |  CLOCK_MONOTONIC timers delivering QNX pulses
 *       v
 *   supervisor thread (10 ms tick, highest priority)
 *       - steps the vitals simulation, evaluates alarms
 *       - deadline watchdog: missed heartbeat -> SAFE state
 *       - pump interlock: halted on critical alarm or SAFE state
 *       - supervised restart of a stalled sensor task
 *       |
 *   /dev/medipulse  <-- QNX resource manager (this process)
 *       cat  /dev/medipulse            -> live status snapshot
 *       echo "inject spo2-drop on"  > /dev/medipulse
 *       echo "stall ecg on"         > /dev/medipulse
 *       echo "reset"                > /dev/medipulse
 *
 * Shared state is protected by a PTHREAD_PRIO_INHERIT mutex so a
 * low-priority resource-manager client can never unboundedly block
 * the supervisor — bounded priority inversion, the medical-device
 * textbook case for QNX's priority-inheritance support.
 *
 * Build with the QNX SDP 8.0 toolchain:  make qnx   (see Makefile)
 * The portable safety logic is src/medipulse.c, unit-tested on host.
 */
/* Feature macros must precede every system header: with strict
 * -std=c11, QNX hides CLOCK_MONOTONIC/clock_gettime/timer_create
 * and SIGEV_PULSE_INIT otherwise (first qcc build, SDP 8.0
 * build 141). */
#define _POSIX_C_SOURCE 200809L
#define _QNX_SOURCE
#ifndef __QNX__
#include <stdio.h>
int main(void)
{
    fprintf(stderr, "main_qnx.c must be built with qcc for QNX 8.0; "
                    "use `make host` for the host demo.\n");
    return 1;
}
#else

#include "medipulse.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/stat.h>
#include <sys/types.h>
/* iofunc.h must come before dispatch.h/resmgr.h: it defines
 * RESMGR_OCB_T as struct _iofunc_ocb, otherwise resmgr defaults
 * the io-function OCB type to void and the handlers below do not
 * match resmgr_io_funcs_t. */
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/resmgr.h>
#ifdef MEDIPULSE_SLOG2
#include <sys/slog2.h>
#endif

#define PULSE_SENSOR   1
#define PULSE_TICK     2
#define SUPERVISOR_TICK_MS 10u

/* ------------------------------------------------------------------ */
/* Shared state                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    pthread_mutex_t lock;               /* PTHREAD_PRIO_INHERIT */
    vitals_t   vitals;
    faults_t   faults;
    watchdog_t watchdog;
    pump_t     pump;
    jitter_stats_t jitter[SENSOR_COUNT];
    bool       restart_requested[SENSOR_COUNT];
    alarm_level_t last_alarm;
    uint64_t   start_ms;
} shared_t;

static shared_t g;
#ifdef MEDIPULSE_SLOG2
static slog2_buffer_t g_slog;
#endif

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void log_msg(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    printf("[%7.3f] %s\n", (now_ms() - g.start_ms) / 1000.0, buf);
    fflush(stdout);
#ifdef MEDIPULSE_SLOG2
    if (g_slog)
        slog2c(g_slog, 0, SLOG2_INFO, buf);
#endif
}

/* ------------------------------------------------------------------ */
/* Periodic timer pulses                                               */
/* ------------------------------------------------------------------ */

typedef struct {
    int     chid;
    int     coid;
    timer_t timer;
} pulse_timer_t;

static int pulse_timer_start(pulse_timer_t *pt, uint32_t period_ms, int code)
{
    struct sigevent ev;
    struct itimerspec it;

    pt->chid = ChannelCreate(0);
    if (pt->chid == -1) return -1;
    pt->coid = ConnectAttach(0, 0, pt->chid, _NTO_SIDE_CHANNEL, 0);
    if (pt->coid == -1) return -1;

    /* Pulse at the calling thread's own priority. (getprio() from
     * older QNX examples does not exist in SDP 8.0.) */
    int policy = SCHED_FIFO;
    struct sched_param param;
    memset(&param, 0, sizeof(param));
    param.sched_priority = 10;
    pthread_getschedparam(pthread_self(), &policy, &param);
    SIGEV_PULSE_INIT(&ev, pt->coid, param.sched_priority, code, 0);
    if (timer_create(CLOCK_MONOTONIC, &ev, &pt->timer) == -1)
        return -1;

    it.it_value.tv_sec     = period_ms / 1000u;
    it.it_value.tv_nsec    = (long)(period_ms % 1000u) * 1000000L;
    it.it_interval         = it.it_value;
    return timer_settime(pt->timer, 0, &it, NULL);
}

static void set_thread_priority(int priority)
{
    struct sched_param param;
    memset(&param, 0, sizeof(param));
    param.sched_priority = priority;
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
}

/* ------------------------------------------------------------------ */
/* Sensor tasks                                                        */
/* ------------------------------------------------------------------ */

static void *sensor_thread(void *arg)
{
    sensor_id_t id = (sensor_id_t)(intptr_t)arg;
    static const int priorities[SENSOR_COUNT] = { 25, 20, 15 };
    pulse_timer_t pt;
    struct _pulse pulse;
    uint64_t prev_ms = 0;

    set_thread_priority(priorities[id]);
    if (pulse_timer_start(&pt, sensor_period_ms[id], PULSE_SENSOR) != 0) {
        log_msg("FATAL: %s sensor timer failed: %s",
                sensor_name[id], strerror(errno));
        return NULL;
    }
    log_msg("%s sensor task running (period %u ms, prio %d)",
            sensor_name[id], sensor_period_ms[id], priorities[id]);

    for (;;) {
        if (MsgReceivePulse(pt.chid, &pulse, sizeof(pulse), NULL) == -1)
            continue;
        uint64_t now = now_ms();

        pthread_mutex_lock(&g.lock);
        if (g.restart_requested[id]) {
            /* Supervised restart: resynchronise the task, clear the
             * injected stall, and resume heartbeats.  (A production
             * build would additionally respawn the process; the
             * supervisor contract — detect, safe-state, restart,
             * hysteresis before recovery — is identical.) */
            g.restart_requested[id] = false;
            g.faults.sensor_stall[id] = false;
            prev_ms = 0;
            log_msg("%s sensor restarted by supervisor, resynchronised",
                    sensor_name[id]);
        }
        if (!g.faults.sensor_stall[id]) {
            watchdog_heartbeat(&g.watchdog, id, now);
            if (prev_ms != 0)
                jitter_record(&g.jitter[id], sensor_period_ms[id],
                              (double)(now - prev_ms));
            prev_ms = now;
        }
        pthread_mutex_unlock(&g.lock);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Supervisor task                                                     */
/* ------------------------------------------------------------------ */

static void *supervisor_thread(void *arg)
{
    (void)arg;
    pulse_timer_t pt;
    struct _pulse pulse;
    uint64_t last_dashboard_ms = 0;

    set_thread_priority(30);            /* above every sensor task */
    if (pulse_timer_start(&pt, SUPERVISOR_TICK_MS, PULSE_TICK) != 0) {
        log_msg("FATAL: supervisor timer failed: %s", strerror(errno));
        return NULL;
    }
    log_msg("supervisor running (tick %u ms, prio 30)", SUPERVISOR_TICK_MS);

    for (;;) {
        if (MsgReceivePulse(pt.chid, &pulse, sizeof(pulse), NULL) == -1)
            continue;
        uint64_t now = now_ms();

        pthread_mutex_lock(&g.lock);
        vitals_step(&g.vitals, &g.faults, SUPERVISOR_TICK_MS);

        uint32_t actions = watchdog_update(&g.watchdog, now);
        if (actions & WD_ACTION_RAISE_ALARM)
            log_msg("WATCHDOG: deadline missed -> SAFE STATE, pump halted");
        for (int i = 0; i < SENSOR_COUNT; i++) {
            if (actions & WD_ACTION_RESTART_SENSOR(i)) {
                g.restart_requested[i] = true;
                log_msg("WATCHDOG: supervised restart requested for %s",
                        sensor_name[i]);
            }
        }
        if (actions & WD_ACTION_CLEAR_SAFE)
            log_msg("WATCHDOG: sensors fresh for %u ms -> NORMAL",
                    WATCHDOG_RECOVERY_MS);

        alarm_t alarm = alarm_evaluate(&g.vitals);
        if (alarm.level != g.last_alarm) {
            log_msg("ALARM %s (reasons 0x%02x)",
                    alarm_level_name(alarm.level), alarm.reasons);
            g.last_alarm = alarm.level;
        }
        if (pump_update(&g.pump, g.watchdog.state, alarm.level))
            log_msg("PUMP %s",
                    g.pump.state == PUMP_RUNNING ? "RUNNING" : "HALTED");

        if (now - last_dashboard_ms >= 1000u) {
            last_dashboard_ms = now;
            printf("  HR %3.0f bpm | SpO2 %4.1f %% | Resp %2.0f /min | "
                   "alarm %-8s | supervisor %-6s | pump %s | "
                   "jitter mean/max ms ecg %.2f/%.2f spo2 %.2f/%.2f "
                   "resp %.2f/%.2f\n",
                   g.vitals.heart_rate_bpm, g.vitals.spo2_pct,
                   g.vitals.resp_rate_brpm, alarm_level_name(alarm.level),
                   g.watchdog.state == SUPERVISOR_NORMAL ? "NORMAL" : "SAFE",
                   g.pump.state == PUMP_RUNNING ? "RUNNING" : "HALTED",
                   jitter_mean_abs_error_ms(&g.jitter[SENSOR_ECG]),
                   g.jitter[SENSOR_ECG].max_abs_error_ms,
                   jitter_mean_abs_error_ms(&g.jitter[SENSOR_SPO2]),
                   g.jitter[SENSOR_SPO2].max_abs_error_ms,
                   jitter_mean_abs_error_ms(&g.jitter[SENSOR_RESP]),
                   g.jitter[SENSOR_RESP].max_abs_error_ms);
            fflush(stdout);
        }
        pthread_mutex_unlock(&g.lock);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* /dev/medipulse resource manager                                     */
/* ------------------------------------------------------------------ */

static int format_status(char *buf, size_t len)
{
    pthread_mutex_lock(&g.lock);
    alarm_t alarm = alarm_evaluate(&g.vitals);
    int n = snprintf(buf, len,
        "MediPulse RT status\n"
        "  heart_rate_bpm : %.1f\n"
        "  spo2_pct       : %.1f\n"
        "  resp_rate_brpm : %.1f\n"
        "  alarm          : %s (reasons 0x%02x)\n"
        "  supervisor     : %s (faults %u)\n"
        "  pump           : %s (halts %u)\n"
        "  restarts       : ecg %u, spo2 %u, resp %u\n"
        "  jitter mean ms : ecg %.3f, spo2 %.3f, resp %.3f\n"
        "commands: inject spo2-drop|tachycardia|apnea on|off ; "
        "stall ecg|spo2|resp on|off ; reset\n",
        g.vitals.heart_rate_bpm, g.vitals.spo2_pct, g.vitals.resp_rate_brpm,
        alarm_level_name(alarm.level), alarm.reasons,
        g.watchdog.state == SUPERVISOR_NORMAL ? "NORMAL" : "SAFE",
        g.watchdog.fault_count,
        g.pump.state == PUMP_RUNNING ? "RUNNING" : "HALTED",
        g.pump.halt_count,
        g.watchdog.restart_count[SENSOR_ECG],
        g.watchdog.restart_count[SENSOR_SPO2],
        g.watchdog.restart_count[SENSOR_RESP],
        jitter_mean_abs_error_ms(&g.jitter[SENSOR_ECG]),
        jitter_mean_abs_error_ms(&g.jitter[SENSOR_SPO2]),
        jitter_mean_abs_error_ms(&g.jitter[SENSOR_RESP]));
    pthread_mutex_unlock(&g.lock);
    return n;
}

static void handle_command(const char *cmd)
{
    char a[32] = "", b[32] = "", c[32] = "";
    sscanf(cmd, "%31s %31s %31s", a, b, c);
    bool on = (strcmp(c, "on") == 0);

    pthread_mutex_lock(&g.lock);
    if (strcmp(a, "inject") == 0 && strcmp(b, "spo2-drop") == 0)
        g.faults.spo2_drop = on;
    else if (strcmp(a, "inject") == 0 && strcmp(b, "tachycardia") == 0)
        g.faults.tachycardia = on;
    else if (strcmp(a, "inject") == 0 && strcmp(b, "apnea") == 0)
        g.faults.apnea = on;
    else if (strcmp(a, "stall") == 0) {
        for (int i = 0; i < SENSOR_COUNT; i++)
            if (strcmp(b, sensor_name[i]) == 0)
                g.faults.sensor_stall[i] = on;
    } else if (strcmp(a, "reset") == 0) {
        memset(&g.faults, 0, sizeof(g.faults));
    }
    pthread_mutex_unlock(&g.lock);
    log_msg("command via /dev/medipulse: %s %s %s", a, b, c);
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;

    char buf[1024];
    int len = format_status(buf, sizeof(buf));
    if (len < 0) len = 0;
    if (len >= (int)sizeof(buf)) len = (int)sizeof(buf) - 1;

    int nbytes = len - (int)ocb->offset;
    if (nbytes <= 0) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }
    if (nbytes > (int)msg->i.nbytes)
        nbytes = (int)msg->i.nbytes;
    resmgr_msgwrite(ctp, buf + ocb->offset, nbytes, 0);
    ocb->offset += nbytes;
    ocb->attr->flags |= IOFUNC_ATTR_ATIME;
    _IO_SET_READ_NBYTES(ctp, nbytes);
    return _RESMGR_NPARTS(0);
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, iofunc_ocb_t *ocb)
{
    int status = iofunc_write_verify(ctp, msg, ocb, NULL);
    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;

    char buf[128];
    int n = msg->i.nbytes;
    if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
    resmgr_msgread(ctp, buf, n, sizeof(msg->i));
    buf[n] = '\0';
    handle_command(buf);

    _IO_SET_WRITE_NBYTES(ctp, msg->i.nbytes);
    ocb->attr->flags |= IOFUNC_ATTR_MTIME;
    return _RESMGR_NPARTS(0);
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int main(void)
{
    pthread_mutexattr_t mattr;
    pthread_t tid;

    memset(&g, 0, sizeof(g));
    g.start_ms = now_ms();
    vitals_init(&g.vitals, 42u);
    watchdog_init(&g.watchdog, g.start_ms);
    pump_init(&g.pump);
    for (int i = 0; i < SENSOR_COUNT; i++)
        jitter_init(&g.jitter[i]);

    pthread_mutexattr_init(&mattr);
    pthread_mutexattr_setprotocol(&mattr, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&g.lock, &mattr);

#ifdef MEDIPULSE_SLOG2
    slog2_buffer_set_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.buffer_set_name = "medipulse";
    cfg.num_buffers = 1;
    cfg.verbosity_level = SLOG2_INFO;
    cfg.buffer_config[0].buffer_name = "main";
    cfg.buffer_config[0].num_pages = 4;
    slog2_register(&cfg, &g_slog, 0);
#endif

    log_msg("MediPulse RT starting on QNX 8.0 "
            "(simulated patient monitor — not a medical device)");

    pthread_create(&tid, NULL, supervisor_thread, NULL);
    for (int i = 0; i < SENSOR_COUNT; i++)
        pthread_create(&tid, NULL, sensor_thread, (void *)(intptr_t)i);

    /* Resource manager: /dev/medipulse */
    dispatch_t *dpp = dispatch_create();
    if (dpp == NULL) {
        log_msg("FATAL: dispatch_create: %s", strerror(errno));
        return 1;
    }
    resmgr_connect_funcs_t connect_funcs;
    resmgr_io_funcs_t io_funcs;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                     _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read  = io_read;
    io_funcs.write = io_write;

    iofunc_attr_t attr;
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;

    if (resmgr_attach(dpp, &rattr, "/dev/medipulse", _FTYPE_ANY, 0,
                      &connect_funcs, &io_funcs, &attr) == -1) {
        log_msg("FATAL: resmgr_attach /dev/medipulse: %s", strerror(errno));
        return 1;
    }
    log_msg("resource manager attached at /dev/medipulse");

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        ctp = dispatch_block(ctp);
        if (ctp == NULL) {
            log_msg("dispatch_block: %s", strerror(errno));
            return 1;
        }
        dispatch_handler(ctp);
    }
    return 0;
}
#endif /* __QNX__ */
