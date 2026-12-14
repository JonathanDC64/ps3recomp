/*
 * ps3recomp - what an Android app needs of the platform layer (docs/200)
 *
 * SDL's Java glue loads the host as libmain.so and calls its SDL_main on a Java thread with a small stack, with no
 * stdout and no stderr, and no exe to take a folder from. This file has the three things that follow: plat_main
 * (the program's body on a thread with a big stack, as the Mac does), the log (fds 1 and 2 into logcat and a file),
 * and the folders and paths the Java side hands over in the environment (plat.h lists them). Then the performance
 * hint, which tells the phone each frame's time. Empty off Android.
 */
#if defined(__ANDROID__)

#include "plat.h"

#include <SDL3/SDL_system.h>
#include <android/log.h>
#include <android/performance_hint.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LOG_TAG "Soulbrandt"

/* ---- Folders ------------------------------------------------------------ */

static const char* env_dir(const char* name)
{
    const char* v = getenv(name);
    return v && *v ? v : NULL;
}

const char* plat_android_files(void) { return env_dir("DES_ANDROID_FILES"); }
const char* plat_android_home(void) { return env_dir("DES_ANDROID_HOME"); }

/* The two folders when the environment has none. The Java side sets them, but an arm64 build running under ARM
 * translation (an x86-64 emulator or Chromebook) has an environment of its own, copied before Java wrote to it:
 * there SDL asks Java. The app's folder on shared storage is <root>/Android/data/<package>/files, and home is
 * <root>/Soulbrandt. */
static void android_find_folders(void)
{
    if (!env_dir("DES_ANDROID_FILES")) {
        const char* f = SDL_GetAndroidInternalStoragePath();
        if (f && *f) setenv("DES_ANDROID_FILES", f, 0);
    }
    if (!env_dir("DES_ANDROID_HOME")) {
        const char* e = SDL_GetAndroidExternalStoragePath();
        const char* cut = e ? strstr(e, "/Android/data/") : NULL;
        char v[1024];
        if (cut && snprintf(v, sizeof v, "%.*s/Soulbrandt", (int)(cut - e), e) < (int)sizeof v)
            setenv("DES_ANDROID_HOME", v, 0);
    }
}

/* mkdir -p; 0 when `path` is a folder afterwards. */
static int make_dirs(const char* path)
{
    char tmp[1024];
    if (snprintf(tmp, sizeof tmp, "%s", path) >= (int)sizeof tmp) return -1;
    for (char* p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        mkdir(tmp, 0775);
        *p = '/';
    }
    if (mkdir(tmp, 0775) != 0 && errno != EEXIST) return -1;
    return 0;
}

/* setenv(name, "<base>/<rel>") unless the name is set already. */
static void default_env(const char* name, const char* base, const char* rel)
{
    char v[1024];
    if (env_dir(name) || snprintf(v, sizeof v, "%s/%s", base, rel) >= (int)sizeof v) return;
    setenv(name, v, 0);
}

/* The places the game's own folders go when the Java side names none: saves, the game's HDD folders and the
 * shader cache. The prepared copies of the encrypted files sit beside their originals (docs/200 section 1), which is
 * PS3_EDAT_PLAIN at the game's own root. Nothing here overrides a variable that is set. */
static void android_env_defaults(void)
{
    const char* home = plat_android_home();
    const char* files = plat_android_files();
    if (home) {
        default_env("PS3_SAVEDATA_ROOT", home, "savedata");
        default_env("PS3_HDD0_ROOT", home, "dev_hdd0");
        default_env("PS3_HDD1_ROOT", home, "dev_hdd1");
    }
    if (files) {
        default_env("PS3_SHADER_CACHE", files, "shader_cache");
        default_env("PS3_GAME_MODULE", files, "des_game.so");
    }
    const char* root = env_dir("PS3_VFS_ROOT");
    if (root && !env_dir("PS3_EDAT_PLAIN")) setenv("PS3_EDAT_PLAIN", root, 0);
    /* The GPU's time for the performance hint: two timestamps a recording. */
    const char* hint = getenv("PS3_PERF_HINT");
    if (!(hint && strcmp(hint, "0") == 0)) setenv("RSX_GPU_TIMES", "1", 0);
}

/* ---- The log ------------------------------------------------------------ */

static int s_log_file = -1;

/* One line, or a piece of one that filled the buffer: to logcat, and with its newline to the file. */
static void log_line(char* line, size_t n, int ended)
{
    if (s_log_file >= 0) {
        if (write(s_log_file, line, n) < 0) { /* (the file is a convenience; logcat has the line) */ }
        if (ended && write(s_log_file, "\n", 1) < 0) { }
    }
    line[n] = 0;
    __android_log_write(ANDROID_LOG_INFO, LOG_TAG, line);
}

static void* log_thread(void* arg)
{
    const int fd = (int)(intptr_t)arg;
    char buf[4096];
    size_t have = 0;
    for (;;) {
        const ssize_t r = read(fd, buf + have, sizeof buf - 1 - have);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        have += (size_t)r;
        size_t from = 0;
        for (size_t i = 0; i < have; i++) {
            if (buf[i] != '\n') continue;
            log_line(buf + from, i - from, 1);
            from = i + 1;
        }
        if (from == 0 && have == sizeof buf - 1) { log_line(buf, have, 0); from = have; }   /* (a line too long for logcat) */
        if (from) { memmove(buf, buf + from, have - from); have -= from; }
    }
    if (have) log_line(buf, have, 1);
    return NULL;
}

/* Android drops stdout and stderr: fds 1 and 2 go into a pipe, and a thread writes each line to logcat (tag
 * "Soulbrandt") and to $DES_ANDROID_HOME/logs/des.log (the one before it is des.prev.log). Once. */
void plat_android_log_start(void)
{
    static int done;
    if (done) return;
    done = 1;
    const char* home = plat_android_home();
    if (home) {
        char dir[1024], path[1100], prev[1100];
        snprintf(dir, sizeof dir, "%s/logs", home);
        if (make_dirs(dir) == 0) {
            snprintf(path, sizeof path, "%s/des.log", dir);
            snprintf(prev, sizeof prev, "%s/des.prev.log", dir);
            rename(path, prev);
            s_log_file = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0664);
        }
    }
    int p[2];
    if (pipe2(p, O_CLOEXEC) != 0) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "no pipe for the log: %s", strerror(errno));
        return;
    }
    pthread_t t;
    if (pthread_create(&t, NULL, log_thread, (void*)(intptr_t)p[0]) != 0) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "no thread for the log");
        close(p[0]);
        close(p[1]);
        return;
    }
    pthread_detach(t);
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    dup2(p[1], 1);
    dup2(p[1], 2);
    close(p[1]);
    if (s_log_file < 0 && home) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, "no log file in %s", home);
    fprintf(stderr, "[android] log started: files %s, home %s\n", plat_android_files() ? plat_android_files() : "(none)",
            home ? home : "(none)");
}

/* Developer knobs for the spike: <home>/knobs.txt, lines of KEY=VALUE ('#' starts a comment line). Each one is set,
 * over what the environment had, and logged. */
static void android_read_knobs(void)
{
    const char* home = plat_android_home();
    char path[1100], line[2048];
    if (!home || snprintf(path, sizeof path, "%s/knobs.txt", home) >= (int)sizeof path) return;
    FILE* f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char* key = line;
        while (*key == ' ' || *key == '\t') key++;
        char* end = key + strlen(key);
        while (end > key && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        char* eq = strchr(key, '=');
        if (*key == '#' || !eq || eq == key) continue;
        char* val = eq + 1;
        for (*eq = 0; eq > key && (eq[-1] == ' ' || eq[-1] == '\t'); ) *--eq = 0;
        while (*val == ' ' || *val == '\t') val++;
        setenv(key, val, 1);
        fprintf(stderr, "[android] knob %s=%s\n", key, val);
    }
    fclose(f);
}

/* What a restart hands over (plat.h): <files>/start.env, lines of KEY=VALUE (set) or -KEY (unset). Read once: the file
 * goes first, so a start that fails does not take it again. After the knobs, so the restart's choices win. */
static void android_read_start_env(void)
{
    const char* files = plat_android_files();
    char path[1100], line[4200];
    if (!files || snprintf(path, sizeof path, "%s/start.env", files) >= (int)sizeof path) return;
    FILE* f = fopen(path, "r");
    if (!f) return;
    unlink(path);
    while (fgets(line, sizeof line, f)) {
        char* end = line + strlen(line);
        while (end > line && (end[-1] == '\n' || end[-1] == '\r')) *--end = 0;
        if (line[0] == '-' && line[1]) {
            unsetenv(line + 1);
            fprintf(stderr, "[android] start: %s not set (a restart's)\n", line + 1);
            continue;
        }
        char* eq = strchr(line, '=');
        if (!eq || eq == line) continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
        fprintf(stderr, "[android] start: %s=%s (a restart's)\n", line, eq + 1);
    }
    fclose(f);
}

/* What SDL_main does first: the folders, the log, the knobs, a restart's handover, then the folder defaults. */
void plat_android_start(void)
{
    android_find_folders();
    plat_android_log_start();
    android_read_knobs();
    android_read_start_env();
    android_env_defaults();
}

/* ---- The performance hint (plat.h) -------------------------------------- */

/* The session is made for the API 33 the app needs; the call that also gives the GPU's time is API 35, found by
 * name so an older phone still gets the frame's time. */
static APerformanceHintSession* s_hint;
static int s_hint_state;   /* 0 not tried yet, 1 on, -1 off */
static struct {
    AWorkDuration* (*create)(void);
    void (*release)(AWorkDuration*);
    void (*start)(AWorkDuration*, int64_t);
    void (*total)(AWorkDuration*, int64_t);
    void (*cpu)(AWorkDuration*, int64_t);
    void (*gpu)(AWorkDuration*, int64_t);
    int (*report2)(APerformanceHintSession*, AWorkDuration*);
} s_wd;

static int64_t mono_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}

static int hint_open(void)
{
    const char* off = getenv("PS3_PERF_HINT");
    if (off && strcmp(off, "0") == 0) return 0;
    const char* f = getenv("PS3_HINT_FPS");
    int fps = f && *f ? atoi(f) : 30;
    if (fps < 10 || fps > 240) fps = 30;
    const int64_t target = 1000000000LL / fps;
    APerformanceHintManager* m = APerformanceHint_getManager();
    int32_t tid = (int32_t)gettid();
    s_hint = m ? APerformanceHint_createSession(m, &tid, 1, target) : NULL;
    if (!s_hint) {
        printf("[android] performance hint: this phone has none\n");
        return 0;
    }
    void* lib = dlopen("libandroid.so", RTLD_NOW);
    if (lib) {
        *(void**)&s_wd.create = dlsym(lib, "AWorkDuration_create");
        *(void**)&s_wd.release = dlsym(lib, "AWorkDuration_release");
        *(void**)&s_wd.start = dlsym(lib, "AWorkDuration_setWorkPeriodStartTimestampNanos");
        *(void**)&s_wd.total = dlsym(lib, "AWorkDuration_setActualTotalDurationNanos");
        *(void**)&s_wd.cpu = dlsym(lib, "AWorkDuration_setActualCpuDurationNanos");
        *(void**)&s_wd.gpu = dlsym(lib, "AWorkDuration_setActualGpuDurationNanos");
        *(void**)&s_wd.report2 = dlsym(lib, "APerformanceHint_reportActualWorkDuration2");
        if (!s_wd.create || !s_wd.release || !s_wd.start || !s_wd.total || !s_wd.cpu || !s_wd.gpu || !s_wd.report2)
            memset(&s_wd, 0, sizeof s_wd);
    }
    printf("[android] performance hint on: a frame's target %.1f ms, render thread %d%s\n", (double)target / 1e6,
           (int)tid, s_wd.report2 ? ", with the GPU's time" : "");
    return 1;
}

void plat_android_frame_hint(uint64_t frame_ns, uint64_t gpu_ns)
{
    if (s_hint_state < 0) return;
    if (!s_hint_state) s_hint_state = hint_open() ? 1 : -1;
    if (s_hint_state < 0 || !frame_ns) return;
    /* (a load's frame counts as one second: the clocks it asks for go no higher) */
    const int64_t total = frame_ns > 1000000000ULL ? 1000000000LL : (int64_t)frame_ns;
    if (s_wd.report2 && gpu_ns) {
        AWorkDuration* w = s_wd.create();
        s_wd.start(w, mono_ns() - total);
        s_wd.total(w, total);
        s_wd.cpu(w, total);
        s_wd.gpu(w, gpu_ns > 1000000000ULL ? 1000000000LL : (int64_t)gpu_ns);
        s_wd.report2(s_hint, w);
        s_wd.release(w);
        return;
    }
    APerformanceHint_reportActualWorkDuration(s_hint, total);
}

/* ---- The start's hold (plat.h) ------------------------------------------- */

static int s_hold_state;
static unsigned s_hold_done, s_hold_total;

void plat_android_hold_set(int state, unsigned done, unsigned total)
{
    __atomic_store_n(&s_hold_done, done, __ATOMIC_RELAXED);
    __atomic_store_n(&s_hold_total, total, __ATOMIC_RELAXED);
    __atomic_store_n(&s_hold_state, state, __ATOMIC_RELEASE);
}

int plat_android_hold_get(unsigned* done, unsigned* total)
{
    const int state = __atomic_load_n(&s_hold_state, __ATOMIC_ACQUIRE);
    if (done) *done = __atomic_load_n(&s_hold_done, __ATOMIC_RELAXED);
    if (total) *total = __atomic_load_n(&s_hold_total, __ATOMIC_RELAXED);
    return state;
}

/* ---- The program's thread ----------------------------------------------- */

typedef struct { int (*body)(int, char**); int argc; char** argv; int result; } body_args;

static void* body_thread(void* p)
{
    body_args* a = (body_args*)p;
    a->result = a->body(a->argc, a->argv);
    return NULL;
}

/* SDL_main runs on a Java thread with a small stack: the body runs on a thread with a big one (as on the Mac, but
 * this thread has no work to hand out, so it waits). */
int plat_main(int (*body)(int, char**), int argc, char** argv)
{
    static body_args a;
    a.body = body;
    a.argc = argc;
    a.argv = argv;
    pthread_attr_t attr;
    pthread_t t;
    int ok = pthread_attr_init(&attr) == 0;
    if (ok) {
        ok = pthread_attr_setstacksize(&attr, (size_t)16 << 20) == 0 && pthread_create(&t, &attr, body_thread, &a) == 0;
        pthread_attr_destroy(&attr);
    }
    if (!ok) {
        fprintf(stderr, "[plat] no thread for the program: it runs on the Java thread\n");
        return body(argc, argv);
    }
    pthread_join(t, NULL);
    return a.result;
}

#else
typedef int plat_android_off;   /* (a file with no declaration is not ISO C) */
#endif /* __ANDROID__ */
