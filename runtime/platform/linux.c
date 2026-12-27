// Linux host layer (runtime/platform.h). x86-64 and aarch64; Android (aarch64) too, where noted.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#ifdef __ANDROID__
#include <SDL3/SDL_system.h>  // (the app's folders)
#include <unwind.h>           // (bionic's backtrace() is API 33+)
#else
#include <execinfo.h>
#endif
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

#include "../platform.h"
#include "../project.h"
#include "../launcher_cli.h"
#include "../log.h"
#include "posix.h"

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

// ---- guest address space
// Everything readable/writable from the start, like macOS: the guest maps at 4K granularity, and untouched pages
// cost nothing (MAP_NORESERVE: the 12 GB window doesn't count against overcommit).
bool plat_reserve_guest(uint64_t lo, uint64_t hi) {
    void *p = mmap((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) return false;
    if (p != (void *)(uintptr_t)lo) { munmap(p, hi - lo); return false; }  // (kernels before 4.17: just a hint)
    return true;
}

void plat_commit(uint64_t addr, uint64_t size) { (void)addr; (void)size; }

int plat_protect(uint64_t addr, uint64_t size, int prot) {
    int p = prot == PLAT_PROT_NONE ? PROT_NONE : prot == PLAT_PROT_READ ? PROT_READ : PROT_READ | PROT_WRITE;
    return mprotect((void *)(uintptr_t)addr, size, p);
}

// ---- time
uint64_t plat_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

void plat_sleep_until_ns(uint64_t t) {
    struct timespec ts = {.tv_sec = (time_t)(t / 1000000000u), .tv_nsec = (long)(t % 1000000000u)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
}

// Real-time scheduling where the player may have it (rtkit / limits.conf), else just a higher priority: keeps the
// vsync thread on time while the guest threads load every core.
void plat_thread_realtime(uint64_t period_ns) {
    (void)period_ns;
    struct sched_param sp = {.sched_priority = 1};
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0) return;
    setpriority(PRIO_PROCESS, (id_t)gettid(), -10);  // (per thread on Linux; fails quietly without CAP_SYS_NICE)
}

// A lower priority (per thread on Linux; raising one's nice needs no privileges): shader builds after entering a room
// shared a Steam Deck's 8 hardware threads with the game's at equal weight.
void plat_thread_game(void) { setpriority(PRIO_PROCESS, (id_t)gettid(), -5); }  // (where the player may)
void plat_thread_background(void) { setpriority(PRIO_PROCESS, (id_t)gettid(), 10); }

// ---- process
#if defined(__x86_64__)
// The recompiled game code is built for x86-64-v3 (Makefile GENARCH: AVX2, FMA, BMI2), or for x86-64-v2 on a CPU
// without those (runtime/gamebuild.c gamebuild_x86_level): say so instead of crashing with an illegal
// instruction on a CPU older still.
static void require_cpu(void) {
    __builtin_cpu_init();
    if (__builtin_cpu_supports("sse4.2") && __builtin_cpu_supports("popcnt") && __builtin_cpu_supports("ssse3")) return;
    fprintf(stderr, "FATAL: " PROJECT_NAME " needs a CPU with SSE4.2 (Intel Nehalem / 2008 or newer, AMD Bulldozer / 2011 "
                    "or newer).\n");
    exit(1);
}
#else
static void require_cpu(void) {}
#endif

void plat_init(void) {
    if (prime_headless) return;  // stdout must remain the launcher's progress pipe; no dialogs
#ifdef __ANDROID__
    // The data root: the app's folder on the shared storage (Android/data/<package>/files) - game files, saves,
    // settings, the log - which adb and file managers reach over USB, where the app's private folder isn't. (runtime/
    // paths.c takes it from LARECOMP_DATA_ROOT; the game code library is loaded from a copy in the private folder:
    // runtime/gamelib.c.)
    const char *ext = SDL_GetAndroidExternalStoragePath();
    if (ext && *ext) {
        setenv("LARECOMP_DATA_ROOT", ext, 0);
        posix_log_to_file(getenv("LARECOMP_DATA_ROOT"));
    }
    return;
#endif
    char dir[1024];
    linux_data_root(dir, sizeof dir);  // (as runtime/paths.c picks it)
    posix_log_to_file(dir);
    require_cpu();
}

// A folder that already holds a setup: game files, the player's user/, or the files from before user/ (2026-11-29)
static bool has_setup(const char *dir) {
    static const char *const names[] = {"extracted", "user", "save", "nova.ini"};
    char p[1100];
    struct stat st;
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        snprintf(p, sizeof p, "%s/%s", dir, names[i]);
        if (stat(p, &st) == 0) return true;
    }
    return false;
}

// The data folder when neither LARECOMP_DATA_ROOT nor a source checkout's extracted/ names one (runtime/paths.c;
// plat_init's log too). Portable, as on Windows (2026-12-02): the folder the AppImage is in ($APPIMAGE: the AppImage
// itself is a read-only mount), or the program's own outside an AppImage. The game files go in extracted/ there, and
// saves, settings and logs in user/ beside the program, so moving or backing up the folder takes everything, and an
// AppImage on a Steam Deck's SD card keeps its game files there. $XDG_DATA_HOME/nova
// (~/.local/share/nova), the folder used until then, where that folder can't be written (an AppImage in /opt),
// or where it holds no setup yet and that one holds one from before. Returns why, for the log.
const char *linux_data_root(char *buf, size_t size) {
    char xdg[1024], dir[1024] = "";
    const char *x = getenv("XDG_DATA_HOME"), *home = getenv("HOME"), *ai = getenv("APPIMAGE");
    if (x && *x == '/') snprintf(xdg, sizeof xdg, "%s/" PROJECT_ID, x);
    else snprintf(xdg, sizeof xdg, "%s/.local/share/" PROJECT_ID, home && *home ? home : "/tmp");
    bool appimage = ai && *ai == '/';
    if (appimage) snprintf(dir, sizeof dir, "%s", ai);
    else if (!plat_exe_path(dir, sizeof dir)) dir[0] = 0;
    char *s = strrchr(dir, '/');
    if (s) *(s == dir ? s + 1 : s) = 0;
    const char *why = appimage ? "the AppImage's folder" : "the program's folder";
    if (!dir[0] || access(dir, W_OK) != 0) {
        why = dir[0] ? "the program's folder can't be written" : "the program's folder isn't known";
        dir[0] = 0;
    } else if (!has_setup(dir) && has_setup(xdg)) {
        why = "a setup from before 2026-12-02 is there";
        dir[0] = 0;
    }
    snprintf(buf, size, "%s", dir[0] ? dir : xdg);
    return why;
}

// (inside an AppImage: the binary in its mount, which stays mounted while this process lives - re-exec included)
bool plat_exe_path(char *buf, size_t size) {
#ifdef __ANDROID__
    // (the process is the system's app_process: the "program folder", where shipped resources are looked for
    // (rt_resource), is the data root, which the app fills from the APK's assets - runtime/paths.c)
    const char *root = getenv("LARECOMP_DATA_ROOT");
    return root && (size_t)snprintf(buf, size, "%s/nova", root) < size;
#endif
    ssize_t n = readlink("/proc/self/exe", buf, size - 1);
    if (n <= 0) return false;
    buf[n] = 0;
    return true;
}

// Our own command line, from /proc/self/cmdline (NUL-separated).
static char **self_argv(void) {
    static char buf[32768];
    static char *argv[256];
    int fd = open("/proc/self/cmdline", O_RDONLY);
    if (fd < 0) return NULL;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return NULL;
    buf[n] = 0;
    int k = 0;
    for (char *p = buf; p < buf + n && k < 255; p += strlen(p) + 1) argv[k++] = p;
    argv[k] = NULL;
    return argv;
}

void plat_exec(char *const argv[]) {
#ifdef __ANDROID__
    (void)argv;  // (an app's process is forked from the zygote: there is no command line to start again)
    return;
#endif
    log_before_exec(argv ? "an update was installed" : "the same program");  // (the session log goes on there)
    if (argv) { execv(argv[0], argv); return; }
    char path[4096];
    char **av = self_argv();
    if (av && plat_exe_path(path, sizeof path)) execv(path, av);
}

// ---- diagnostics

const char *rt_host_fn_name(uint64_t pc, uint64_t *offset);  // runtime/dispatch.c

// Static runtime functions come out as the nearest guest function (plat_symbol knows exported ones only: the Makefile
// links with -rdynamic), so backtrace lines also give the offset in the executable (addr2line -fe nova <offset>).
#ifdef __ANDROID__
typedef struct { void **bt; int n, max; } UnwindState;
static _Unwind_Reason_Code unwind_one(struct _Unwind_Context *ctx, void *arg) {
    UnwindState *s = arg;
    uintptr_t pc = _Unwind_GetIP(ctx);
    if (pc && s->n < s->max) s->bt[s->n++] = (void *)pc;
    return s->n < s->max ? _URC_NO_REASON : _URC_END_OF_STACK;
}
static int backtrace(void **bt, int max) {
    UnwindState s = {bt, 0, max};
    _Unwind_Backtrace(unwind_one, &s);
    return s.n;
}
#endif

// A loaded module's GNU build ID (its PT_NOTE), as hex: what debuginfod servers look symbols up by, so a crash in a
// driver can be named from the log alone.
typedef struct { uintptr_t base; char id[48]; } BuildIdQuery;
static int build_id_cb(struct dl_phdr_info *info, size_t size, void *arg) {
    (void)size;
    BuildIdQuery *q = arg;
    if ((uintptr_t)info->dlpi_addr != q->base) return 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_NOTE) continue;
        const uint8_t *p = (const uint8_t *)(uintptr_t)(info->dlpi_addr + ph->p_vaddr), *end = p + ph->p_memsz;
        while (p + sizeof(ElfW(Nhdr)) <= end) {
            const ElfW(Nhdr) *nh = (const void *)p;
            const uint8_t *name = p + sizeof *nh, *desc = name + ((nh->n_namesz + 3) & ~3u);
            if (desc + nh->n_descsz > end) break;
            if (nh->n_type == NT_GNU_BUILD_ID && nh->n_namesz == 4 && !memcmp(name, "GNU", 4)) {
                for (uint32_t k = 0; k < nh->n_descsz && k < 23; k++) snprintf(q->id + 2 * k, 3, "%02x", desc[k]);
                return 1;
            }
            p = desc + ((nh->n_descsz + 3) & ~3u);
        }
    }
    return 1;
}

static uint64_t g_crash_pc;  // (the faulting instruction, set by crash_handler: its bytes go in the report)

void plat_print_backtrace(void) {
    void *bt[64];
    int n = backtrace(bt, 64);
    Dl_info self = {0};
    dladdr((void *)plat_print_backtrace, &self);
    uintptr_t mods[16];
    int nmods = 0;
    for (int i = 0; i < n; i++) {
        uint64_t pc = (uint64_t)(uintptr_t)bt[i], off = 0;
        Dl_info di = {0};
        if (!dladdr(bt[i], &di)) di.dli_fname = NULL;
        bool ours = di.dli_fbase && di.dli_fbase == self.dli_fbase;
        const char *s = plat_symbol(pc, &off);
        if (!s && ours) s = rt_host_fn_name(pc, &off);
        const char *mod = di.dli_fname ? (strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname) : "?";
        uint64_t moff = pc - (uint64_t)(uintptr_t)di.dli_fbase;
        if (s && ours) fprintf(stderr, "  #%-2d %016llx %s+%llx (" PROJECT_EXE "+%llx)\n", i, (unsigned long long)pc, s,
                               (unsigned long long)off, (unsigned long long)moff);
        else if (s) fprintf(stderr, "  #%-2d %016llx %s+%llx (%s)\n", i, (unsigned long long)pc, s, (unsigned long long)off, mod);
        else fprintf(stderr, "  #%-2d %016llx %s+%llx\n", i, (unsigned long long)pc, mod, (unsigned long long)moff);
        uintptr_t base = (uintptr_t)di.dli_fbase;
        bool known = !base || ours;
        for (int k = 0; k < nmods && !known; k++) known = mods[k] == base;
        if (!known && nmods < 16) mods[nmods++] = base;
    }
    for (int k = 0; k < nmods; k++) {  // (each other library in the trace: its build ID, for debuginfod)
        Dl_info di = {0};
        BuildIdQuery q = {mods[k], ""};
        dl_iterate_phdr(build_id_cb, &q);
        if (dladdr((void *)mods[k], &di) && di.dli_fname)
            fprintf(stderr, "  module %s: build id %s\n", di.dli_fname, q.id[0] ? q.id : "?");
    }
    Dl_info ci = {0};
    if (g_crash_pc && dladdr((void *)(uintptr_t)g_crash_pc, &ci) && ci.dli_fbase) {
        // the faulting instruction's bytes (16 before, 16 from it, within its page - mapped, as it ran): the
        // instruction and the field it read, even without that build of the module
        uint64_t lo = g_crash_pc - 16, hi = g_crash_pc + 16, pg = g_crash_pc & ~(uint64_t)0xfff;
        if (lo < pg) lo = pg;
        if (hi > pg + 0x1000) hi = pg + 0x1000;
        const char *m = strrchr(ci.dli_fname ? ci.dli_fname : "?", '/');
        fprintf(stderr, "  code at the crash (%s+%llx):", m ? m + 1 : ci.dli_fname ? ci.dli_fname : "?",
                (unsigned long long)(g_crash_pc - (uint64_t)(uintptr_t)ci.dli_fbase));
        for (uint64_t a = lo; a < hi; a++)
            fprintf(stderr, a == g_crash_pc ? " [%02x" : a == g_crash_pc + 1 ? "] %02x" : " %02x", *(const uint8_t *)(uintptr_t)a);
        fprintf(stderr, "\n");
    }
}

static void crash_handler(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = ctx;
    static volatile int depth;
    if (sig == SIGABRT && depth++ > 0) { signal(SIGABRT, SIG_DFL); abort(); }  // (nested: just die)
    uint64_t fa = (uint64_t)(uintptr_t)si->si_addr;
#if defined(__aarch64__)
    uint64_t pc = uc->uc_mcontext.pc, lr = uc->uc_mcontext.regs[30];
#else
    // x86-64 has no link register: report the return address on top of the stack (valid at function entry)
    uint64_t pc = (uint64_t)uc->uc_mcontext.gregs[REG_RIP], sp = (uint64_t)uc->uc_mcontext.gregs[REG_RSP], lr = 0;
    if (sig != SIGSEGV || (fa & ~0xFFFull) != (sp & ~0xFFFull)) lr = *(uint64_t *)(uintptr_t)sp;
#endif
    if (rt_fault_watch(fa, pc)) return;
    g_crash_pc = pc;
    char what[32];
    snprintf(what, sizeof what, "signal %d", sig);
    rt_fault_report(what, fa, pc, lr);
}

void plat_crash_handler_install(void) {
    stack_t ss = {.ss_sp = malloc(1 << 20), .ss_size = 1 << 20};
    sigaltstack(&ss, NULL);
    struct sigaction sa = {0};
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}
