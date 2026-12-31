/* Android (EXPERIMENTAL): what run.sh does on the Mac before the game starts,
 * done inside the app. Adapted from the Resistance port's res_android.cpp
 * (itself from the PES 2013 port's pes_android.cpp).
 *
 * Everything lives in the app's internal storage (filesDir), where reads do
 * not go through the shared-storage FUSE layer:
 *
 *   <root>/vfs/PS3_GAME/...        the game folder as the Mac build clones it
 *                                  (RPCS3's dev_hdd0/game/NPUA80638, with the
 *                                  decrypted USRDIR/EBOOT.elf), pushed over adb
 *   <root>/dev_flash/...           the firmware files the game reads (fonts)
 *   <root>/patch.yml               RPCS3's patch file (PS3_PATCHES), optional
 *   <root>/env.txt                 optional: VAR=value per line, wins
 *
 * and the app makes:
 *
 *   <root>/gamedata/dev_hdd0/...   saves (the Mac's gamedata/ layout)
 *   <root>/cache/{spirv,pipeguard} shader caches
 *   <root>/log/game-last.log       stdout/stderr (also logcat, tag inFAMOUS2)
 *
 * inFAMOUS 2 is one executable (no exitspawn), so one library and one activity.
 */
#ifdef __ANDROID__

#include <SDL2/SDL.h>
#include <android/log.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <mutex>

#include <string>

#include "sys_ppu_thread.h"   /* g_ppu_threads: which starting thread is a guest PPU thread */

static std::string s_root;
static FILE* s_logf = nullptr;
static int s_log_pipe[2] = { -1, -1 };

static void* log_pump(void*)
{
    char buf[4096];
    std::string line;
    for (;;) {
        const ssize_t n = read(s_log_pipe[0], buf, sizeof buf);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        if (s_logf) { fwrite(buf, 1, (size_t)n, s_logf); fflush(s_logf); }
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == '\n') {
                __android_log_write(ANDROID_LOG_INFO, "inFAMOUS2", line.c_str());
                line.clear();
            } else if (line.size() < 2000) {
                line.push_back(buf[i]);
            }
        }
    }
    return nullptr;
}

/* stdout and stderr go nowhere in an app: send both through a pipe to logcat
 * and to <root>/log/game-last.log (the previous one is kept as -prev). */
static void log_start(void)
{
    const std::string dir = s_root + "/log";
    mkdir(dir.c_str(), 0755);
    const std::string last = dir + "/game-last.log";
    rename(last.c_str(), (dir + "/game-prev.log").c_str());
    s_logf = fopen(last.c_str(), "w");
    if (pipe(s_log_pipe) != 0) return;
    setvbuf(stdout, nullptr, _IOLBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    dup2(s_log_pipe[1], STDOUT_FILENO);
    dup2(s_log_pipe[1], STDERR_FILENO);
    pthread_t th;
    pthread_create(&th, nullptr, log_pump, nullptr);
    pthread_detach(th);
}

static void mkdirs(const std::string& path)
{
    size_t i = 0;
    while (i <= path.size()) {
        const size_t j = path.find('/', i);
        const std::string cur = path.substr(0, j == std::string::npos ? path.size() : j);
        if (!cur.empty()) mkdir(cur.c_str(), 0755);
        if (j == std::string::npos) break;
        i = j + 1;
    }
}

static bool exists(const std::string& p)
{
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}

static void set_default(const char* name, const std::string& value)
{
    setenv(name, value.c_str(), 0);
}

/* <root>/env.txt: VAR=value per line, # comments; these override the defaults. */
static void read_env_file(void)
{
    FILE* f = fopen((s_root + "/env.txt").c_str(), "r");
    if (!f) return;
    char line[2048];
    while (fgets(line, sizeof line, f)) {
        char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || !*p) continue;
        char* eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        char* v = eq + 1;
        size_t len = strlen(v);
        while (len && (v[len - 1] == '\n' || v[len - 1] == '\r')) v[--len] = 0;
        setenv(p, v, 1);
        printf("[android] env.txt: %s=%s\n", p, v);
    }
    fclose(f);
}

/* ---------------------------------------------------------------------------
 * Steady clocks: Adreno Turbo and ADPF, from the Resistance port
 * (resistance-recomp/port/res_android.cpp), which took them from
 * libadrenotools (BSD-2-Clause) and soyjxck/dod3-recomp (src/os/android/
 * adpf.cpp; MIT, Copyright (c) 2026 soyjxck and the dod3-recomp
 * contributors). Without them the governors let the clocks sag between
 * frames and the frame time swings with them.
 *
 *   INFAMOUS2_ADRENO_TURBO=0  leave the GPU's power control alone
 *   INFAMOUS2_ADPF=0          no CPU performance-hint session
 *   INFAMOUS2_ADPF_ACTUAL=cpu the work reported per frame is the CPU time of
 *                             the busiest session thread, not the wall time
 *                             between presents (default: wall, as before)
 *   INFAMOUS2_TIMERSLACK_NS=n the timer slack every thread inherits (default
 *                             1000 = 1 us, as before; 0 = leave the default)
 * The last two come from the inFAMOUS 1 port (2026-12-22): below 30 fps the
 * wall time is always over the target, so the session asks for the highest
 * clocks on every thread for good, and the tablet reached 104-105 C within
 * three minutes at ~20 fps.
 * -----------------------------------------------------------------------*/
#define I2_KGSL_IOC_TYPE      0x09
#define I2_KGSL_PROP_PWRCTRL  0xE
struct i2_kgsl_prop { unsigned int type; void* value; size_t sizebytes; };
#define I2_IOCTL_KGSL_SETPROPERTY _IOW(I2_KGSL_IOC_TYPE, 0x32, struct i2_kgsl_prop)

static std::atomic<int> s_turbo_active{0};

/* Holds the Adreno clocks at max while the game is in front (pwrctrl 0 =
 * no idle power control); background and exit give it back. */
static void infamous2_android_set_turbo(int enable)
{
    const char* e = getenv("INFAMOUS2_ADRENO_TURBO");
    if (enable && e && (strcmp(e, "0") == 0 || strcasecmp(e, "off") == 0)) return;
    const int fd = open("/dev/kgsl-3d0", O_RDWR | O_CLOEXEC);
    if (fd < 0) return;
    uint32_t pwrctrl = enable ? 0u : 1u;
    struct i2_kgsl_prop prop = { I2_KGSL_PROP_PWRCTRL, &pwrctrl, sizeof pwrctrl };
    const int rc = ioctl(fd, I2_IOCTL_KGSL_SETPROPERTY, &prop);
    close(fd);
    if (rc == 0) {
        const int prev = s_turbo_active.exchange(enable ? 1 : 0, std::memory_order_acq_rel);
        if (prev != (enable ? 1 : 0))
            printf("[android] Adreno Turbo %s\n", enable ? "on" : "off");
    } else if (enable) {
        static int warned;
        if (!warned++) printf("[android] Adreno Turbo not available (errno %d)\n", errno);
    }
}

/* ADPF (APerformanceHintManager, API 33+), resolved at run time so the
 * API 31 build links. The session covers the threads that set the frame
 * rate (runtime/platform/host_qos.h registers each interactive guest PPU
 * thread and SPU thread as it starts); every presented frame reports its
 * duration against a target a little under the 30 fps budget. */
struct APerformanceHintManager;
struct APerformanceHintSession;

namespace {
constexpr int kAdpfMaxTids = 64;
constexpr int64_t kAdpfMinActualNs = 100000LL;
constexpr int64_t kAdpfMaxActualNs = 250000000LL;

struct AdpfApi {
    APerformanceHintManager* (*getManager)(void) = nullptr;
    APerformanceHintSession* (*createSession)(APerformanceHintManager*, const int32_t*, size_t, int64_t) = nullptr;
    int64_t (*getPreferredUpdateRateNanos)(APerformanceHintManager*) = nullptr;
    int (*updateTargetWorkDuration)(APerformanceHintSession*, int64_t) = nullptr;
    int (*reportActualWorkDuration)(APerformanceHintSession*, int64_t) = nullptr;
    void (*closeSession)(APerformanceHintSession*) = nullptr;
    int (*setThreads)(APerformanceHintSession*, const pid_t*, size_t) = nullptr;
};

std::mutex s_adpf_mu;
void* s_adpf_lib = nullptr;
AdpfApi s_adpf_api;
APerformanceHintManager* s_adpf_mgr = nullptr;
APerformanceHintSession* s_adpf_sess = nullptr;
bool s_adpf_init_tried = false;
bool s_adpf_shutdown = false;
int32_t s_adpf_tids[kAdpfMaxTids];
int s_adpf_num_tids = 0;
int s_adpf_sess_tids = 0;          /* threads the session was last given */
int64_t s_adpf_pref_rate_ns = 0;
int64_t s_adpf_last_target_ns = 0;
int64_t s_adpf_last_report_ns = 0;
int64_t s_adpf_pending_max_ns = 0;

int64_t adpf_mono_ns()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

/* INFAMOUS2_ADPF_ACTUAL=cpu: each frame reports the CPU time the busiest
 * session thread used since the previous present, not the wall time between
 * presents. Wall time counts every wait on the SPUs and the GPU as work, so
 * below 30 fps it is always over the target and the session keeps every
 * thread at the highest clocks; the CPU time is what the frame really costs,
 * and it lets the clocks come down when the threads are waiting. The target
 * is unchanged (main.cpp's 28.3 ms). Same as inFAMOUS 1's INFAMOUS1_ADPF_ACTUAL,
 * except that the samples follow the session's thread list as it changes
 * (inF1 keeps the first 32 tids it sees). Default: wall time, as before. */
bool s_adpf_actual_cpu = false;
struct AdpfCpuSample { int32_t tid; int64_t cpu_ns; };
AdpfCpuSample s_adpf_cpu_prev[kAdpfMaxTids];
int s_adpf_cpu_nprev = 0;
int64_t s_adpf_cpu_sample_ns = 0;  /* when s_adpf_cpu_prev was taken; 0 = none */
/* For the log line every 10 s. */
int64_t s_adpf_cpu_log_ns = 0, s_adpf_cpu_sum_ns = 0, s_adpf_cpu_max_ns = 0, s_adpf_cpu_wall_sum_ns = 0;
int s_adpf_cpu_frames = 0, s_adpf_cpu_over = 0, s_adpf_cpu_wall_frames = 0;
int32_t s_adpf_cpu_max_tid = 0;

int64_t adpf_thread_cpu_ns(int32_t tid)
{
    /* CLOCK_THREAD_CPUTIME_ID of another thread of this process: the kernel's
     * MAKE_THREAD_CPUCLOCK(tid, CPUCLOCK_SCHED) (linux/posix-timers.h). */
    const clockid_t cid = (clockid_t)((~(unsigned)tid << 3) | 6u);
    struct timespec ts;
    if (clock_gettime(cid, &ts) != 0) return -1;   /* the thread has exited */
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

/* The frame's work for INFAMOUS2_ADPF_ACTUAL=cpu: the largest CPU-time delta
 * among the session's threads since the previous present, at most the frame's
 * wall time. Falls back to the wall time when no thread has a previous sample
 * (the first frame, a new thread list, or after a skipped report: main.cpp
 * reports no frame longer than 250 ms, and that delta would span both). */
int64_t adpf_cpu_actual_locked(int64_t wall_ns, int64_t target_ns)
{
    const int64_t now = adpf_mono_ns();
    const bool fresh = s_adpf_cpu_sample_ns > 0 && now - s_adpf_cpu_sample_ns <= wall_ns + wall_ns / 2 + 2000000LL;
    AdpfCpuSample cur[kAdpfMaxTids];
    int n = 0;
    int64_t best = -1;
    int32_t best_tid = 0;
    for (int i = 0; i < s_adpf_num_tids; i++) {
        const int32_t tid = s_adpf_tids[i];
        const int64_t c = adpf_thread_cpu_ns(tid);
        if (c < 0) continue;
        cur[n++] = AdpfCpuSample{ tid, c };
        if (!fresh) continue;
        for (int j = 0; j < s_adpf_cpu_nprev; j++) {
            if (s_adpf_cpu_prev[j].tid != tid) continue;
            const int64_t d = c - s_adpf_cpu_prev[j].cpu_ns;
            if (d > best) { best = d; best_tid = tid; }
            break;
        }
    }
    memcpy(s_adpf_cpu_prev, cur, sizeof cur[0] * (size_t)n);
    s_adpf_cpu_nprev = n;
    s_adpf_cpu_sample_ns = now;

    int64_t actual = wall_ns;
    if (best > 0) {
        actual = best < wall_ns ? best : wall_ns;
        s_adpf_cpu_sum_ns += actual;
        s_adpf_cpu_wall_sum_ns += wall_ns;
        s_adpf_cpu_frames++;
        if (actual > target_ns) s_adpf_cpu_over++;
        if (actual > s_adpf_cpu_max_ns) { s_adpf_cpu_max_ns = actual; s_adpf_cpu_max_tid = best_tid; }
    } else {
        s_adpf_cpu_wall_frames++;
    }
    if (!s_adpf_cpu_log_ns) s_adpf_cpu_log_ns = now;
    if (now - s_adpf_cpu_log_ns >= 10000000000LL) {
        if (s_adpf_cpu_frames) {
            char path[64], comm[32] = "?";
            snprintf(path, sizeof path, "/proc/self/task/%d/comm", (int)s_adpf_cpu_max_tid);
            if (FILE* f = fopen(path, "r")) {
                if (fgets(comm, sizeof comm, f)) comm[strcspn(comm, "\n")] = 0;
                fclose(f);
            }
            fprintf(stderr, "[adpf] cpu actual: avg %.1f ms (wall avg %.1f ms), max %.1f ms on %d '%s', "
                            "%d%% of %d frames over the %.1f ms target, %d wall fallback, %d threads\n",
                    (double)s_adpf_cpu_sum_ns / s_adpf_cpu_frames / 1e6,
                    (double)s_adpf_cpu_wall_sum_ns / s_adpf_cpu_frames / 1e6, (double)s_adpf_cpu_max_ns / 1e6,
                    (int)s_adpf_cpu_max_tid, comm, s_adpf_cpu_over * 100 / s_adpf_cpu_frames, s_adpf_cpu_frames,
                    (double)target_ns / 1e6, s_adpf_cpu_wall_frames, n);
        }
        s_adpf_cpu_log_ns = now;
        s_adpf_cpu_sum_ns = s_adpf_cpu_wall_sum_ns = s_adpf_cpu_max_ns = 0;
        s_adpf_cpu_frames = s_adpf_cpu_over = s_adpf_cpu_wall_frames = 0;
        s_adpf_cpu_max_tid = 0;
    }
    return actual;
}

void adpf_prune_dead_locked()
{
    const pid_t pid = getpid();
    int keep = 0;
    for (int i = 0; i < s_adpf_num_tids; i++)
        if (s_adpf_tids[i] > 0 && syscall(SYS_tgkill, pid, (pid_t)s_adpf_tids[i], 0) == 0)
            s_adpf_tids[keep++] = s_adpf_tids[i];
    s_adpf_num_tids = keep;
}

int adpf_set_threads_locked()
{
    adpf_prune_dead_locked();
    if (s_adpf_num_tids <= 0) return 0;
    pid_t pids[kAdpfMaxTids];
    for (int i = 0; i < s_adpf_num_tids; i++) pids[i] = (pid_t)s_adpf_tids[i];
    int rc = s_adpf_api.setThreads(s_adpf_sess, pids, (size_t)s_adpf_num_tids);
    if (rc != 0) {
        adpf_prune_dead_locked();
        if (s_adpf_num_tids <= 0) return 0;
        for (int i = 0; i < s_adpf_num_tids; i++) pids[i] = (pid_t)s_adpf_tids[i];
        rc = s_adpf_api.setThreads(s_adpf_sess, pids, (size_t)s_adpf_num_tids);
    }
    if (rc == 0) s_adpf_sess_tids = s_adpf_num_tids;
    return rc;
}

void adpf_close_stale_locked(const char* op, int rc)
{
    fprintf(stderr, "[adpf] %s failed (%d); closing stale session\n", op, rc);
    if (s_adpf_sess && s_adpf_api.closeSession) s_adpf_api.closeSession(s_adpf_sess);
    s_adpf_sess = nullptr;
    s_adpf_last_target_ns = s_adpf_last_report_ns = s_adpf_pending_max_ns = 0;
}

void adpf_init_locked()
{
    s_adpf_init_tried = true;
    const char* e = getenv("INFAMOUS2_ADPF");
    if (e && (strcmp(e, "0") == 0 || strcasecmp(e, "off") == 0)) {
        fprintf(stderr, "[adpf] off (INFAMOUS2_ADPF=%s)\n", e);
        return;
    }
    if (const char* a = getenv("INFAMOUS2_ADPF_ACTUAL"); a && strcasecmp(a, "cpu") == 0) {
        s_adpf_actual_cpu = true;
        fprintf(stderr, "[adpf] actual = CPU time of the busiest session thread (INFAMOUS2_ADPF_ACTUAL=cpu)\n");
    }
    s_adpf_lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    if (!s_adpf_lib) return;
#define I2_SYM(f, n) s_adpf_api.f = reinterpret_cast<decltype(s_adpf_api.f)>(dlsym(s_adpf_lib, n))
    I2_SYM(getManager, "APerformanceHint_getManager");
    I2_SYM(createSession, "APerformanceHint_createSession");
    I2_SYM(getPreferredUpdateRateNanos, "APerformanceHint_getPreferredUpdateRateNanos");
    I2_SYM(updateTargetWorkDuration, "APerformanceHint_updateTargetWorkDuration");
    I2_SYM(reportActualWorkDuration, "APerformanceHint_reportActualWorkDuration");
    I2_SYM(closeSession, "APerformanceHint_closeSession");
    I2_SYM(setThreads, "APerformanceHint_setThreads");
#undef I2_SYM
    if (!s_adpf_api.getManager || !s_adpf_api.createSession || !s_adpf_api.getPreferredUpdateRateNanos ||
        !s_adpf_api.updateTargetWorkDuration || !s_adpf_api.reportActualWorkDuration || !s_adpf_api.closeSession ||
        !(s_adpf_mgr = s_adpf_api.getManager())) {
        dlclose(s_adpf_lib); s_adpf_lib = nullptr; s_adpf_api = {}; s_adpf_mgr = nullptr;
        return;
    }
    s_adpf_pref_rate_ns = s_adpf_api.getPreferredUpdateRateNanos(s_adpf_mgr);
}
}  // namespace

/* ---------------------------------------------------------------------------
 * Thread placement (CPU affinity), from the inFAMOUS 1 port
 * (infamous1-lle/infamous1_android.cpp, 2026-12-22: with its SPU and RSX
 * threads on the "noslow" cores the prime core held only the main PPU thread
 * and the world went from ~17 to 20-21 fps). infamous2_android_setup sets
 * INFAMOUS2_RSX_CPUS=prime, INFAMOUS2_SPU_CPUS=noslow and
 * INFAMOUS2_MAIN_CPUS=noslow by default (the fastest layout on the tablet);
 * INFAMOUS2_THREAD_PLACE=0 in env.txt turns placement off, and then no
 * thread is named, placed or re-niced and nothing here runs but one log line.
 *
 * Cores are told apart by cpuinfo_max_freq: prime = the highest, slow = the
 * lowest (Snapdragon 8s Gen 4: cpu7, the X4, is prime; cpu0-1, the 2.0 GHz
 * A720s, are slow). inFAMOUS 2 differs from inFAMOUS 1: its main PPU thread
 * is nearly idle (<3% of the game's CPU, it waits on the SPU light tasks and
 * the flip), the SPU threads are ~60-68% and the RSX thread ~20% -- the frame
 * clock that walks the FIFO is the one serial thread worth the prime core.
 * The knobs let either layout be measured:
 *
 *   INFAMOUS2_THREAD_PLACE=1        placement, inFAMOUS 1's base layout: the
 *                                   main PPU thread on every core but the slow
 *                                   ones, every other thread off the prime
 *                                   core, audio threads on the slow cores
 *   INFAMOUS2_MAIN_CPUS=<set>       the guest's main PPU thread (default fast)
 *   INFAMOUS2_RSX_CPUS=<set>        the frame clock: FIFO walk, draws ("rsx fifo")
 *   INFAMOUS2_PRESENT_CPUS=<set>    the present thread (PS3RECOMP_RSX_PRESENT_THREAD)
 *   INFAMOUS2_SPU_CPUS=<set>        the SPU threads ("spu N", N in start order)
 *   INFAMOUS2_PPU_CPUS=<set>        the other guest PPU threads that join ADPF
 *                                   (priority < 1500: SPURS handler, kicker, ...)
 *   INFAMOUS2_AUDIO_SPU=<n>         the n-th SPU thread to start is the audio one
 *                                   (start order: racy, the groups start at once)...
 *   INFAMOUS2_AUDIO_SPU=<groups>    ...or the SPU threads of these thread groups,
 *                                   known by the group (toolkit hook
 *                                   ps3_android_spu_thread_group, on the thread
 *                                   itself as it starts): a comma list of
 *                                   wwise (the audio middleware's own SPURS:
 *                                   a one-thread "CellSpursKernelGroup" at
 *                                   priority 255, group 0x1001 in inFAMOUS 2),
 *                                   bink (RAD's "RADG*" group: Bink audio),
 *                                   0x<id> (a group id), p<prio>, or a name
 *   INFAMOUS2_AUDIO_SPU_CPUS=<set>  ...and runs here (default with AUDIO_SPU: slow)
 *   INFAMOUS2_AUDIO_SPU_NICE=<n>    its nice (default: INFAMOUS2_SPU_NICE's)
 *   INFAMOUS2_REST_CPUS=<set>       every other thread (default: all but prime)
 * Any *_CPUS knob turns placement on; the RSX, present, SPU and PPU threads
 * follow REST unless their own knob is set; INFAMOUS2_THREAD_PLACE=0 keeps it
 * off whatever else is set.
 * <set>: prime | fast (every core but the slow ones) | noslow (neither prime
 * nor slow) | slow | all | a list of core numbers and ranges ("2-6", "0,1,7").
 *   INFAMOUS2_MAIN_NICE / _RSX_NICE / _SPU_NICE=<-20..19>
 *   INFAMOUS2_ADPF_MAIN=1           the main PPU thread joins the ADPF session
 *                                   (it is the one frame thread that does not)
 *   INFAMOUS2_THREAD_NAMES=1        name the threads, place nothing
 *   INFAMOUS2_SCHEDSTAT=1           every 10 s, how the scheduler treated each
 *                                   busy thread (read-only; works with placement off)
 * Any knob here names the threads ("ppu main", "rsx fifo", "rsx present",
 * "spu N", "p <guest name>"; a thread that inherited "ppu main" or "rsx fifo"
 * from the thread that made it gets a ">" after it).
 *
 * How a thread is recognised: main.cpp calls infamous2_android_main_ppu_thread
 * and infamous2_android_rsx_thread from those two threads. Every other frame
 * thread announces itself through ps3_android_adpf_register_thread (host_qos.h
 * on the SPU and interactive guest PPU threads, rsx_present_thread.h on the
 * present thread): a guest PPU thread is found in g_ppu_threads by its
 * pthread_t, the present thread is the first one the RSX thread spawned (it
 * inherits the "rsx fifo" name), and the rest are SPU threads. The toolkit is
 * unchanged. A placer thread re-applies every set each 2 s, so new threads,
 * and any reset (a cgroup move on background/foreground), are put right.
 * -----------------------------------------------------------------------*/
namespace {
enum PlaceKind : uint8_t { PK_NONE, PK_MAIN, PK_RSX, PK_PRESENT, PK_SPU, PK_AUDIO_SPU, PK_PPU };
const char* const kPlaceKindName[] = { "", "ppu main", "rsx fifo", "rsx present", "spu", "audio spu", "ppu" };
struct PlaceThread { int tid; PlaceKind kind; int index; };
constexpr int kPlaceMaxThreads = 256;
constexpr int kPlaceMaxCpus = 64;

/* Read once in place_init(), before the game starts any thread. */
bool s_pl_place = false;      /* affinity */
bool s_pl_hooks = false;      /* any knob: the hooks name the threads they know */
bool s_pl_schedstat = false;
bool s_pl_adpf_main = false;
int s_pl_ncpu = 0;
long s_pl_freq[kPlaceMaxCpus];
long s_pl_hi = 0, s_pl_lo = 0;
cpu_set_t s_pl_main, s_pl_rsx, s_pl_present, s_pl_spu, s_pl_audio_cpus, s_pl_ppu, s_pl_rest, s_pl_slow;
bool s_pl_have_rsx, s_pl_have_present, s_pl_have_spu, s_pl_have_ppu;
int s_pl_audio_spu = -1;
/* INFAMOUS2_AUDIO_SPU=<groups> (above): what names an audio SPU thread group. */
bool s_pl_aud_groups = false, s_pl_aud_wwise = false, s_pl_aud_bink = false;
constexpr int kPlAudTerms = 8;
uint32_t s_pl_aud_ids[kPlAudTerms]; int s_pl_aud_nids = 0;
int32_t s_pl_aud_prios[kPlAudTerms]; int s_pl_aud_nprios = 0;
char s_pl_aud_names[kPlAudTerms][32]; int s_pl_aud_nnames = 0;

std::mutex s_pl_mu;
PlaceThread s_pl_threads[kPlaceMaxThreads];
int s_pl_nthreads = 0;
int s_pl_spu_seq = 0;
bool s_pl_present_seen = false;

int pl_gettid() { return (int)syscall(SYS_gettid); }

/* "2-6", "0,1,7": the cores of `set` among this device's. */
const char* pl_cpus_str(const cpu_set_t* set, char* buf, size_t cap)
{
    size_t p = 0;
    buf[0] = 0;
    for (int i = 0; i < s_pl_ncpu; i++) {
        if (!CPU_ISSET(i, set)) continue;
        int j = i;
        while (j + 1 < s_pl_ncpu && CPU_ISSET(j + 1, set)) j++;
        const int w = j > i ? snprintf(buf + p, cap - p, "%s%d-%d", p ? "," : "", i, j)
                            : snprintf(buf + p, cap - p, "%s%d", p ? "," : "", i);
        if (w < 0 || (size_t)w >= cap - p) break;
        p += (size_t)w;
        i = j;
    }
    if (!p) snprintf(buf, cap, "none");
    return buf;
}

/* <set> (see above) into `out`; false, and `out` untouched, when the knob is
 * unset, not understood or names no core of this device. */
bool pl_parse_set(const char* knob, cpu_set_t* out)
{
    const char* e = getenv(knob);
    if (!e || !*e) return false;
    cpu_set_t set;
    CPU_ZERO(&set);
    const bool all = !strcmp(e, "all"), prime = !strcmp(e, "prime"), fast = !strcmp(e, "fast"),
               noslow = !strcmp(e, "noslow"), slow = !strcmp(e, "slow");
    if (all || prime || fast || noslow || slow) {
        for (int i = 0; i < s_pl_ncpu; i++) {
            const bool is_prime = s_pl_freq[i] == s_pl_hi, is_slow = s_pl_freq[i] == s_pl_lo;
            if (all || (prime && is_prime) || (fast && !is_slow) || (noslow && !is_prime && !is_slow) ||
                (slow && is_slow))
                CPU_SET(i, &set);
        }
    } else {
        for (const char* q = e; *q;) {
            char* end;
            const long a = strtol(q, &end, 10);
            if (end == q) { CPU_ZERO(&set); break; }
            long b = a;
            if (*end == '-') {
                const char* r = end + 1;
                b = strtol(r, &end, 10);
                if (end == r) { CPU_ZERO(&set); break; }
            }
            for (long c = a; c <= b; c++) if (c >= 0 && c < s_pl_ncpu) CPU_SET((int)c, &set);
            if (*end == ',') end++;
            else if (*end) { CPU_ZERO(&set); break; }
            q = end;
        }
    }
    if (CPU_COUNT(&set) == 0) {
        fprintf(stderr, "[android] thread placement: %s=%s not understood, ignored\n", knob, e);
        return false;
    }
    *out = set;
    char b[96];
    fprintf(stderr, "[android] thread placement: %s=%s -> cpu %s\n", knob, e, pl_cpus_str(&set, b, sizeof b));
    return true;
}

void pl_nice_self(const char* knob)
{
    const char* e = getenv(knob);
    if (!e || !*e) return;
    const int n = atoi(e);
    if (n < -20 || n > 19) return;
    const int tid = pl_gettid();
    if (setpriority(PRIO_PROCESS, (id_t)tid, n) != 0)
        fprintf(stderr, "[android] %s=%d refused (errno %d)\n", knob, n, errno);
    else
        fprintf(stderr, "[android] thread %d nice %d (%s)\n", tid, n, knob);
}

/* What we know of `tid`; PK_NONE for a thread nobody announced. */
PlaceKind pl_kind_of(int tid, int* index)
{
    std::lock_guard<std::mutex> lk(s_pl_mu);
    for (int i = 0; i < s_pl_nthreads; i++)
        if (s_pl_threads[i].tid == tid) { if (index) *index = s_pl_threads[i].index; return s_pl_threads[i].kind; }
    return PK_NONE;
}

void pl_remember_locked(int tid, PlaceKind kind, int index)
{
    for (int i = 0; i < s_pl_nthreads; i++)
        if (s_pl_threads[i].tid == tid) { s_pl_threads[i].kind = kind; s_pl_threads[i].index = index; return; }
    if (s_pl_nthreads >= kPlaceMaxThreads) {   /* drop the threads that have ended */
        const pid_t pid = getpid();
        int keep = 0;
        for (int i = 0; i < s_pl_nthreads; i++)
            if (syscall(SYS_tgkill, pid, (pid_t)s_pl_threads[i].tid, 0) == 0) s_pl_threads[keep++] = s_pl_threads[i];
        s_pl_nthreads = keep;
        if (s_pl_nthreads >= kPlaceMaxThreads) return;
    }
    s_pl_threads[s_pl_nthreads++] = PlaceThread{ tid, kind, index };
}

/* The cores a thread of this kind belongs on. */
const cpu_set_t* pl_set_for(PlaceKind kind, bool audio_name)
{
    switch (kind) {
    case PK_MAIN:      return &s_pl_main;
    case PK_RSX:       return s_pl_have_rsx ? &s_pl_rsx : &s_pl_rest;
    case PK_PRESENT:   return s_pl_have_present ? &s_pl_present : &s_pl_rest;
    case PK_SPU:       return s_pl_have_spu ? &s_pl_spu : &s_pl_rest;
    case PK_AUDIO_SPU: return &s_pl_audio_cpus;
    case PK_PPU:       return s_pl_have_ppu ? &s_pl_ppu : &s_pl_rest;
    default:           return audio_name ? &s_pl_slow : &s_pl_rest;
    }
}

void pl_place(int tid, PlaceKind kind, int index)
{
    if (!s_pl_place) return;
    const cpu_set_t* set = pl_set_for(kind, false);
    char b[96];
    if (sched_setaffinity(tid, sizeof *set, set) == 0)
        fprintf(stderr, "[android] thread placement: %d '%s' %d -> cpu %s\n", tid, kPlaceKindName[kind],
                index, pl_cpus_str(set, b, sizeof b));
    else
        fprintf(stderr, "[android] thread placement: %d '%s' refused (errno %d)\n", tid, kPlaceKindName[kind], errno);
}

/* A thread announcing itself through the ADPF hook (see above), on itself. */
void pl_note_thread(int tid)
{
    if (!s_pl_hooks || tid != pl_gettid()) return;
    if (pl_kind_of(tid, nullptr) != PK_NONE) return;   /* the main or RSX thread, or seen */
    PlaceKind kind = PK_SPU;
    int index = 0;
    char name[16] = "";
    /* A guest PPU thread: pthread_create has stored its pthread_t in the slot
     * before the thread runs (bionic holds the new thread until then). */
    const pthread_t self = pthread_self();
    for (int i = 0; i < PPU_THREAD_MAX; i++) {
        const ppu_thread_info* t = &g_ppu_threads[i];
        const int st = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
        if ((st == PPU_THREAD_STATE_RUNNING || st == PPU_THREAD_STATE_DETACHED) &&
            pthread_equal(t->host_thread, self)) {
            kind = PK_PPU;
            index = i;
            snprintf(name, sizeof name, "p %s", t->name);
            break;
        }
    }
    {
        std::lock_guard<std::mutex> lk(s_pl_mu);
        if (kind != PK_PPU) {
            char comm[17] = "";
            prctl(PR_GET_NAME, comm, 0, 0, 0);
            if (!s_pl_present_seen && (!strcmp(comm, "rsx fifo") || !strcmp(comm, "rsx fifo>"))) {
                kind = PK_PRESENT;
                s_pl_present_seen = true;
                snprintf(name, sizeof name, "rsx present");
            } else {
                index = s_pl_spu_seq++;
                kind = index == s_pl_audio_spu ? PK_AUDIO_SPU : PK_SPU;
                snprintf(name, sizeof name, "spu %d", index);
            }
        }
        pl_remember_locked(tid, kind, index);
    }
    prctl(PR_SET_NAME, name, 0, 0, 0);
    if (kind == PK_SPU || kind == PK_AUDIO_SPU) pl_nice_self("INFAMOUS2_SPU_NICE");
    pl_place(tid, kind, index);
}

/* INFAMOUS2_AUDIO_SPU=<groups>: "wwise,bink", "0x1001", "p255", "RADG5". */
void pl_parse_audio_groups(const char* a)
{
    char buf[256];
    snprintf(buf, sizeof buf, "%s", a);
    for (char* save = nullptr, *t = strtok_r(buf, ",", &save); t; t = strtok_r(nullptr, ",", &save)) {
        while (*t == ' ') t++;
        if (!*t) continue;
        if (!strcmp(t, "wwise")) s_pl_aud_wwise = true;
        else if (!strcmp(t, "bink")) s_pl_aud_bink = true;
        else if (t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
            if (s_pl_aud_nids < kPlAudTerms) s_pl_aud_ids[s_pl_aud_nids++] = (uint32_t)strtoul(t, nullptr, 16);
        } else if (t[0] == 'p' && t[1] >= '0' && t[1] <= '9') {
            if (s_pl_aud_nprios < kPlAudTerms) s_pl_aud_prios[s_pl_aud_nprios++] = (int32_t)atoi(t + 1);
        } else if (s_pl_aud_nnames < kPlAudTerms) {
            snprintf(s_pl_aud_names[s_pl_aud_nnames++], sizeof s_pl_aud_names[0], "%s", t);
        }
    }
    s_pl_aud_groups = s_pl_aud_wwise || s_pl_aud_bink || s_pl_aud_nids || s_pl_aud_nprios || s_pl_aud_nnames;
    fprintf(stderr, "[android] thread placement: INFAMOUS2_AUDIO_SPU=%s -> by thread group%s%s (%d ids, %d prios, %d names)%s\n",
            a, s_pl_aud_wwise ? ", wwise" : "", s_pl_aud_bink ? ", bink" : "", s_pl_aud_nids, s_pl_aud_nprios,
            s_pl_aud_nnames, s_pl_aud_groups ? "" : ": nothing understood, ignored");
}

bool pl_audio_group(uint32_t gid, uint32_t nthreads, int32_t prio, const char* name)
{
    if (!s_pl_aud_groups) return false;
    if (!name) name = "";
    if (s_pl_aud_wwise && nthreads == 1 && prio == 255 && !strcmp(name, "CellSpursKernelGroup")) return true;
    if (s_pl_aud_bink && !strncmp(name, "RADG", 4)) return true;
    for (int i = 0; i < s_pl_aud_nids; i++) if (s_pl_aud_ids[i] == gid) return true;
    for (int i = 0; i < s_pl_aud_nprios; i++) if (s_pl_aud_prios[i] == prio) return true;
    for (int i = 0; i < s_pl_aud_nnames; i++) if (!strcmp(s_pl_aud_names[i], name)) return true;
    return false;
}

/* The toolkit's ps3_android_spu_thread_group (below), on the SPU thread as it
 * starts and before it joins ADPF: an SPU thread known by its group, so
 * neither the start order nor the other threads that announce themselves
 * change which one is the audio one. */
void pl_note_spu_group(uint32_t gid, uint32_t gindex, uint32_t nthreads, int32_t prio, const char* gname)
{
    if (!s_pl_hooks) return;
    const int tid = pl_gettid();
    int index;
    PlaceKind kind;
    char name[16];
    {
        std::lock_guard<std::mutex> lk(s_pl_mu);
        index = s_pl_spu_seq++;
        kind = (s_pl_aud_groups ? pl_audio_group(gid, nthreads, prio, gname) : index == s_pl_audio_spu)
             ? PK_AUDIO_SPU : PK_SPU;
        pl_remember_locked(tid, kind, index);
    }
    snprintf(name, sizeof name, "spu %d", index);
    prctl(PR_SET_NAME, name, 0, 0, 0);
    fprintf(stderr, "[android] spu thread: %d 'spu %d' = group 0x%X slot %u (%.31s, %u thread%s, prio %d)%s\n",
            tid, index, gid, gindex, gname ? gname : "", nthreads, nthreads == 1 ? "" : "s", (int)prio,
            kind == PK_AUDIO_SPU ? " <- audio spu" : "");
    if (kind == PK_AUDIO_SPU && getenv("INFAMOUS2_AUDIO_SPU_NICE")) pl_nice_self("INFAMOUS2_AUDIO_SPU_NICE");
    else pl_nice_self("INFAMOUS2_SPU_NICE");
    pl_place(tid, kind, index);
}

bool pl_read_small(const char* path, char* buf, size_t cap)
{
    buf[0] = 0;
    FILE* f = fopen(path, "r");
    if (!f) return false;
    const size_t n = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[n] = 0;
    return n > 0;
}

/* INFAMOUS2_SCHEDSTAT=1 (inFAMOUS 1's INFAMOUS1_SCHEDSTAT): every 10 s, for
 * each thread that ran more than 2% of the period, how the scheduler treated
 * it (/proc/self/task/<tid>/schedstat and status): the share of the period it
 * ran, the share it sat RUNNABLE waiting for a core, how often it gave the
 * core up (voluntary: a futex, a sleep) and was taken off it (involuntary),
 * the core it ran on last and the cores it may use. Then the online / isolated
 * cores and each cpufreq policy's current frequency and ceiling (thermal
 * throttling lowers the ceiling). A sampling profile cannot tell a thread that
 * is blocked from one that is runnable and not getting a core; this can. */
void pl_schedstat_report(double period_s)
{
    struct Prev { int tid; unsigned long long run, wait, slices, vol, invol; };
    enum { MAXP = 512 };
    static Prev prev[MAXP];
    static int nprev = 0;
    static bool first = true;
    DIR* d = opendir("/proc/self/task");
    if (!d) return;
    if (!first) fprintf(stderr, "[sched] ---- last %.1f s ----\n", period_s);
    while (dirent* e = readdir(d)) {
        const int tid = atoi(e->d_name);
        if (tid <= 0) continue;
        char path[80], buf[2048];
        unsigned long long run = 0, wait = 0, slices = 0, vol = 0, invol = 0;
        snprintf(path, sizeof path, "/proc/self/task/%d/schedstat", tid);
        const bool have_ss = pl_read_small(path, buf, sizeof buf) && sscanf(buf, "%llu %llu %llu", &run, &wait, &slices) == 3;
        snprintf(path, sizeof path, "/proc/self/task/%d/status", tid);
        if (pl_read_small(path, buf, sizeof buf)) {
            static const char kv[] = "\nvoluntary_ctxt_switches:", kn[] = "\nnonvoluntary_ctxt_switches:";
            if (const char* q = strstr(buf, kv)) vol = strtoull(q + sizeof kv - 1, nullptr, 10);
            if (const char* q = strstr(buf, kn)) invol = strtoull(q + sizeof kn - 1, nullptr, 10);
        }
        Prev* pv = nullptr;
        for (int i = 0; i < nprev && !pv; i++) if (prev[i].tid == tid) pv = &prev[i];
        if (!pv && nprev < MAXP) { pv = &prev[nprev++]; *pv = Prev{ tid, run, wait, slices, vol, invol }; continue; }
        if (!pv) continue;
        const double run_pct = (double)(run - pv->run) / 1e7 / period_s, wait_pct = (double)(wait - pv->wait) / 1e7 / period_s;
        if (!first && (run_pct >= 2.0 || wait_pct >= 2.0)) {
            char comm[32] = "", st[1024];
            int cpu = -1;
            snprintf(path, sizeof path, "/proc/self/task/%d/comm", tid);
            pl_read_small(path, comm, sizeof comm);
            comm[strcspn(comm, "\n")] = 0;
            snprintf(path, sizeof path, "/proc/self/task/%d/stat", tid);
            if (pl_read_small(path, st, sizeof st)) {
                /* field 39 (processor), counted after the ")" that ends comm */
                const char* q = strrchr(st, ')');
                for (int f = 2; q && f < 39; f++) q = strchr(q + 1, ' ');
                if (q) cpu = atoi(q + 1);
            }
            cpu_set_t set;
            CPU_ZERO(&set);
            unsigned mask = 0;
            if (sched_getaffinity(tid, sizeof set, &set) == 0)
                for (int c = 0; c < 32; c++) if (CPU_ISSET(c, &set)) mask |= 1u << c;
            const PlaceKind kind = pl_kind_of(tid, nullptr);
            fprintf(stderr, "[sched] %5d %-15s run=%5.1f%% runnable-waiting=%5.1f%%%s slices/s=%-6.0f voluntary/s=%-6.0f "
                            "involuntary/s=%-6.0f last-cpu=%d allowed=0x%X%s%s\n",
                    tid, comm, run_pct, wait_pct, have_ss ? "" : " (no schedstat)",
                    (double)(slices - pv->slices) / period_s, (double)(vol - pv->vol) / period_s,
                    (double)(invol - pv->invol) / period_s, cpu, mask,
                    kind != PK_NONE ? " <- " : "", kPlaceKindName[kind]);
        }
        *pv = Prev{ tid, run, wait, slices, vol, invol };
    }
    closedir(d);
    if (!first) {
        char a[256], b[256], line[512];
        int p = 0;
        pl_read_small("/sys/devices/system/cpu/online", a, sizeof a);
        a[strcspn(a, "\n")] = 0;
        if (!pl_read_small("/sys/devices/system/cpu/isolated", b, sizeof b)) snprintf(b, sizeof b, "?");
        b[strcspn(b, "\n")] = 0;
        line[0] = 0;
        for (int c = 0; c < 16; c++) {
            char cur[64], max[64], path[96];
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpufreq/policy%d/scaling_cur_freq", c);
            if (!pl_read_small(path, cur, sizeof cur)) continue;
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpufreq/policy%d/scaling_max_freq", c);
            if (!pl_read_small(path, max, sizeof max)) snprintf(max, sizeof max, "0");
            p += snprintf(line + p, sizeof line - (size_t)p, " %d:%ld/%ld", c, atol(cur) / 1000, atol(max) / 1000);
            if (p >= (int)sizeof line - 32) break;
        }
        fprintf(stderr, "[sched] cpus online=%s isolated=%s | policy:cur/max MHz%s\n", a, b, line);
    }
    first = false;
}

/* Every 2 s: each thread of the process onto its cores, again if it was moved
 * (a new thread, or a cgroup change that reset its mask). */
void* pl_loop(void*)
{
    prctl(PR_SET_NAME, "placer", 0, 0, 0);
    int ss_tick = 0;
    struct timespec ss_t0;
    clock_gettime(CLOCK_MONOTONIC, &ss_t0);
    for (;;) {
        DIR* d = opendir("/proc/self/task");
        if (d) {
            while (dirent* e = readdir(d)) {
                const int tid = atoi(e->d_name);
                if (tid <= 0) continue;
                char path[64], comm[32] = "";
                snprintf(path, sizeof path, "/proc/self/task/%d/comm", tid);
                pl_read_small(path, comm, sizeof comm);
                comm[strcspn(comm, "\n")] = 0;
                int index = 0;
                const PlaceKind kind = pl_kind_of(tid, &index);
                /* A thread that inherited the name of the thread that made it
                 * ("ppu main", "rsx fifo") and is not that thread: mark it, so
                 * top and simpleperf do not show two of them. */
                if (kind == PK_NONE && (!strcmp(comm, "ppu main") || !strcmp(comm, "rsx fifo"))) {
                    strcat(comm, ">");
                    snprintf(path, sizeof path, "/proc/self/task/%d/comm", tid);
                    if (FILE* f = fopen(path, "w")) { fputs(comm, f); fclose(f); }
                }
                if (!s_pl_place) continue;
                const bool audio = strstr(comm, "Audio") || strstr(comm, "audio");
                const cpu_set_t* want = pl_set_for(kind, audio);
                cpu_set_t cur;
                CPU_ZERO(&cur);
                if (sched_getaffinity(tid, sizeof cur, &cur) == 0 && CPU_EQUAL(&cur, want)) continue;
                if (sched_setaffinity(tid, sizeof *want, want) == 0 && kind != PK_NONE) {
                    char b[96];
                    fprintf(stderr, "[android] thread placement: %d '%s' %d re-placed -> cpu %s\n", tid,
                            kPlaceKindName[kind], index, pl_cpus_str(want, b, sizeof b));
                }
            }
            closedir(d);
        }
        sleep(2);
        if (s_pl_schedstat && ++ss_tick >= 5) {
            struct timespec t1;
            clock_gettime(CLOCK_MONOTONIC, &t1);
            pl_schedstat_report((double)(t1.tv_sec - ss_t0.tv_sec) + (double)(t1.tv_nsec - ss_t0.tv_nsec) / 1e9);
            ss_t0 = t1;
            ss_tick = 0;
        }
    }
    return nullptr;
}

bool pl_env_on(const char* knob)
{
    const char* e = getenv(knob);
    return e && *e && strcmp(e, "0") != 0;
}

/* infamous2_android_setup, after env.txt: the knobs and the cores. */
void place_init()
{
    static const char* const kCpuKnobs[] = { "INFAMOUS2_MAIN_CPUS", "INFAMOUS2_RSX_CPUS", "INFAMOUS2_PRESENT_CPUS",
                                             "INFAMOUS2_SPU_CPUS", "INFAMOUS2_PPU_CPUS", "INFAMOUS2_AUDIO_SPU",
                                             "INFAMOUS2_AUDIO_SPU_CPUS", "INFAMOUS2_REST_CPUS" };
    bool want = false;
    for (const char* k : kCpuKnobs) if (const char* e = getenv(k); e && *e) want = true;
    if (const char* e = getenv("INFAMOUS2_THREAD_PLACE"); e && *e) want = strcmp(e, "0") != 0;
    s_pl_schedstat = pl_env_on("INFAMOUS2_SCHEDSTAT");
    s_pl_adpf_main = pl_env_on("INFAMOUS2_ADPF_MAIN");
    const bool nice = getenv("INFAMOUS2_MAIN_NICE") || getenv("INFAMOUS2_RSX_NICE") || getenv("INFAMOUS2_SPU_NICE");

    if (want) {
        long lo = 0, hi = 0;
        int n = 0;
        for (; n < kPlaceMaxCpus; n++) {
            char path[96];
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", n);
            FILE* f = fopen(path, "r");
            if (!f) break;
            if (fscanf(f, "%ld", &s_pl_freq[n]) != 1) s_pl_freq[n] = 0;
            fclose(f);
            if (!lo || s_pl_freq[n] < lo) lo = s_pl_freq[n];
            if (s_pl_freq[n] > hi) hi = s_pl_freq[n];
        }
        s_pl_ncpu = n; s_pl_hi = hi; s_pl_lo = lo;
        cpu_set_t prime;
        CPU_ZERO(&prime); CPU_ZERO(&s_pl_rest); CPU_ZERO(&s_pl_slow); CPU_ZERO(&s_pl_main);
        for (int i = 0; i < n; i++) {
            if (s_pl_freq[i] == hi) CPU_SET(i, &prime); else CPU_SET(i, &s_pl_rest);
            if (s_pl_freq[i] == lo) CPU_SET(i, &s_pl_slow); else CPU_SET(i, &s_pl_main);
        }
        if (n < 3 || lo == hi || CPU_COUNT(&s_pl_rest) < 2) {
            fprintf(stderr, "[android] thread placement: not on this device (%d cores, %ld..%ld MHz)\n",
                    n, lo / 1000, hi / 1000);
        } else {
            pl_parse_set("INFAMOUS2_MAIN_CPUS", &s_pl_main);
            s_pl_have_rsx = pl_parse_set("INFAMOUS2_RSX_CPUS", &s_pl_rsx);
            s_pl_have_present = pl_parse_set("INFAMOUS2_PRESENT_CPUS", &s_pl_present);
            s_pl_have_spu = pl_parse_set("INFAMOUS2_SPU_CPUS", &s_pl_spu);
            s_pl_have_ppu = pl_parse_set("INFAMOUS2_PPU_CPUS", &s_pl_ppu);
            pl_parse_set("INFAMOUS2_REST_CPUS", &s_pl_rest);
            if (const char* a = getenv("INFAMOUS2_AUDIO_SPU"); a && *a >= '0' && *a <= '9' &&
                                                                   !(a[0] == '0' && (a[1] == 'x' || a[1] == 'X'))) {
                s_pl_audio_spu = atoi(a);
                s_pl_audio_cpus = s_pl_slow;
                pl_parse_set("INFAMOUS2_AUDIO_SPU_CPUS", &s_pl_audio_cpus);
            } else if (a && *a) {
                pl_parse_audio_groups(a);
                if (s_pl_aud_groups) {
                    s_pl_audio_cpus = s_pl_slow;
                    pl_parse_set("INFAMOUS2_AUDIO_SPU_CPUS", &s_pl_audio_cpus);
                }
            }
            s_pl_place = true;
            /* The line to look for in game-last.log: what each class got. */
            char bp[64], bs[64], m[64], r[64], pr[64], sp[64], pp[64], au[64], re[64];
            fprintf(stderr, "[android] thread placement: on, %d cores, prime cpu %s at %ld MHz, slow cpu %s at %ld MHz | "
                            "main=%s rsx=%s%s present=%s%s spu=%s%s ppu=%s%s audio-spu=%s audio=%s rest=%s\n",
                    n, pl_cpus_str(&prime, bp, sizeof bp), hi / 1000, pl_cpus_str(&s_pl_slow, bs, sizeof bs), lo / 1000,
                    pl_cpus_str(&s_pl_main, m, sizeof m),
                    pl_cpus_str(pl_set_for(PK_RSX, false), r, sizeof r), s_pl_have_rsx ? "" : "(rest)",
                    pl_cpus_str(pl_set_for(PK_PRESENT, false), pr, sizeof pr), s_pl_have_present ? "" : "(rest)",
                    pl_cpus_str(pl_set_for(PK_SPU, false), sp, sizeof sp), s_pl_have_spu ? "" : "(rest)",
                    pl_cpus_str(pl_set_for(PK_PPU, false), pp, sizeof pp), s_pl_have_ppu ? "" : "(rest)",
                    s_pl_audio_spu >= 0 || s_pl_aud_groups ? pl_cpus_str(&s_pl_audio_cpus, au, sizeof au) : "-",
                    pl_cpus_str(&s_pl_slow, bs, sizeof bs), pl_cpus_str(&s_pl_rest, re, sizeof re));
        }
    } else {
        fprintf(stderr, "[android] thread placement: off (INFAMOUS2_THREAD_PLACE=1 or an INFAMOUS2_*_CPUS knob turns it on)\n");
    }
    s_pl_hooks = s_pl_place || s_pl_schedstat || nice || s_pl_adpf_main || pl_env_on("INFAMOUS2_THREAD_NAMES");
    if (s_pl_hooks) {
        pthread_t t;
        if (pthread_create(&t, nullptr, pl_loop, nullptr) == 0) pthread_detach(t);
    }
}
}  // namespace

extern "C" void ps3_android_adpf_register_thread(int32_t tid);

/* main.cpp: the guest's main PPU thread (the one ppu_run starts on). */
extern "C" void infamous2_android_main_ppu_thread(void)
{
    if (!s_pl_hooks) return;
    const int tid = pl_gettid();
    {
        std::lock_guard<std::mutex> lk(s_pl_mu);
        pl_remember_locked(tid, PK_MAIN, 0);
    }
    prctl(PR_SET_NAME, "ppu main", 0, 0, 0);
    pl_nice_self("INFAMOUS2_MAIN_NICE");
    if (s_pl_adpf_main) ps3_android_adpf_register_thread((int32_t)tid);
    pl_place(tid, PK_MAIN, 0);
}

/* main.cpp's frame_clock, before the backend starts: the thread that walks the
 * FIFO and encodes the draws. Named before rsx_backend_init, so the present
 * thread it starts there inherits the name (pl_note_thread looks for it). */
extern "C" void infamous2_android_rsx_thread(void)
{
    if (!s_pl_hooks) return;
    const int tid = pl_gettid();
    {
        std::lock_guard<std::mutex> lk(s_pl_mu);
        pl_remember_locked(tid, PK_RSX, 0);
    }
    prctl(PR_SET_NAME, "rsx fifo", 0, 0, 0);
    pl_nice_self("INFAMOUS2_RSX_NICE");
    pl_place(tid, PK_RSX, 0);
}

/* runtime/platform/host_qos.h (weak there): an interactive thread starting. */
extern "C" void ps3_android_adpf_register_thread(int32_t tid)
{
    if (tid <= 0) return;
    pl_note_thread((int)tid);   /* thread placement: off by default, then a flag test */
    std::lock_guard<std::mutex> lk(s_adpf_mu);
    if (s_adpf_shutdown) return;
    for (int i = 0; i < s_adpf_num_tids; i++)
        if (s_adpf_tids[i] == tid) return;
    if (s_adpf_num_tids >= kAdpfMaxTids) {
        adpf_prune_dead_locked();
        if (s_adpf_num_tids >= kAdpfMaxTids) return;
    }
    s_adpf_tids[s_adpf_num_tids++] = tid;
    if (s_adpf_sess && s_adpf_api.setThreads) adpf_set_threads_locked();
}

/* runtime/syscalls/lv2_register.c (weak there): an SPU host thread starting,
 * with its thread group. Thread placement only (off: a flag test). */
extern "C" void ps3_android_spu_thread_group(uint32_t group_id, uint32_t index, uint32_t group_threads,
                                             int32_t group_prio, const char* group_name)
{
    pl_note_spu_group(group_id, index, group_threads, group_prio, group_name);
}

/* main.cpp, per presented frame: the time since the last one. */
extern "C" void ps3_android_adpf_frame(int64_t target_ns, int64_t actual_ns)
{
    std::lock_guard<std::mutex> lk(s_adpf_mu);
    if (s_adpf_shutdown) return;
    if (!s_adpf_init_tried) adpf_init_locked();
    if (!s_adpf_mgr) return;
    if (target_ns <= 0) target_ns = 28000000LL;
    if (!s_adpf_sess) {
        adpf_prune_dead_locked();
        if (s_adpf_num_tids <= 0) return;
        s_adpf_sess = s_adpf_api.createSession(s_adpf_mgr, s_adpf_tids, (size_t)s_adpf_num_tids, target_ns);
        if (!s_adpf_sess) {
            fprintf(stderr, "[adpf] createSession failed for %d threads; no session\n", s_adpf_num_tids);
            s_adpf_mgr = nullptr;
            dlclose(s_adpf_lib); s_adpf_lib = nullptr; s_adpf_api = {};
            return;
        }
        s_adpf_sess_tids = s_adpf_num_tids;
        s_adpf_last_target_ns = target_ns;
        s_adpf_last_report_ns = s_adpf_pending_max_ns = 0;
        fprintf(stderr, "[adpf] session: %d threads, target %.2f ms, setThreads %s, rate %lld ns\n",
                s_adpf_num_tids, (double)target_ns / 1e6, s_adpf_api.setThreads ? "yes" : "no",
                (long long)s_adpf_pref_rate_ns);
    }
    if (target_ns != s_adpf_last_target_ns) {
        const int rc = s_adpf_api.updateTargetWorkDuration(s_adpf_sess, target_ns);
        if (rc != 0) { adpf_close_stale_locked("updateTargetWorkDuration", rc); return; }
        s_adpf_last_target_ns = target_ns;
    }
    /* Every frame, even the ones the rate limit below holds back. */
    if (s_adpf_actual_cpu) actual_ns = adpf_cpu_actual_locked(actual_ns, target_ns);
    if (actual_ns < kAdpfMinActualNs) actual_ns = kAdpfMinActualNs;
    else if (actual_ns > kAdpfMaxActualNs) actual_ns = kAdpfMaxActualNs;
    const int64_t now_ns = adpf_mono_ns();
    if (s_adpf_pref_rate_ns > 0 && s_adpf_last_report_ns > 0 &&
        now_ns - s_adpf_last_report_ns < (s_adpf_pref_rate_ns * 3) / 4) {
        if (actual_ns > s_adpf_pending_max_ns) s_adpf_pending_max_ns = actual_ns;
        return;
    }
    if (s_adpf_pending_max_ns > actual_ns) actual_ns = s_adpf_pending_max_ns;
    s_adpf_pending_max_ns = 0;
    const int rc = s_adpf_api.reportActualWorkDuration(s_adpf_sess, actual_ns);
    if (rc != 0) { adpf_close_stale_locked("reportActualWorkDuration", rc); return; }
    s_adpf_last_report_ns = now_ns;
}

static void adpf_reset_clock(void)
{
    std::lock_guard<std::mutex> lk(s_adpf_mu);
    s_adpf_last_target_ns = s_adpf_last_report_ns = s_adpf_pending_max_ns = 0;
    s_adpf_cpu_sample_ns = 0;   /* INFAMOUS2_ADPF_ACTUAL=cpu: start the samples over */
}

static void adpf_shutdown(void)
{
    std::lock_guard<std::mutex> lk(s_adpf_mu);
    if (s_adpf_shutdown) return;
    s_adpf_shutdown = true;
    if (s_adpf_sess && s_adpf_api.closeSession) s_adpf_api.closeSession(s_adpf_sess);
    s_adpf_sess = nullptr; s_adpf_mgr = nullptr; s_adpf_api = {};
    if (s_adpf_lib) { dlclose(s_adpf_lib); s_adpf_lib = nullptr; }
}

static void android_perf_atexit(void)
{
    infamous2_android_set_turbo(0);
    adpf_shutdown();
}

static int android_lifecycle_watch(void*, SDL_Event* ev)
{
    if (!ev) return 1;
    switch (ev->type) {
    case SDL_APP_WILLENTERBACKGROUND:
    case SDL_APP_TERMINATING:
        infamous2_android_set_turbo(0);
        adpf_reset_clock();
        break;
    case SDL_APP_DIDENTERFOREGROUND:
        infamous2_android_set_turbo(1);
        adpf_reset_clock();
        break;
    default:
        break;
    }
    return 1;
}

void infamous2_android_setup(int* argc, char*** argv)
{
    (void)argc; (void)argv;
    const char* internal = SDL_AndroidGetInternalStoragePath();
    s_root = internal ? internal : "/data/local/tmp/infamous2";
    if (const char* r = getenv("INFAMOUS2_ROOT"); r && *r) s_root = r;
    mkdirs(s_root);
    log_start();
    printf("[android] root %s\n", s_root.c_str());

    read_env_file();
    /* Thread placement on by default: the RSX frame thread alone on the prime
     * core, the SPU and main PPU threads on the mid cores. Tablet (8s Gen 4),
     * pier, two runs each: 20.5/20.8 fps against 19.5/18.6 with no placement,
     * 18.4/19.0 with SPU+RSX on the fast cores, 17.3/18.0 with inFAMOUS 1's
     * layout. env.txt with INFAMOUS2_THREAD_PLACE=0 turns it off. */
    set_default("INFAMOUS2_RSX_CPUS", "prime");
    set_default("INFAMOUS2_SPU_CPUS", "noslow");
    set_default("INFAMOUS2_MAIN_CPUS", "noslow");
    place_init();

    const std::string r = s_root;
    const std::string vfs = r + "/vfs";
    mkdirs(vfs);
    mkdirs(r + "/dev_flash");
    mkdirs(r + "/gamedata/dev_hdd0/home/00000001/savedata");
    mkdirs(r + "/cache/spirv");
    mkdirs(r + "/cache/pipeguard");
    mkdirs(r + "/mods");

    /* run.sh's environment, with the app's folders for the Mac's. */
    set_default("PS3_VFS_ROOT", vfs);
    set_default("PS3_HDD0_ROOT", vfs + "/dev_hdd0");
    set_default("PS3_DEV_FLASH", r + "/dev_flash");
    set_default("PS3_TITLE", "inFAMOUS 2");
    set_default("PS3_BOOT_PATH", "/dev_hdd0/game/NPUA80638/USRDIR/EBOOT.BIN");
    set_default("PS3_GAMEDATA_ROOT", r + "/gamedata");
    set_default("PS3_LANG", "pt");
    set_default("PS3_MODS_DIR", r + "/mods");
    /* RPCS3's patch file (Skip Intro and the others), pushed by push_data.sh. */
    set_default("PS3_PATCH_YML", r + "/patch.yml");
    set_default("GCM_SEMA_ACQUIRE", "1");
    set_default("GCM_SEMA_ACQUIRE_MS", "200");
    set_default("GCM_PARK_GRACE_MS", "1000");
    /* PPU stores into a line an SPU has reserved take no stripe lock (PUTLLC
     * commits with 16-byte compare-and-swaps instead), and indirect calls the
     * table resolves skip the dispatcher's diagnostics. Both are part of every
     * tablet build measured since 2026-12-24. env.txt PS3_COH_LOCKFREE=0 /
     * PS3_ICALL_FAST=0 = the old paths. */
    set_default("PS3_COH_LOCKFREE", "2");
    set_default("PS3_ICALL_FAST", "1");
    /* The SPU runtime's own cost per MFC command (toolkit spu_channels.c,
     * PS3_SPURT): one fence per command where there were four, the MFC
     * latches inline in the lifted code (PORT_SPU_CH_INLINE), resident
     * overlays found before their bytes are compared, direct command
     * entries. Walking A/B on the tablet: +3.6% fps, -2.3% process CPU.
     * env.txt PS3_SPURT=0 = the old path. */
    set_default("PS3_SPURT", "39");
    /* Bulk guest-memory copies with paired 128-bit loads/stores (each aligned
     * 64-bit half is still single-copy atomic, as the loop's stores are) and
     * the overlay GET source index (a 128-bit set of candidates instead of
     * the full walk; PS3_SPU_OVL_INDEX=2 verified 0 misses over 100 s of
     * walking). Walking tablet ABBA with frame generation on: 22.41 vs
     * 22.10 fps (+1.4%) and 480% vs 490% process CPU. env.txt PS3_GM_WIDE=0
     * or PS3_SPU_OVL_INDEX=0 gives the old paths. */
    set_default("PS3_GM_WIDE", "1");
    set_default("PS3_SPU_OVL_INDEX", "1");
    /* The SPU light and SSAO jobs as GPU passes (run.sh's defaults): the
     * Vulkan backend's light_pass/ssao_pass, the Metal ones' shaders in HLSL.
     * On the SPU threads they were most of a frame's CPU time on the tablet.
     * env.txt with PS3RECOMP_ENG_GPU_LIGHT= (empty) puts both back on the SPUs. */
    set_default("PS3RECOMP_ENG_GPU_LIGHT", "07000B80:07384B80");
    set_default("PS3RECOMP_ENG_GPU_SSAO", "0F800000");
    /* Objects drawn out to 90% of the PS3's distances (draw_distance.c): the
     * SPU visibility work grows with the square of the distance. 0.9 is the
     * lowest Erik accepts (draw_distance.c clamps there): the frame rate has
     * to come from faster code, not a smaller world. env.txt with
     * PS3_DRAW_DISTANCE=1 gives the PS3's back. */
    set_default("PS3_DRAW_DISTANCE", "0.9");
    /* PS3_ASPECT's HUD boundary (run.sh); read only with a wide aspect. */
    set_default("PS3_ASPECT_HUD_AFTER", "136d0d1989147bd8");
    set_default("PS3_VERBOSE", "0");
    if (chdir(r.c_str()) != 0) perror("[android] chdir");

    /* The Vulkan backend with a window and the guest's own programs, as the
     * Resistance and PES ports run it on the same Adreno tablet. */
    set_default("PS3RECOMP_SPIRV_CACHE", r + "/cache/spirv");
    /* Adreno's shader compiler can crash in vkCreateGraphicsPipelines: the
     * pair that killed a run is skipped on the next one. */
    set_default("PS3RECOMP_VK_PIPE_GUARD", r + "/cache/pipeguard");
    set_default("PS3RECOMP_VK_PIPELINE_CACHE", r + "/cache/vk_pipelines.bin");
    /* Async Vulkan pipeline compilation stays OFF by default: while a new
     * pipeline compiles in the background its draws are skipped, so objects
     * vanish or pop in for a few frames the first time they are seen. That is
     * visible damage, so it fails the port's rule whatever it saves.
     * PS3RECOMP_VK_ASYNC_PIPE=1 in env.txt turns it on for testing. */
    set_default("PS3RECOMP_VK_ASYNC_PIPE", "0");
    set_default("PS3RECOMP_VK_ASYNC_THREADS", "2");
    /* Native NEON Edge vertex decode / encode / index decode (spu_native_edge.c):
     * on, proven like the other natives. Live compare against the regions
     * (PS3_SPU_NATIVE_EDGE=2): 7.1 M calls in two walking runs, 0 differ;
     * in-run A/B +5.0% and +6.1% fps (25 of 32 segments); clean video.
     * PS3_SPU_NATIVE_EDGE=0 in env.txt turns it off. */
    set_default("PS3_SPU_NATIVE_EDGE", "1");
    /* Native NEON BSP polygon clipper (spu_native_j220.c, Render4 0x068D8):
     * verified bit-exact (10,000 host live-compare BSP tests, 0 differ) with
     * journaled fallback on exp-255 / overflow / misaligned inputs.
     * PS3_SPU_NATIVE_J220=0 in env.txt turns it off; =2 runs live compare. */
    set_default("PS3_SPU_NATIVE_J220", "1");
    set_default("PS3RECOMP_VK_WINDOW", "1");
    set_default("PS3RECOMP_FULLSCREEN", "1");
    set_default("PS3RECOMP_VK_GUEST_PROGRAMS", "1");
    set_default("VK_DRAW_BATCH", "1");
    /* Draw batching and command recording as measured on the tablet (pier):
     * index cache on, no sub-batch cap, 64 commands per secondary buffer,
     * batches up to 16384 draws. 11.9 -> 14.8-15.1 fps together. */
    set_default("VK_INDEX_CACHE", "1");
    set_default("VK_SUB_CMDS", "64");
    set_default("VK_DRAW_BATCH_MAX", "16384");
    /* The submit side: a draw takes only the bytes it writes of the uniform
     * ring (VK_EB_UB_PACK), so a walking frame no longer fills the 32 MB ring
     * (each full ring was a flush that waits for the GPU), and sub-buffers of
     * 2048 draws are submitted without a fence wait, held back to the end of
     * a merged pass (VK_SUB_PASS_ALIGN). Fence waits 7.8 -> 3.2 ms a frame, ring fulls
     * 1.0 -> 0. env.txt VK_SUB_BATCH_MAX=0 and VK_EB_UB_PACK=0 = as before. */
    set_default("VK_SUB_BATCH_MAX", "2048");
    set_default("VK_SUB_PASS_ALIGN", "4");
    set_default("VK_EB_UB_PACK", "1");
    /* RSX thread CPU per draw (walking, A/B inside one run): resident vertex
     * and index cache entries checked with a sampled hash and the full one
     * every 8th frame (58.6 M sampled checks against the full hash: 0
     * missed), an index-cache hit writing only the reference the fetch plan
     * reads, and texture units decoded only when their registers moved
     * (17.8 M draws verified, 0 mismatches). Together with the submit side:
     * -5.3% RSX CPU per draw, +4.5% fps. Each one =0 in env.txt is the old path. */
    set_default("PS3RECOMP_ENG_VC_SPARSE", "1");
    set_default("PS3RECOMP_ENG_LAZY_REFS", "1");
    set_default("PS3RECOMP_ENG_TEX_WGEN", "1");
    /* Guest write tracking: pages under vertex/index/texture spans that stay
     * the same go read-only (64 KB blocks, so mprotect does not split large
     * folios), and an entry whose blocks were never written skips its hash.
     * Verify run (=2): 2.6 M reuses, 0 missed, 0.01 faults a frame. Walking
     * ABBA: fps 20.6 vs 20.2 (noise), total process CPU -2% (459/458 vs
     * 469/468%), RSX thread 60-61 vs 65% busy; video clean. =0 = hashing. */
    set_default("PS3RECOMP_ENG_WTRACK", "1");
    set_default("PS3RECOMP_ENG_WTRACK_SHIFT", "16");
    /* Framebuffer fetch for the G-buffer decals that read their own target
     * (input attachments, raster-order access on Adreno): colour copies fall
     * from ~131 to 3-4 a frame and render passes from ~351 to ~67, +15-18% fps,
     * picture unchanged (video, flicker scan). env.txt VK_FBFETCH=0 = copies. */
    set_default("VK_FBFETCH", "1");
    set_default("PS3RECOMP_RSX_PRESENT_THREAD", "1");
    set_default("PS3RECOMP_ENG_TEXHASH_BACKOFF", "3");
    /* Room for the open world's textures: at the engine's 1024 a wide view
     * over the canal evicted and re-created up to 305 a frame (worst 5 s of
     * a walking run 6.8 fps); at 3072 at most ~9, worst 5 s 11-13 fps, RSS
     * about the same. env.txt PS3RECOMP_ENG_TEXCACHE=1024 = engine default. */
    set_default("PS3RECOMP_ENG_TEXCACHE", "3072");
    /* Reuse released VkImage + VkDeviceMemory allocations (avoids vkCreateImage
     * / vkAllocateMemory hitches while streaming New Marais) and ask SurfaceFlinger
     * for 60 Hz instead of 120/144 Hz (less display/compositor heat and even 2:1
     * pacing at 30 fps). Override with =0 in env.txt. */
    set_default("VK_IMG_POOL", "1");
    set_default("PS3_SURFACE_FPS", "60");
    /* A 1200-row swapchain: the 720p frame is scaled up by the display
     * hardware instead of being blitted into a 3504x2190 one each frame and
     * read back by the compositor. The game still renders 720p. Walking runs:
     * ~18.0 vs ~17.2 fps, picture clean (video, flicker scan).
     * env.txt PS3RECOMP_VK_SWAPCHAIN_MAX_H=0 = the window's size. */
    set_default("PS3RECOMP_VK_SWAPCHAIN_MAX_H", "1200");
    /* No keyboard on a tablet: SDL controllers only. Disable libusb HIDAPI
     * enumeration to avoid periodic ~470 ms controller-lock hitches. */
    set_default("PAD_NO_KEYBOARD", "1");
    set_default("SDL_HIDAPI_LIBUSB", "0");
    /* Thermal defaults for sustained Android play without throttling:
     *   - ADPF reports busiest-thread CPU work instead of wall time (avoids
     *     pinning all cores at max voltage when below 30 fps);
     *   - Adreno idle power control stays enabled (set =1 in env.txt to force);
     *   - 50 us timer slack lets the kernel coalesce wakeups. */
    set_default("INFAMOUS2_ADPF_ACTUAL", "cpu");
    set_default("INFAMOUS2_ADRENO_TURBO", "0");
    set_default("INFAMOUS2_TIMERSLACK_NS", "50000");
    /*  - The main thread's two busy-waits on SPU jobs (func_0032E030's scan,
     *    func_0029A8EC's task loop; android/liftopt.sh puts job_spin_wait.c's
     *    calls in them) nap 50 us per pass that completed nothing, after 50 us
     *    of spinning: no guest result changes, only when a pass runs. They spun
     *    ~7.8 ms a frame on the cores the SPU workers need. Walking, in-run
     *    A/B +7.4% fps and -6% of a core; ABBA with the defaults above 22.10/
     *    22.17 vs 21.58/21.39 fps, process CPU 488/511% vs 525/539%, clean
     *    video (2026-12-27). INFAMOUS2_JOB_NAP_US=0 in env.txt = off. */
    set_default("INFAMOUS2_JOB_NAP_US", "50");

    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    /* The tablet's accelerometer is not a pad: SDL would list it as joystick 0. */
    SDL_SetHint(SDL_HINT_ACCELEROMETER_AS_JOYSTICK, "0");

    /* INFAMOUS2_TIMERSLACK_NS (from the inFAMOUS 1 port): the timer slack of
     * this thread, which every thread the game starts from here on inherits
     * (PR_SET_TIMERSLACK is per thread). Default 1000 = 1 us, as before; 0
     * (or anything not a positive number) leaves the inherited value, the
     * kernel's 50 us. A larger slack lets the kernel merge timer wakeups:
     * longer idle periods, less heat. */
    {
        long slack = 50000;
        if (const char* e = getenv("INFAMOUS2_TIMERSLACK_NS"); e && *e) slack = atol(e);
        if (slack > 0) prctl(PR_SET_TIMERSLACK, (unsigned long)slack, 0, 0, 0);
        fprintf(stderr, "[android] timer slack %ld ns (INFAMOUS2_TIMERSLACK_NS)%s\n", slack,
                slack > 0 ? "" : ": left as inherited");
    }
    infamous2_android_set_turbo(1);
    atexit(android_perf_atexit);
    SDL_AddEventWatch(android_lifecycle_watch, nullptr);

    static std::string elf = vfs + "/PS3_GAME/USRDIR/EBOOT.elf";
    if (const char* e = getenv("INFAMOUS2_ELF"); e && *e) elf = e;
    if (!exists(elf))
        fprintf(stderr, "[android] %s is missing: push the game with android/push_data.sh\n", elf.c_str());
    static char arg0[] = "Infamous2Recomp";
    static char* av[3] = { arg0, (char*)elf.c_str(), nullptr };
    *argc = 2;
    *argv = av;
}

#endif /* __ANDROID__ */
