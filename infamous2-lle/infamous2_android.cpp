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
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <mutex>

#include <string>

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

/* runtime/platform/host_qos.h (weak there): an interactive thread starting. */
extern "C" void ps3_android_adpf_register_thread(int32_t tid)
{
    if (tid <= 0) return;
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
    /* The SPU light and SSAO jobs as GPU passes (run.sh's defaults): the
     * Vulkan backend's light_pass/ssao_pass, the Metal ones' shaders in HLSL.
     * On the SPU threads they were most of a frame's CPU time on the tablet.
     * env.txt with PS3RECOMP_ENG_GPU_LIGHT= (empty) puts both back on the SPUs. */
    set_default("PS3RECOMP_ENG_GPU_LIGHT", "07000B80:07384B80");
    set_default("PS3RECOMP_ENG_GPU_SSAO", "0F800000");
    /* Objects drawn out to 80% of the PS3's distances (draw_distance.c): the
     * SPU visibility work grows with the square of the distance. Tablet, at
     * the pier: 12.0 fps at x1, 16.0 at x0.7, 16.7 at x0.5. Erik keeps it at
     * 0.8-0.9 (below that the far scenery suffers). env.txt with
     * PS3_DRAW_DISTANCE=1 gives the PS3's back. */
    set_default("PS3_DRAW_DISTANCE", "0.8");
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
    set_default("PS3RECOMP_VK_WINDOW", "1");
    set_default("PS3RECOMP_FULLSCREEN", "1");
    set_default("PS3RECOMP_VK_GUEST_PROGRAMS", "1");
    set_default("VK_DRAW_BATCH", "1");
    set_default("PS3RECOMP_RSX_PRESENT_THREAD", "1");
    set_default("PS3RECOMP_ENG_TEXHASH_BACKOFF", "3");
    /* No keyboard on a tablet: SDL controllers only. */
    set_default("PAD_NO_KEYBOARD", "1");

    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    /* The tablet's accelerometer is not a pad: SDL would list it as joystick 0. */
    SDL_SetHint(SDL_HINT_ACCELEROMETER_AS_JOYSTICK, "0");

    prctl(PR_SET_TIMERSLACK, 1000UL, 0, 0, 0);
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
