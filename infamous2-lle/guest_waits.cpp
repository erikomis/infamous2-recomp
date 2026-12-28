/* PS3_GUEST_WAIT_EVENT=<mask>: inFAMOUS 2's hottest usleep poll loops wait
 * for their event instead.
 *
 * The main thread (tid 1) spends most of every frame waiting for someone
 * else -- the SPUs, the RSX, the light-task kicker -- and it waits by polling
 * with sys_timer_usleep(1), (5) and (10): 60-80 thousand calls a second on
 * the Mac (PS3_POLLTOP, PS3_USLEEP_STATS), each one a kernel sleep and a
 * wake-up. A host sleep of a few microseconds takes as long as the host's
 * timer slack and wake-up path allow (~6-15 us on the Mac, 50 us and more on
 * Linux/Android by default), so each poll is also that much latency on the
 * hand-off it waits for.
 *
 * The loops, by the guest return address (lr) their usleep is called with:
 *
 *   bit 0 (1)  func_00350CE0  lr 1EF2A0/350D78/35114C  usleep(10)
 *              while (light->state != 4) -- the light tasks are done. The
 *              "SPU Light Task Kicker" thread stores 4 and goes straight
 *              into sys_semaphore_wait; that syscall is the signal.
 *   bit 1 (2)  func_00350C2C  lr 350C54/350C88, states 0 and 1
 *              usleep(900) / usleep(100): the kicker waits for a label the
 *              RSX writes. Its sleep is cut short by the next RSX label
 *              write (g_rsx_label_write_hook), never lengthened.
 *   bit 2 (4)  func_0038AA14  lr 38AA3C/38AA7C/38AAA4  usleep(1)
 *              func_0038B43C  lr 38B4C8/38B4F4/38B520  usleep(1)
 *              the job manager's "is this job list / this job done" loops,
 *              over counters the SPUs update with PUTLLC in the list header
 *              ([mgr+0x80] + 0x40 + list*16). The toolkit's line watch
 *              (ps3_linewatch_wait) wakes on the SPU's write.
 *   bit 3 (8)  func_0013ACE8  lr 13C280  usleep(5)
 *              while ((int)(control->ref - want) < 0) -- the RSX has not
 *              reached this frame's fence. cellGcm_ref_wait wakes when the
 *              FIFO walker queues one.
 *
 * Every wait has a timeout (PS3_GUEST_WAIT_MAX_US, default 1000; the job
 * waits PS3_GUEST_WAIT_JOB_US, default 200) and returns to the guest, which
 * re-checks its own condition: a wake-up that never comes costs the timeout,
 * not a hang. A pending vblank/flip handler wakes them all
 * (g_gcm_pump_wanted_hook), since the guest's pass through its loop is where
 * those are delivered. 15 = all four. Live through PS3_TOGGLE_FILE.
 *
 * PS3_GUEST_WAIT_STATS=<seconds>: per loop, waits a second, how many ended by
 * timeout, and their mean length. */
#include "ppu_recomp.h"
#include "ps3emu/ps3_toggles.h"
#include "rsx_ab.h"   /* PS3RECOMP_AB_PERIOD (toolkit libs/video) */
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <pthread.h>
#include <sys/resource.h>
#include <time.h>

extern "C" {
extern int  (*g_ps3_syscall_hook)(ppu_context* ctx, uint64_t num) __attribute__((weak));
extern void (*g_rsx_label_write_hook)(uint32_t ea, uint32_t value) __attribute__((weak));
extern void (*g_gcm_pump_wanted_hook)(void) __attribute__((weak));
int  ps3_linewatch_wait(uint32_t ea, uint32_t len, uint64_t timeout_us) __attribute__((weak));
void ps3_linewatch_kick(void) __attribute__((weak));
void ps3_linewatch_note(uint32_t ea, uint32_t size) __attribute__((weak));
extern void (*g_spu_put_hook)(uint32_t ea, uint32_t size);   /* toolkit spu_channels.c: every SPU DMA PUT */
int  cellGcm_ref_wait(unsigned timeout_us) __attribute__((weak));
void infamous2_guest_waits_install(void);
}

namespace {

enum { W_LIGHT = 1, W_KICK = 2, W_JOB = 4, W_REF = 8 };
enum { S_LIGHT, S_KICK, S_JOB, S_REF, S_N };
const char* const kName[S_N] = { "light", "kicker", "job", "ref" };
const uint32_t kState = 0x318;

pthread_mutex_t s_mu = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t  s_cv_main, s_cv_kick;
std::atomic<int> s_main_waiting{0}, s_kick_waiting{0};
unsigned s_max_us = 1000, s_job_us = 200, s_stats_s = 0;
int s_env = 0;
struct Stat { std::atomic<unsigned long long> n{0}, to{0}, ns{0}; } s_st[S_N];
std::atomic<unsigned long long> s_t0{0};

uint64_t now_ns()
{
    timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* One wait on cv (s_mu held) of at most rel_us; false on timeout. */
bool wait_for(pthread_cond_t* cv, uint64_t rel_us)
{
#if defined(__APPLE__)
    timespec rel; rel.tv_sec = (time_t)(rel_us / 1000000ull); rel.tv_nsec = (long)(rel_us % 1000000ull) * 1000L;
    return pthread_cond_timedwait_relative_np(cv, &s_mu, &rel) != ETIMEDOUT;
#else
    timespec dl; clock_gettime(CLOCK_MONOTONIC, &dl);
    dl.tv_sec += (time_t)(rel_us / 1000000ull); dl.tv_nsec += (long)(rel_us % 1000000ull) * 1000L;
    if (dl.tv_nsec >= 1000000000L) { dl.tv_nsec -= 1000000000L; dl.tv_sec++; }
    return pthread_cond_timedwait(cv, &s_mu, &dl) != ETIMEDOUT;
#endif
}

void note(int which, uint64_t t0, bool timed_out)
{
    if (!s_stats_s) return;
    const uint64_t now = now_ns();
    s_st[which].n++; s_st[which].ns += now - t0; if (timed_out) s_st[which].to++;
    unsigned long long w0 = s_t0.load();
    if (!w0) { s_t0.compare_exchange_strong(w0, now); return; }
    if (now - w0 < (uint64_t)s_stats_s * 1000000000ull || !s_t0.compare_exchange_strong(w0, now)) return;
    const double secs = (double)(now - w0) / 1e9;
    char line[400]; int o = 0;
    for (int i = 0; i < S_N; i++) {
        const unsigned long long n = s_st[i].n.exchange(0), to = s_st[i].to.exchange(0), ns = s_st[i].ns.exchange(0);
        o += snprintf(line + o, sizeof line - (size_t)o, " %s %.0f/s (%.0f%% timeout, mean %.0f us);",
                      kName[i], n / secs, n ? 100.0 * to / n : 0.0, n ? ns / 1e3 / n : 0.0);
    }
    fprintf(stderr, "[guest-wait] %.1fs:%s\n", secs, line);
}

/* The in-run A/B. PS3_GUEST_WAIT_AB=<s>: the waits only in every other
 * stretch of that many seconds, logging "[guest-wait] AB on|off cpu_ms= wall_ms="
 * where one begins (its own period: PS3RECOMP_AB_PERIOD also flips
 * SPU_CH_GENWAIT and other defaults, which muddled the 12-26 measurement).
 * Without it, PS3RECOMP_AB_PERIOD as before. */
double s_ab_s = -1.0;
std::atomic<int> s_ab_last{-1};
bool ab_on()
{
    if (s_ab_s < 0.0) { const char* e = getenv("PS3_GUEST_WAIT_AB"); s_ab_s = e && atof(e) > 0.0 ? atof(e) : 0.0; }
    if (s_ab_s <= 0.0) return rsx_ab_on();
    const uint64_t now = now_ns();
    const int on = (((long long)((double)now * 1e-9 / s_ab_s)) & 1) == 0;
    if (s_ab_last.exchange(on, std::memory_order_relaxed) != on) {
        struct rusage ru; getrusage(RUSAGE_SELF, &ru);
        fprintf(stderr, "[guest-wait] AB %s cpu_ms=%lld wall_ms=%lld\n", on ? "on" : "off",
                (long long)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000 + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1000,
                (long long)(now / 1000000ull));
    }
    return on;
}

/* The knob, live through PS3_TOGGLE_FILE. ps3_toggle_get compares names, so
 * it is looked up once every 256 calls of a thread, not on each. */
int knob()
{
    static std::atomic<int> cur{-1};
    static thread_local unsigned n;
    if ((n++ & 255u) == 0 || cur.load(std::memory_order_relaxed) < 0)
        cur.store(ps3_toggle_get("PS3_GUEST_WAIT_EVENT", s_env), std::memory_order_relaxed);
    return ab_on() ? cur.load(std::memory_order_relaxed) : 0;   /* off half polls as the guest wrote it */
}

/* SPU DMA PUTs count as writes for the line watch too. cellGcmInit installs
 * its own g_spu_put_hook (and again on a re-init), so ours is chained in front
 * of whatever is there, when a job wait finds it is not. */
std::atomic<void (*)(uint32_t, uint32_t)> s_prev_put{nullptr};
void put_hook(uint32_t ea, uint32_t size)
{
    if (auto prev = s_prev_put.load(std::memory_order_relaxed)) prev(ea, size);
    ps3_linewatch_note(ea, size);
}
void chain_put_hook()
{
    if (g_spu_put_hook == put_hook || !&ps3_linewatch_note) return;
    pthread_mutex_lock(&s_mu);
    if (g_spu_put_hook != put_hook) { s_prev_put.store(g_spu_put_hook); g_spu_put_hook = put_hook; }
    pthread_mutex_unlock(&s_mu);
}

int guest_wait_hook(ppu_context* ctx, uint64_t num)
{
    if (num != 141 && num != 92) return 0;
    const uint32_t lr = (uint32_t)ctx->lr;
    const uint64_t usec = ctx->gpr[3];
    const bool kicker = lr == 0x00350C54u || lr == 0x00350C88u;
    if (num == 92) {
        /* The kicker parks on its semaphore: it has just stored state 4. */
        if (kicker && s_main_waiting.load()) {
            pthread_mutex_lock(&s_mu);
            pthread_cond_broadcast(&s_cv_main);
            pthread_mutex_unlock(&s_mu);
        }
        return 0;
    }
    int which;
    if (usec == 1 && (lr == 0x0038AA7Cu || lr == 0x0038AAA4u || lr == 0x0038AA3Cu ||
                      lr == 0x0038B4F4u || lr == 0x0038B520u || lr == 0x0038B4C8u)) which = S_JOB;
    else if (usec == 5 && lr == 0x0013C280u) which = S_REF;
    else if (usec == 10 && (lr == 0x001EF2A0u || lr == 0x00350D78u || lr == 0x0035114Cu)) which = S_LIGHT;
    else if (kicker && usec && usec <= 1000) which = S_KICK;
    else return 0;
    const int mask = knob();
    if (mask <= 0 || !(mask & (1 << which))) return 0;

    const uint64_t t0 = s_stats_s ? now_ns() : 0;
    bool timed_out = false;
    switch (which) {
    case S_JOB: {
        if (!&ps3_linewatch_wait) return 0;
        const bool list_wait = (lr & 0xFFFFFF00u) == 0x0038AA00u;
        const uint32_t base = vm_read32(list_wait ? ctx->gpr[31] : ctx->gpr[28]);
        const uint32_t idx  = (uint32_t)(list_wait ? ctx->gpr[29] : ctx->gpr[27]);
        if (!base || idx > 15) return 0;
        chain_put_hook();
        const int r = ps3_linewatch_wait(base + 0x40u + idx * 16u, 16, s_job_us);
        if (r < 0) return 0;
        timed_out = r == 0;
        break; }
    case S_REF: {
        if (!&cellGcm_ref_wait) return 0;
        const int r = cellGcm_ref_wait(s_max_us);
        if (r < 0 || r == 2) return 0;       /* a fence is queued: the guest's own 5 us */
        timed_out = r == 0;
        break; }
    case S_LIGHT: {
        /* func_00350CE0: while (obj->state != 4) usleep(10); */
        const uint32_t obj = (uint32_t)ctx->gpr[31];
        pthread_mutex_lock(&s_mu);
        s_main_waiting.fetch_add(1);
        if (vm_read32(obj + kState) != 4) timed_out = !wait_for(&s_cv_main, s_max_us);
        s_main_waiting.fetch_sub(1);
        pthread_mutex_unlock(&s_mu);
        break; }
    default: {   /* S_KICK */
        if (!&g_rsx_label_write_hook) return 0;
        if (vm_read32((uint32_t)ctx->gpr[31] + kState) > 1) return 0;   /* states 2/3 wait for the SPUs */
        pthread_mutex_lock(&s_mu);
        s_kick_waiting.store(1);
        timed_out = !wait_for(&s_cv_kick, usec);
        s_kick_waiting.store(0);
        pthread_mutex_unlock(&s_mu);
        break; }
    }
    if (t0) note(which, t0, timed_out);
    ctx->gpr[3] = 0;
    return 1;
}

/* RSX thread: a label was written. */
void label_hook(uint32_t, uint32_t)
{
    if (!s_kick_waiting.load()) return;
    pthread_mutex_lock(&s_mu);
    pthread_cond_signal(&s_cv_kick);
    pthread_mutex_unlock(&s_mu);
}

/* A vblank/flip/user handler is pending: every waiter goes round its loop. */
void pump_wanted_hook()
{
    if (s_main_waiting.load() || s_kick_waiting.load()) {
        pthread_mutex_lock(&s_mu);
        pthread_cond_broadcast(&s_cv_main);
        pthread_cond_broadcast(&s_cv_kick);
        pthread_mutex_unlock(&s_mu);
    }
    if (&ps3_linewatch_kick) ps3_linewatch_kick();
}

} // namespace

void infamous2_guest_waits_install(void)
{
    const char* e = getenv("PS3_GUEST_WAIT_EVENT");
    s_env = e ? atoi(e) : 0;
    /* Installed with the knob, or with a toggle file that may switch it on. */
    const char* tf = getenv("PS3_TOGGLE_FILE");
    if (s_env <= 0 && !(tf && *tf)) return;
    if (!&g_ps3_syscall_hook) { fprintf(stderr, "[guest-wait] this toolkit has no syscall hook; off\n"); return; }
    { const char* m = getenv("PS3_GUEST_WAIT_MAX_US"); if (m && atoi(m) > 0) s_max_us = (unsigned)atoi(m); }
    { const char* m = getenv("PS3_GUEST_WAIT_JOB_US"); if (m && atoi(m) > 0) s_job_us = (unsigned)atoi(m); }
    { const char* m = getenv("PS3_GUEST_WAIT_STATS");  if (m && atoi(m) > 0) s_stats_s = (unsigned)atoi(m); }
#if defined(__APPLE__)
    pthread_cond_init(&s_cv_main, nullptr); pthread_cond_init(&s_cv_kick, nullptr);
#else
    pthread_condattr_t a; pthread_condattr_init(&a); pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&s_cv_main, &a); pthread_cond_init(&s_cv_kick, &a); pthread_condattr_destroy(&a);
#endif
    g_ps3_syscall_hook = guest_wait_hook;
    if (&g_rsx_label_write_hook) g_rsx_label_write_hook = label_hook;
    if (&g_gcm_pump_wanted_hook) g_gcm_pump_wanted_hook = pump_wanted_hook;
    fprintf(stderr, "[guest-wait] installed, mask %d%s: waits bounded at %u us (job %u us)\n", s_env,
            s_env > 0 ? "" : " (off until the toggle file sets PS3_GUEST_WAIT_EVENT)", s_max_us, s_job_us);
}
