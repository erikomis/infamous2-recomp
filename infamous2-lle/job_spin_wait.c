/* job_spin_wait.c: the main PPU thread's two busy-waits on SPU jobs can give
 * the core up between passes that changed nothing.
 *
 * The loops (pINT profile, 2026-12-27: 15% of the main thread's wall time,
 * ~7.8 ms a frame, spent spinning on-CPU on the noslow cores the SPU workers
 * also run on):
 *
 *   loop 0  func_0032E030, guest 0x0032E6C0-0x0032E7F0: the job scheduler's
 *           scan. Same engine and shape as inFAMOUS 1's func_00287B60 (see
 *           infamous1-lle/anim_wait.c): for each pending entry whose done[]
 *           byte is clear it asks the entry (a virtual call) whether its job
 *           is finished; 2 means yes and sets done[i] (0x0032E7F0). When a pass
 *           leaves entries pending it narrows [lo, hi) and starts again at
 *           0x0032E6D4, the restart.
 *   loop 1  func_0029A8EC: the task loop. It walks a task list; a task whose
 *           job is not done yet (func_0038ABF8 -> func_0054C730, the minimum of
 *           the seven u16 counters the SPU job manager advances) is skipped,
 *           one that is ready is taken and run (0x0029A9B4). At the end of the
 *           list (0x0029AB38, after func_006976C0) it starts over while the
 *           pending count is not zero (the branch back to 0x0029A948).
 *
 * tools/liftopt/gen_spinwait.py (an Android liftopt pass) puts two calls into
 * each loop: inf2_spin_done(n) where an entry or task is completed, and
 * inf2_spin_pass(n) on the restart path, so it runs once per pass that left
 * work pending. Neither takes the context or writes guest memory: whatever
 * they do, the loop computes what it computed before, only later or not.
 *
 * INFAMOUS2_JOB_NAP_US=<us> (0 or unset: off, the call returns at once).
 * Once one wait has spun for INFAMOUS2_JOB_SPIN_US (default 50) us with no
 * pass completing anything, each further pass that completed nothing first
 * naps that long (nanosleep; inFAMOUS 1 ships 50, its PPU_SPIN_NAP_US). A pass
 * that completed something starts a new wait, and so does a gap of more than
 * 2 naps + 100 us since the previous pass. What is left to chance is time
 * only: a pass after a nap runs at most one nap later than it would have.
 * INFAMOUS2_JOB_NAP_AB=<s> (measurement aid): naps only in every other
 * stretch of that many seconds of the monotonic clock, and logs
 * "[job-nap] AB on|off" (with the process's CPU and wall ms) where a stretch
 * begins, so one run compares both
 * (its own period: PS3RECOMP_AB_PERIOD would also flip SPU_CH_GENWAIT and the
 * native render-list job).
 * INFAMOUS2_JOB_NAP_STATS=1: every 10 s, "[job-nap]" per loop on stderr.
 */
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <sys/resource.h>

void inf2_spin_done(int loop);
void inf2_spin_pass(int loop);

typedef struct { int64_t first, last; int progress; } spin_wait_t;
static _Thread_local spin_wait_t t_sw[2];

static _Atomic int64_t s_nap_ns = -1;   /* -1 not read yet, 0 off */
static int64_t s_spin_ns = 50000;
static int s_stats;
static double s_ab_s;                    /* INFAMOUS2_JOB_NAP_AB, 0 = off */
static _Atomic int s_ab_last = -1;
static _Atomic unsigned long long s_n_pass[2], s_n_nap[2], s_ns_nap[2], s_next_log;

static int64_t sw_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

static __attribute__((noinline, cold)) int64_t sw_knobs(void)
{
    const char* e = getenv("INFAMOUS2_JOB_NAP_US");
    const char* s = getenv("INFAMOUS2_JOB_SPIN_US");
    const char* st = getenv("INFAMOUS2_JOB_NAP_STATS");
    const char* ab = getenv("INFAMOUS2_JOB_NAP_AB");
    s_ab_s = ab && *ab ? atof(ab) : 0.0;
    if (s_ab_s < 0.0) s_ab_s = 0.0;
    long long nap = e && *e ? atoll(e) : 0, spin = s && *s ? atoll(s) : 50;
    nap = nap < 0 ? 0 : nap > 1000 ? 1000 : nap;
    spin = spin < 0 ? 0 : spin > 10000 ? 10000 : spin;
    s_spin_ns = spin * 1000;
    s_stats = st && atoi(st) > 0;
    if (nap)
        fprintf(stderr, "[job-nap] on: the main thread's job waits (func_0032E030 scan, func_0029A8EC task loop) "
                        "nap %lld us per idle pass after %lld us of spinning%s\n", nap, spin,
                s_ab_s > 0.0 ? " (in-run A/B: INFAMOUS2_JOB_NAP_AB)" : "");
    atomic_store_explicit(&s_nap_ns, nap * 1000, memory_order_release);
    return nap * 1000;
}

static void sw_log(int64_t now)
{
    unsigned long long due = atomic_load_explicit(&s_next_log, memory_order_relaxed);
    if (!due) { atomic_store_explicit(&s_next_log, (unsigned long long)now + 10000000000ull, memory_order_relaxed); return; }
    if ((unsigned long long)now < due ||
        !atomic_compare_exchange_strong(&s_next_log, &due, (unsigned long long)now + 10000000000ull)) return;
    unsigned long long p[2], n[2], t[2];
    for (int i = 0; i < 2; i++) {
        p[i] = atomic_exchange_explicit(&s_n_pass[i], 0, memory_order_relaxed);
        n[i] = atomic_exchange_explicit(&s_n_nap[i], 0, memory_order_relaxed);
        t[i] = atomic_exchange_explicit(&s_ns_nap[i], 0, memory_order_relaxed);
    }
    fprintf(stderr, "[job-nap] last 10 s: scan %llu idle passes, %llu naps (%.1f ms) | task loop %llu idle passes, "
                    "%llu naps (%.1f ms)\n", p[0], n[0], (double)t[0] / 1e6, p[1], n[1], (double)t[1] / 1e6);
}

/* INFAMOUS2_JOB_NAP_AB: 1 = nap in this stretch. */
static int sw_ab_on(int64_t now)
{
    if (s_ab_s <= 0.0) return 1;
    const int on = (((long long)((double)now * 1e-9 / s_ab_s)) & 1) == 0;
    if (atomic_exchange_explicit(&s_ab_last, on, memory_order_relaxed) != on) {
        /* with the process's CPU time so far, for CPU per stretch */
        struct rusage ru;
        getrusage(RUSAGE_SELF, &ru);
        fprintf(stderr, "[job-nap] AB %s cpu_ms=%lld wall_ms=%lld\n", on ? "on" : "off",
                (long long)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000 + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1000,
                (long long)(now / 1000000));
    }
    return on;
}

void inf2_spin_done(int loop)
{
    t_sw[loop & 1].progress = 1;
}

void inf2_spin_pass(int loop)
{
    int64_t nap = atomic_load_explicit(&s_nap_ns, memory_order_relaxed);
    if (__builtin_expect(nap < 0, 0)) nap = sw_knobs();
    spin_wait_t* w = &t_sw[loop & 1];
    const int progress = w->progress;
    w->progress = 0;
    if (__builtin_expect(!nap, 1)) return;
    const int64_t now = sw_now_ns();
    if (progress || now - w->last > 2 * nap + 100000) w->first = now;   /* a new wait */
    w->last = now;
    if (s_stats && !progress) atomic_fetch_add_explicit(&s_n_pass[loop & 1], 1, memory_order_relaxed);
    if (!sw_ab_on(now) || now - w->first < s_spin_ns) {
        if (s_stats) sw_log(now);
        return;
    }
    struct timespec d = { 0, (long)nap };
    nanosleep(&d, NULL);
    if (s_stats) {
        const int64_t t = sw_now_ns();
        atomic_fetch_add_explicit(&s_n_nap[loop & 1], 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&s_ns_nap[loop & 1], (unsigned long long)(t - now), memory_order_relaxed);
        sw_log(t);
    }
}
