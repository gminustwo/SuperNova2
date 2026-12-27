// A small Horizon kernel: handles, threads, synchronization, memory, and the SVC dispatcher.
#ifdef __linux__
#define _GNU_SOURCE  // (REG_RIP)
#endif
#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "hle.h"
#include "hle/game.h"
#include "kernel.h"
#ifdef _WIN32
#include "platform/windows_threads.h"
#elif defined(__APPLE__)
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif

// ------------------------------------------------------------------ results
#undef R_OK
#define R_OK 0
#define R_TIMEOUT 0xEA01
#define R_CANCELED 0xEC01
#define R_INVALID_HANDLE 0xE401
#define R_INVALID_STATE 0xFA01
#define R_INVALID_ADDRESS 0xCC01
#define R_NOT_FOUND 0xF201
#define R_INVALID_ENUM 0xF001
#define R_OUT_OF_RESOURCE 0xD001

#define PSEUDO_THREAD 0xFFFF8000u
#define PSEUDO_PROCESS 0xFFFF8001u
#define WAITERS_BIT 0x40000000u

pthread_mutex_t g_klock = PTHREAD_MUTEX_INITIALIZER;
static __thread KThread *t_cur;

// ------------------------------------------------------------------ handle table
#define MAX_HANDLES 4096
static KObject *handles[MAX_HANDLES];

static uint32_t handle_alloc(KObject *o) {
    for (int i = 1; i < MAX_HANDLES; i++) {
        if (!handles[i]) {
            handles[i] = o;
            o->refs++;
            return 0x100 + i;
        }
    }
    FATAL("out of handles\n");
}

KObject *handle_get(uint32_t h) {
    if (h == PSEUDO_THREAD) return &t_cur->obj;
    if (h < 0x101 || h >= 0x100 + MAX_HANDLES) return NULL;
    return handles[h - 0x100];
}

uint32_t kernel_new_handle(KObject *o) {
    pthread_mutex_lock(&g_klock);
    uint32_t h = handle_alloc(o);
    pthread_mutex_unlock(&g_klock);
    return h;
}

static void handle_close(uint32_t h) {
    KObject *o = handle_get(h);
    if (!o || h == PSEUDO_THREAD) return;
    handles[h - 0x100] = NULL;
    o->refs--;
}

// Threads blocked in WaitSynchronization; object signals wake only these (caller holds g_klock).
static KThread *g_syncwaiters;

static void wake(KThread *t) { pthread_cond_signal(&t->cond); }

void kernel_signal(KObject *o) {
    // caller holds g_klock
    o->signaled = true;
    for (KThread *t = g_syncwaiters; t; t = t->snext) wake(t);
}

// ------------------------------------------------------------------ time

#define TOP_PRIO 28

// A thread at the top priority that waits by reading the time over and over (Galaxy 2's sound thread 14e, for one on another
// core) gets a moment's sleep each time once that has gone on for 4 ms (the usual ones end by 3.2). It keeps its core, as on the
// console, but not one of the PC's processors, which the thread it waits for may need: with 4 of them such a wait took up to
// 243 ms. Not the others: 125 waits so for a moment many times a frame, and slept Galaxy 1 from 144 pictures a second to 50.
// LARECOMP_TICK_SPIN=1 (test): never, as before.
static void tick_spin(uint64_t now) {
    static __thread uint64_t first, last;
    static __thread uint32_t calls;
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_TICK_SPIN") != NULL;
    if (off || !t_cur || __atomic_load_n(&t_cur->prio, __ATOMIC_RELAXED) != TOP_PRIO) return;
    if (now - last > 20000 || calls != t_cur->host_calls) first = now, calls = t_cur->host_calls;  // (did something else)
    last = now;
    if (now - first < 4000000) return;
    plat_sleep_guest(200000);
    last = plat_now_ns();
}

uint64_t rt_ticks(void) {
    // 19.2 MHz system tick
    uint64_t ns = plat_now_ns();
    static double scale = -1;
    if (scale < 0) scale = getenv("LARECOMP_TICK_SCALE") ? atof(getenv("LARECOMP_TICK_SCALE")) : 1.0;
    if (scale != 1.0) ns = (uint64_t)(ns * scale);
    tick_spin(ns);
    return (uint64_t)((__uint128_t)ns * 192 / 10000);
}

static void deadline(struct timespec *ts, int64_t timeout_ns) {
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += timeout_ns / 1000000000;
    ts->tv_nsec += timeout_ns % 1000000000;
    if (ts->tv_nsec >= 1000000000) { ts->tv_sec++; ts->tv_nsec -= 1000000000; }
}

// Sleep on the current thread's condition. Returns false on timeout. Caller holds g_klock.
static pthread_cond_t g_nothread_cond = PTHREAD_COND_INITIALIZER;
// Time this thread spent blocked in the kernel (waits, sleeps): idle, not work (the log's [perf] lines).
__thread uint64_t g_blocked_ns;

// ------------------------------------------------------------------ the console's cores
// The game puts nearly all of its threads on one core of the Switch, where only the most urgent one runs, and counts on it:
// it keeps others out of something (the Wii's OSDisableInterrupts and OSDisableScheduler) by taking the top priority while
// at it, with no lock, and what loads a galaxy is more urgent than the main thread, which stands still meanwhile. With all
// of them running at once, one changed what another was in the middle of: crashes now and then, most where a galaxy loads.
// So a core has one thread in the game's code at a time, the most urgent that's ready. One that's less urgent than another
// that waits gives way at its next system call or indirect call (kernel_give_way), and where none comes soon it's stopped
// where it is (core_park: the game waits for some things in a loop that only looks at memory). One that sleeps lets go of the
// core, and so does one that's in the runtime's code for long (a shader being built), once another wants it.
// (test) LARECOMP_ONE_CORE=0: all at once, as before; 2: core 1 too (one_core); 3: the background threads too (needs_core); LARECOMP_CORE_PAUSE=<microseconds>: a pause in each stretch at the top
// priority, counting how often another thread of the core is in the game's code meanwhile; LARECOMP_CORE_JITTER=<microseconds>
// [:<frame>] (Windows): now and then one of the game's threads stands still for up to that long wherever it is, as on a busy
// PC, from that frame on;
// LARECOMP_THREAD_LOG=1
enum { CORE_NONE, CORE_GAME, CORE_HOST };  // KThread.core_state: without its core; has it, in the game's code or in ours
static KThread *g_threads;  // every thread of this boot (g_klock; only ever added to, at its front)
typedef struct {
    pthread_mutex_t lock;  // (taken last: with g_klock held or not)
    KThread *has;          // who has it
    KThread *wait;         // who wants it, in the order they came
    atomic_int waiting;    // how many
} Core;
static Core g_cores[4] = {{PTHREAD_MUTEX_INITIALIZER}, {PTHREAD_MUTEX_INITIALIZER}, {PTHREAD_MUTEX_INITIALIZER}, {PTHREAD_MUTEX_INITIALIZER}};
static Core *core_of(const KThread *t) { return &g_cores[t->core]; }
// As Horizon does, one that has a mutex is as urgent as the most urgent thread that waits for it (lend; lower is more
// urgent): without it, the texture decoder kept the core from the less urgent file thread the picture waited for
#define NOT_LENT 64
static int urgency(const KThread *t) {
    const int lent = atomic_load(&t->lent), own = __atomic_load_n(&t->prio, __ATOMIC_SEQ_CST);
    return lent < own ? lent : own;
}

// Core 1 only has the two graphics threads, which never keep each other out of anything so (none of 500,000 stretches at the
// top priority was there, 2026-12-27); they go on side by side, or a busy PC can't keep up at 60 and more frames
static bool one_core(int core) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_ONE_CORE"); on = e ? atoi(e) : 1; }
    return on > 1 || (on && core != 1);
}
// The least urgent threads (58 and 59: the new textures' file reader and decoder) are the console version's own, with real
// locks; the Wii game's have 28 to 46. They go on beside the others, and need the core only at the top priority like anyone:
// made to give way 20 times a frame while they decoded, they had Galaxy 2's file select at 10 to 40 fps on a busy PC
#define BACKGROUND_PRIO 50
static bool needs_core(const KThread *t) {
    static int all = -1;
    if (all < 0) all = getenv("LARECOMP_ONE_CORE") && atoi(getenv("LARECOMP_ONE_CORE")) > 2;  // (test: 3)
    return one_core(t->core) && (all || __atomic_load_n(&t->prio, __ATOMIC_SEQ_CST) < BACKGROUND_PRIO);
}
static bool thread_log(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_THREAD_LOG") != NULL;
    return on;
}

// Sleeping until the core comes, or for ns to look again (Windows' timed waits on a condition can take 15 ms more)
#ifdef _WIN32
static void core_wait_init(KThread *t) { t->core_event = CreateEventW(NULL, FALSE, FALSE, NULL); }
static void core_wake(KThread *t) { SetEvent(t->core_event); }
static void core_doze(KThread *t, uint64_t ns) {  // (with the core's lock let go meanwhile)
    static __thread HANDLE timer;
    if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
    pthread_mutex_unlock(&core_of(t)->lock);
    LARGE_INTEGER due = {.QuadPart = -(LONGLONG)(ns / 100)};
    SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
    WaitForMultipleObjects(2, (HANDLE[]){t->core_event, timer}, FALSE, 100);
    pthread_mutex_lock(&core_of(t)->lock);
}
#else
static void core_wait_init(KThread *t) { pthread_cond_init(&t->core_cond, NULL); }
static void core_wake(KThread *t) { pthread_cond_signal(&t->core_cond); }
static void core_doze(KThread *t, uint64_t ns) {
    struct timespec ts;
    deadline(&ts, (int64_t)ns);
    pthread_cond_timedwait(&t->core_cond, &core_of(t)->lock, &ts);
}
#endif

// ---- with the core's lock held
static KThread *core_next(const Core *k) {  // the most urgent who wants it, first come first
    KThread *best = NULL;
    for (KThread *w = k->wait; w; w = w->cnext)
        if (!best || urgency(w) < urgency(best)) best = w;
    return best;
}
static void core_list(Core *k, KThread *t, bool first) {  // first: ahead of others as urgent (it was made to give way)
    KThread **p = &k->wait;
    while (!first && *p) p = &(*p)->cnext;
    t->cnext = *p, *p = t;
    k->waiting++;
}
static void core_unlist(Core *k, KThread *t) {
    for (KThread **p = &k->wait; *p; p = &(*p)->cnext)
        if (*p == t) { *p = t->cnext, k->waiting--; return; }
}
static void core_give(Core *k, KThread *t) {
    core_unlist(k, t);
    k->has = t;
    t->core_since = plat_now_ns();
    atomic_store(&t->give_way, 0);
    atomic_store(&t->core_state, CORE_GAME);
#ifdef _WIN32
    if (t->parked) t->parked = false, ResumeThread((HANDLE)t->host);
    else
#endif
    core_wake(t);
    KThread *n = core_next(k);
    if (n && !n->parked) core_wake(n);  // (the first in line now: it's the one that looks again)
}
static void core_free(Core *k, KThread *t) {  // (its state is CORE_NONE already)
    if (k->has != t) return;
    t->core_ns += plat_now_ns() - t->core_since;
    k->has = NULL;
    KThread *n = core_next(k);
    if (n) core_give(k, n);
}
static void core_ask(Core *k) {  // whoever has it is asked to give way to a more urgent one
    KThread *n = core_next(k);
    if (n && !k->has) core_give(k, n);
    else if (n && urgency(n) < urgency(k->has)) atomic_store(&k->has->give_way, 1);
}

// o, whom a more urgent thread waits for, stopped in the middle of the game's code: only there, where it holds none of our
// locks, and not in what one of our functions called or in the SDK's spin locks (preemption is off: its TLS + 0x100)
bool rt_in_game_code(uint64_t pc);  // (dispatch.c)
static bool core_no_preempt(const KThread *t) { return *(const volatile uint16_t *)(uintptr_t)(t->tlr + 0x100) != 0; }
static bool core_can_park(const KThread *o, uint64_t pc) {
    return atomic_load(&o->core_state) == CORE_GAME && !o->nested && rt_in_game_code(pc) && !core_no_preempt(o);
}
#ifdef _WIN32
static void core_park(Core *k, KThread *o, const KThread *by) {
    if (!o->host || atomic_load(&o->core_state) != CORE_GAME || SuspendThread((HANDLE)o->host) == (DWORD)-1) return;
    CONTEXT cx;
    cx.ContextFlags = CONTEXT_CONTROL;
    if (GetThreadContext((HANDLE)o->host, &cx) && core_can_park(o, cx.Rip) && urgency(by) < urgency(o)) {  // (asked for, it has stopped)
        atomic_store(&o->core_state, CORE_NONE);
        o->parked = true;
        core_list(k, o, true);  // (core_give lets it go on)
        core_free(k, o);
    } else ResumeThread((HANDLE)o->host);
}
#else
#define PARK_SIGNAL SIGURG  // (ignored by default: one that comes too late does nothing)
static void park_signal(int sig, siginfo_t *si, void *uc_) {
    (void)sig, (void)si;
    const ucontext_t *uc = uc_;
#if defined(__APPLE__) && defined(__aarch64__)
    const uint64_t pc = uc->uc_mcontext->__ss.__pc;
#elif defined(__APPLE__)
    const uint64_t pc = uc->uc_mcontext->__ss.__rip;
#elif defined(__aarch64__)
    const uint64_t pc = uc->uc_mcontext.pc;
#else
    const uint64_t pc = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
#endif
    const int e = errno;
    if (t_cur && core_can_park(t_cur, pc)) kernel_give_way();  // (it holds no lock there: as good as a call the game made)
    errno = e;
}
static void core_park(Core *k, KThread *o, const KThread *by) {
    (void)k, (void)by;
    if (atomic_load(&o->core_state) == CORE_GAME && o->started && !o->finished) pthread_kill(o->host, PARK_SIGNAL);
}
#endif

// (LARECOMP_THREAD_LOG) The calls of ours a core was lent out of: those that sleep should say so (kernel_asleep)
static void core_lent(const KThread *o, uint64_t ns) {
    static struct { const char *what; uint32_t n; uint64_t ns; } by[64];
    static _Atomic uint32_t total;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    if (!thread_log()) return;
    const char *what = o->host_call ? o->host_call : "a system call";
    pthread_mutex_lock(&lock);
    for (int i = 0; i < 64; i++)
        if (!by[i].what || by[i].what == what) { by[i].what = what, by[i].n++, by[i].ns += ns; break; }
    if (++total % 500 == 0)
        for (int i = 0; i < 64 && by[i].what; i++) LOG("[core] lent %u times out of %s\n", by[i].n, by[i].what);
    pthread_mutex_unlock(&lock);
}

// (LARECOMP_THREAD_LOG) What a thread did with its core: the time in each call of ours it kept it for, the waits to get it
// back after one, and those for the core
typedef struct { const char *what; uint32_t n; uint64_t ns; } CoreUse;
static struct { const KThread *t; CoreUse use[48]; } g_use[48];
static void core_use(const KThread *t, const char *what, uint64_t ns) {
    for (int i = 0; i < 48; i++) {
        if (!g_use[i].t) g_use[i].t = t;  // (tests only: two at once may lose a line)
        if (g_use[i].t != t) continue;
        for (int k = 0; k < 48; k++) {
            CoreUse *u = &g_use[i].use[k];
            if (!u->what) u->what = what;
            if (u->what == what) { u->n++, u->ns += ns; return; }
        }
        return;
    }
}
static void core_uses(void) {
    for (int i = 0; i < 48 && g_use[i].t; i++) {
        char line[600];
        size_t o = 0;
        for (int pick = 0; pick < 7; pick++) {
            CoreUse *best = NULL;
            for (int k = 0; k < 48 && g_use[i].use[k].what; k++)
                if (!best || g_use[i].use[k].ns > best->ns) best = &g_use[i].use[k];
            if (!best || best->ns < 20000000) break;
            o += (size_t)snprintf(line + o, sizeof line - o, " %s %u x %.1f us = %.0f ms;", best->what, best->n, (double)best->ns / best->n / 1e3, (double)best->ns / 1e6);
            best->ns = 0;
            if (o > sizeof line - 120) break;
        }
        if (o) LOG("[core] use %d:%x (%d)%s\n", g_use[i].t->core, g_use[i].t->handle, g_use[i].t->prio, line);
        memset(g_use[i].use, 0, sizeof g_use[i].use);
    }
}

// (not sched_yield: on a busy PC that lets another program's thread have the processor for a whole time slice)
static void core_pause(void) {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ volatile("yield");
#endif
}

// ---- the current thread's ways to and from its core
static const char *thread_name(const KThread *t);
static void core_take(KThread *t, bool first) {  // to the game's code
    if (atomic_load(&t->core_state) == CORE_GAME) return;  // (it has been given it)
    if (!needs_core(t)) { atomic_store(&t->core_state, CORE_GAME); return; }
    Core *k = core_of(t);
    const uint64_t t0 = plat_now_ns();
    uint64_t now = t0;
    pthread_mutex_lock(&k->lock);
    if (atomic_load(&t->core_state) != CORE_GAME) core_list(k, t, first), core_ask(k);
    pthread_mutex_unlock(&k->lock);
    while (atomic_load(&t->core_state) != CORE_GAME && (now = plat_now_ns()) - t0 < 20000) core_pause();  // (most waits end by then)
    if (atomic_load(&t->core_state) == CORE_GAME) { g_blocked_ns += now - t0; return; }

    const KThread *in_ours = NULL;  // who was in a call of ours at the last look, in which one, and since when it's known
    uint32_t calls = 0;
    uint64_t since = 0;
    pthread_mutex_lock(&k->lock);
    while (atomic_load(&t->core_state) != CORE_GAME) {
        KThread *o = k->has;
        if (!o) { core_ask(k); continue; }
        uint64_t doze = 20000000;
        if (core_next(k) == t) {  // the first in line looks after whoever has it
            int ours = CORE_HOST;
            const bool in_host = atomic_load(&o->core_state) == CORE_HOST;
            now = plat_now_ns();
            if (!in_host) in_ours = NULL;
            else if (in_ours != o || calls != o->host_calls) in_ours = o, calls = o->host_calls, since = now;
            else if (now - since > (o->raised ? 5000000 : 150000) && atomic_compare_exchange_strong(&o->core_state, &ours, CORE_NONE)) {
                core_lent(o, now - since);  // (long in the same call of ours)
                core_free(k, o);
                continue;
            }
            if (urgency(t) < urgency(o)) {
                core_ask(k);
                core_park(k, o, t);
                if (atomic_load(&t->core_state) == CORE_GAME) break;
            }
            doze = in_host || urgency(t) < urgency(o) ? 200000 : 1000000;
        } else in_ours = NULL;
        core_doze(t, doze);
        if (plat_now_ns() - t0 > 3000000000ull && atomic_load(&t->core_state) != CORE_GAME) {  // (better than standing still)
            static int said;
            o = k->has;
            if (said++ < 10) LOG("[kernel] thread %x %.40s (prio %d) waited 3 s for core %d, which %x %.40s (prio %d) has: it goes on without\n", t->handle,
                                 thread_name(t), t->prio, t->core, o ? o->handle : 0, o ? thread_name(o) : "", o ? o->prio : 0);
            core_unlist(k, t);
            atomic_store(&t->core_state, CORE_GAME);
        }
    }
    pthread_mutex_unlock(&k->lock);
    now = plat_now_ns();
    g_blocked_ns += now - t0;
    if (thread_log()) core_use(t, first ? "(gave way)" : "(waited for the core)", now - t0);
    if (thread_log() && now - t0 > 15000000) LOG("[slow] thread %x %.40s (prio %d) waited %.0f ms for core %d\n", t->handle, thread_name(t), t->prio, (double)(now - t0) / 1e6, t->core);
}
static void core_put(KThread *t) {  // it sleeps, or ends
    if (atomic_exchange(&t->core_state, CORE_NONE) == CORE_NONE || !one_core(t->core)) return;
    Core *k = core_of(t);
    pthread_mutex_lock(&k->lock);
    core_free(k, t);
    pthread_mutex_unlock(&k->lock);
}
static void core_hand(KThread *t) {  // t goes on now: at once, if it's more urgent than the one that lets it (which waits in rt_svc)
    KThread *me = t_cur;
    if (!me || !one_core(me->core) || t->core != me->core || urgency(t) >= urgency(me)) return;
    Core *k = core_of(me);
    pthread_mutex_lock(&k->lock);
    if (k->has == me && atomic_load(&t->core_state) == CORE_NONE && atomic_exchange(&me->core_state, CORE_NONE) != CORE_NONE) {
        me->core_ns += plat_now_ns() - me->core_since;
        core_give(k, t);
    }
    pthread_mutex_unlock(&k->lock);
}
static bool core_let(KThread *t, bool as_urgent) {  // to a more urgent one (or one as urgent) that waits; false: there's none
    Core *k = core_of(t);
    pthread_mutex_lock(&k->lock);
    const KThread *n = k->has == t ? core_next(k) : NULL;
    const bool go = n && (urgency(n) < urgency(t) || (as_urgent && urgency(n) == urgency(t)));
    atomic_store(&t->give_way, 0);
    if (go) atomic_store(&t->core_state, CORE_NONE), core_free(k, t);
    pthread_mutex_unlock(&k->lock);
    return go;
}
void kernel_give_way(void) {
    KThread *t = t_cur;
    int game = CORE_GAME;
    if (!t || core_no_preempt(t) || !atomic_compare_exchange_strong(&t->core_state, &game, CORE_HOST)) return;
    if (core_let(t, false)) core_take(t, true);
    else kernel_host(false);
}
bool kernel_host(bool in) {
    KThread *t = t_cur;
    if (!t) return false;
    int was = in ? CORE_GAME : CORE_HOST;
    static __thread uint64_t t_in;
    if (thread_log()) {
        const uint64_t now = plat_now_ns();
        if (in) t_in = now;
        else if (atomic_load(&t->core_state) == CORE_HOST) core_use(t, t->host_call ? t->host_call : "a system call", now - t_in);
    }
    if (in) {
        t->host_calls++, t->host_call = NULL;
        return !atomic_compare_exchange_strong(&t->core_state, &was, CORE_HOST);
    }
    if (!atomic_compare_exchange_strong(&t->core_state, &was, CORE_GAME)) {
        if (was == CORE_GAME) return false;
        core_take(t, false);
    }
    if (atomic_load_explicit(&t->give_way, memory_order_relaxed)) kernel_give_way();
    return true;
}
// guest_call: the game's code from one of our functions (true; which may hold a lock of ours: not to be stopped there), or
// a thread's own start (false)
bool kernel_nested(bool in) {
    KThread *t = t_cur;
    if (!t || (in && atomic_load(&t->core_state) == CORE_GAME)) return false;
    if (in) t->nested++, kernel_host(false);
    else kernel_host(true), t->nested--;
    return true;
}
void kernel_asleep(void) { if (t_cur) core_put(t_cur); }

// Who had the cores since the last call: "core 0: 101 MainThread 12.0, ..." in ms (a slow frame's line in the log); out
// NULL: only counted anew
void kernel_core_loads(char *out, size_t n) {
    static uint32_t frames;
    if (thread_log() && ++frames % 1200 == 0) core_uses();
    size_t o = 0;
    if (out) out[0] = 0;
    for (int c = 0; c < 4; c++) {
        bool any = false;
        pthread_mutex_lock(&g_cores[c].lock);
        const uint64_t now = plat_now_ns();
        for (KThread *t = g_threads; t; t = t->anext) {
            if (t->core != c) continue;
            if (g_cores[c].has == t) t->core_ns += now - t->core_since, t->core_since = now;
            if (out && t->core_ns >= 500000 && o < n) {
                if (!any) o += (size_t)snprintf(out + o, n - o, "%score %d:", o ? "; " : "", c);
                if (o < n) o += (size_t)snprintf(out + o, n - o, "%s %x %.24s %.1f", any ? "," : "", t->handle, thread_name(t), (double)t->core_ns / 1e6);
                any = true;
            }
            t->core_ns = 0;
        }
        pthread_mutex_unlock(&g_cores[c].lock);
    }
}

#ifdef _WIN32
static void *core_jitter(void *arg) {
    const uint32_t most = (uint32_t)(uintptr_t)arg;
    uint64_t stops = 0, raised = 0;
    extern uint64_t renderer_present_count(void);
    const char *from = strchr(getenv("LARECOMP_CORE_JITTER"), ':');
    while (from && renderer_present_count() < strtoull(from + 1, NULL, 10)) plat_sleep_until_ns(plat_now_ns() + 5000000);
    for (;;) {
        KThread *in[64];
        uint32_t n = 0;
        for (KThread *t = g_threads; t && n < 64; t = t->anext)
            if (t->started && !t->finished && t->host && atomic_load(&t->core_state) == CORE_GAME) in[n++] = t;
        KThread *t = n ? in[arc4random() % n] : NULL;
        if (t && SuspendThread((HANDLE)t->host) != (DWORD)-1) {
            stops++, raised += t->raised;
            plat_sleep_until_ns(plat_now_ns() + arc4random() % most * 1000ull);
            ResumeThread((HANDLE)t->host);
            if (stops % 1000 == 0) LOG("[core] a thread stood still %llu times, %llu of them at the top priority\n", (unsigned long long)stops, (unsigned long long)raised);
        }
        plat_sleep_until_ns(plat_now_ns() + arc4random() % 400000);
    }
    return NULL;
}
#endif
static void core_test(const KThread *t) {
    static int64_t pause = -1;
    if (pause < 0) { const char *e = getenv("LARECOMP_CORE_PAUSE"); pause = e ? atoll(e) * 1000 : 0; }
    if (thread_log()) {  // two at once in what each keeps others out of: the bug itself
        static _Atomic uint64_t n, both, on[4];
        n++, on[t->core]++;
        for (KThread *o = g_threads; o; o = o->anext)
            if (o != t && o->core == t->core && o->raised && atomic_load(&o->core_state) == CORE_GAME && ++both <= 2000 && (both <= 5 || both % 100 == 0))
                LOG("[core] %x %.40s is at the top priority and so is %x %.40s: %llu times in %llu\n", t->handle, thread_name(t), o->handle, thread_name(o),
                    (unsigned long long)both, (unsigned long long)n);
        if (n % 100000 == 0) LOG("[core] %llu stretches at the top priority (%llu, %llu, %llu, %llu on each core), %llu with another\n", (unsigned long long)n,
                                 (unsigned long long)on[0], (unsigned long long)on[1], (unsigned long long)on[2], (unsigned long long)on[3], (unsigned long long)both);
    }
    if (!pause) return;
    bool shared = false;
    for (uint64_t end = plat_now_ns() + (uint64_t)pause; plat_now_ns() < end;)
        for (KThread *o = g_threads; o; o = o->anext) shared |= o != t && o->core == t->core && atomic_load(&o->core_state) == CORE_GAME;
    static _Atomic uint64_t taken, with_others;
    const uint64_t n = ++taken, s = shared ? ++with_others : with_others;
    if (n % 2000 == 0) LOG("[core] %llu stretches at the top priority, another thread of the core in the game's code during %llu\n", (unsigned long long)n, (unsigned long long)s);
}
static void set_prio(KThread *t, int prio) {
    const int was = t->prio;
    if (thread_log() && prio != TOP_PRIO && was != TOP_PRIO && prio != was)
        LOG("[kernel] thread %x: prio %d -> %d (by %x)\n", t->handle, was, prio, t_cur ? t_cur->handle : 0);
    if (t == t_cur) t->raised = prio == TOP_PRIO && (t->raised || was > TOP_PRIO);
    if (t == t_cur && (was < BACKGROUND_PRIO) != (prio < BACKGROUND_PRIO)) core_put(t);  // (with or without it from here on: core_take, back in the game's code)
    __atomic_store_n(&t->prio, prio, __ATOMIC_SEQ_CST);
    if (one_core(t->core) && (t != t_cur || prio > was) && atomic_load(&core_of(t)->waiting)) {  // (its own core's: given way to in rt_svc)
        Core *k = core_of(t);
        pthread_mutex_lock(&k->lock);
        core_ask(k);
        pthread_mutex_unlock(&k->lock);
    }
    if (t == t_cur && prio == TOP_PRIO && was > TOP_PRIO) {
        const bool ours = kernel_host(false);  // (as if in the game's code)
        core_test(t);
        if (ours) kernel_host(true);
    }
}
static void set_core(KThread *t, int core) {
    if (t->core == core) return;
    if (t == t_cur) core_put(t);  // (takes the new one in rt_svc)
    else if (t->started) { LOG("[kernel] thread %x (prio %d) stays on core %d, asked for %d\n", t->handle, t->prio, t->core, core); return; }
    LOG("[kernel] thread %x (prio %d) goes to core %d\n", t->handle, t->prio, core);
    t->core = core;
}

static bool kwait(int64_t timeout_ns, const struct timespec *ts) {
    pthread_cond_t *cv = t_cur ? &t_cur->cond : &g_nothread_cond;
    uint64_t t0 = plat_now_ns();
    if (t_cur) core_put(t_cur);  // (one again for the game in rt_svc)
    bool r = true;
    if (timeout_ns < 0) pthread_cond_wait(cv, &g_klock);
    else r = pthread_cond_timedwait(cv, &g_klock, ts) == 0;
    g_blocked_ns += plat_now_ns() - t0;
    return r;
}

// ------------------------------------------------------------------ memory map
typedef struct { uint64_t addr, size; uint32_t type, perm; } Region;
static Region regions[1024];
static int nregions;
static uint64_t heap_size;
static uint64_t tls_next = TLS_BASE;
// The main.npdm's system resource size (META +0x14): kernel memory of the process's own for its page tables. Not
// zero turns on the SDK's virtual address memory (nn::os VammManager: address regions in the alias region, their
// pages mapped as used with MapPhysicalMemory). Set by runtime/main.c.
uint64_t g_system_resource_size;

// Physical memory mapped into the alias region (MapPhysicalMemory / UnmapPhysicalMemory: the SDK's virtual address
// memory), page by page as Horizon does it: a page mapped already keeps its contents, one mapped anew reads zero, and
// pages are mapped or unmapped in any runs (the SDK frees parts of what it mapped in one go). A bit per 4 KB page.
// Unmapped pages stay committed on the host, zeroed when mapped again: the footprint is the most the game had mapped
// at once (phys_peak). QueryMemory reports mapped runs as Normal memory, the rest as free.
#define PHYS_PAGES (ALIAS_SIZE >> 12)
static uint64_t *phys_bits;              // PHYS_PAGES bits (g_klock)
static uint64_t phys_pages, phys_peak;   // mapped now / at most
static uint64_t phys_top;                // the end of the highest page ever mapped (a heap offset: kernel_heap_size)
static bool phys_page(uint64_t i) { return phys_bits && (phys_bits[i >> 6] >> (i & 63)) & 1; }

static uint32_t phys_map(uint64_t addr, uint64_t size, bool map) {
    static int logn = -1;  // LARECOMP_LOG_PHYS=<n>: the first n calls logged
    if (logn < 0) logn = getenv("LARECOMP_LOG_PHYS") ? atoi(getenv("LARECOMP_LOG_PHYS")) : 0;
    if (logn > 0 && logn--) LOG("[kernel] %sMapPhysicalMemory %llx+%llx\n", map ? "" : "Un", (unsigned long long)addr,
                                (unsigned long long)size);
    if ((addr | size) & 0xFFF || !size || addr < ALIAS_BASE || addr - ALIAS_BASE + size > ALIAS_SIZE) {
        LOG("[kernel] %sMapPhysicalMemory %llx+%llx outside the alias region\n", map ? "" : "Un", (unsigned long long)addr,
            (unsigned long long)size);
        return 0xDC01;  // (invalid memory range)
    }
    pthread_mutex_lock(&g_klock);
    if (!phys_bits) phys_bits = calloc(PHYS_PAGES / 64, 8);
    uint64_t first = (addr - ALIAS_BASE) >> 12, n = size >> 12, changed = 0;
    for (uint64_t i = first; i < first + n;) {  // (runs of pages to change, each done at once)
        uint64_t j = i;
        while (j < first + n && phys_page(j) != map) j++;
        if (j > i) {  // [i, j): already as wanted
            i = j;
            continue;
        }
        while (j < first + n && phys_page(j) == !map) phys_bits[j >> 6] ^= 1ull << (j & 63), j++;
        if (map) {
            void *p = (void *)(uintptr_t)(ALIAS_BASE + (i << 12));
            plat_commit((uint64_t)(uintptr_t)p, (j - i) << 12);
            memset(p, 0, (j - i) << 12);
            uint64_t top = ALIAS_BASE + (j << 12) - HEAP_BASE;
            if (top > phys_top) phys_top = top;
        }
        changed += j - i;
        i = j;
    }
    phys_pages = map ? phys_pages + changed : phys_pages - changed;
    if (phys_pages > phys_peak) {
        phys_peak = phys_pages;
        static uint64_t said;  // (the log: each 256 MB more at most)
        if (phys_peak >= said + (256ull << 20 >> 12)) {
            said = phys_peak;
            LOG("[kernel] physical memory mapped: %llu MB (alias region up to +%llu MB)\n",
                (unsigned long long)(phys_peak >> 8), (unsigned long long)((phys_top - (ALIAS_BASE - HEAP_BASE)) >> 20));
        }
    }
    pthread_mutex_unlock(&g_klock);
    return 0;
}

// The mapped / unmapped run of the alias region holding addr, as far as [lo, hi)
static void phys_run(uint64_t addr, uint64_t lo, uint64_t hi, uint64_t *start, uint64_t *end, bool *mapped) {
    uint64_t p = (addr - ALIAS_BASE) >> 12, a = (lo - ALIAS_BASE) >> 12, b = (hi - ALIAS_BASE) >> 12, s = p, e = p + 1;
    bool m = phys_page(p);
    while (s > a && phys_page(s - 1) == m) s--;
    while (e < b && phys_page(e) == m) e++;
    *start = ALIAS_BASE + (s << 12), *end = ALIAS_BASE + (e << 12), *mapped = m;
}

// (crash reports) -1: addr isn't in the alias region; else whether physical memory is mapped at it
int kernel_phys_state(uint64_t addr) {
    if (addr < ALIAS_BASE || addr - ALIAS_BASE >= ALIAS_SIZE) return -1;
    return phys_page((addr - ALIAS_BASE) >> 12);
}

// Bytes from HEAP_BASE in use: SetHeapSize's heap, or up to the highest physical memory mapped above it
uint64_t kernel_heap_size(void) { return phys_top > heap_size ? phys_top : heap_size; }
// Writable guest data regions (heap, mapped/physical memory, module .data): for debug/runtime memory scans.
int kernel_data_regions(uint64_t *addr, uint64_t *size, int max) {
    int n = 0;
    for (int i = 0; i < nregions && n < max; i++)
        if ((regions[i].perm & 2) && regions[i].type != 0xB && regions[i].type != 0xC) {
            addr[n] = regions[i].addr; size[n] = regions[i].size; n++;
        }
    return n;
}

static void region_add(uint64_t addr, uint64_t size, uint32_t type, uint32_t perm) {
    if (nregions == 1024) FATAL("too many regions\n");
    plat_commit(addr, size);  // back it before the OS writes there (Windows: file reads into the heap)
    int i = nregions++;
    while (i > 0 && regions[i - 1].addr > addr) { regions[i] = regions[i - 1]; i--; }
    regions[i] = (Region){addr, size, type, perm};
}

static void region_remove(uint64_t addr) {
    for (int i = 0; i < nregions; i++) {
        if (regions[i].addr == addr) {
            memmove(&regions[i], &regions[i + 1], (nregions - i - 1) * sizeof(Region));
            nregions--;
            return;
        }
    }
}

static void query_memory(uint64_t addr, uint64_t out) {
    uint64_t prev_end = 0;
    uint64_t info[5] = {0};  // addr, size, type|attr<<32, perm|ipc<<32, device|pad<<32
    for (int i = 0; i < nregions; i++) {
        Region *r = &regions[i];
        if (addr >= r->addr && addr < r->addr + r->size) {
            info[0] = r->addr;
            info[1] = r->size;
            info[2] = r->type;
            info[3] = r->perm;
            memcpy((void *)out, info, 0x28);
            return;
        }
        if (addr < r->addr) {
            info[0] = prev_end;
            info[1] = r->addr - prev_end;
            break;
        }
        prev_end = r->addr + r->size;
    }
    if (!info[1]) info[0] = prev_end, info[1] = (1ull << 39) - prev_end;
    // (a gap between the regions: the alias region's physical memory splits it into mapped and free runs)
    uint64_t lo = info[0] > ALIAS_BASE ? info[0] : ALIAS_BASE, hi = info[0] + info[1] < ALIAS_BASE + ALIAS_SIZE ?
                  info[0] + info[1] : ALIAS_BASE + ALIAS_SIZE;
    if (addr >= lo && addr < hi) {
        uint64_t s, e;
        bool mapped;
        pthread_mutex_lock(&g_klock);
        phys_run(addr, lo, hi, &s, &e, &mapped);
        pthread_mutex_unlock(&g_klock);
        if (mapped) info[0] = s, info[1] = e - s, info[2] = 5, info[3] = 3;  // (Normal, read / write)
        else if (s > lo || e < hi) {  // (free: as far as the next mapped run or the gap's end)
            if (s == lo) s = info[0];
            if (e == hi) e = info[0] + info[1];
            info[0] = s, info[1] = e - s;
        }
    }
    memcpy((void *)out, info, 0x28);
}

// ------------------------------------------------------------------ threads
static uint64_t next_thread_id = 0x50;

void rt_crash_test(void);  // (dispatch.c)
static void *thread_main(void *arg) {
    KThread *t = arg;
    t_cur = t;
    crash_handler_install();
#ifndef _WIN32
    struct sigaction sa = {.sa_sigaction = park_signal, .sa_flags = SA_SIGINFO | SA_RESTART};
    sigaction(PARK_SIGNAL, &sa, NULL);
#endif
    rt_set_fpcr(0);
    // (4 logical processors, file select's busiest 2 s, 2026-12-27: 51 fps with it, 21 without, 27 with LARECOMP_ONE_CORE=0)
    if (one_core(t->core) && !getenv("LARECOMP_THREAD_PRIO")) plat_thread_game();  // (test: LARECOMP_THREAD_PRIO=0: not)
    rt_crash_test();
    core_take(t, false);
    if (!setjmp(t->unwind)) guest_call(&t->cpu, t->entry);
    core_put(t);
    pthread_mutex_lock(&g_klock);
    t->finished = true;
    kernel_signal(&t->obj);
    pthread_mutex_unlock(&g_klock);
    t_cur = NULL;
    return NULL;
}

// A thread's name as the game gave it (nn::os::ThreadType, at the thread's TLS + 0x1F8; its name's pointer at 0x1A0)
static bool in_guest(uint64_t a) { return a >= GUEST_LO && a < GUEST_HI - 64; }
static const char *thread_name(const KThread *t) {
    uint64_t type = 0, name = 0;
    if (in_guest(t->tlr)) memcpy(&type, (const void *)(t->tlr + 0x1F8), 8);
    if (in_guest(type)) memcpy(&name, (const void *)(type + 0x1A0), 8);
    return in_guest(name) && *(const char *)name ? (const char *)name : "?";
}
static uint64_t thread_cpu_ns(const KThread *t) {
#ifdef _WIN32
    FILETIME a, b, k, u;
    if (!GetThreadTimes((HANDLE)t->host, &a, &b, &k, &u)) return 0;
    return (((uint64_t)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((uint64_t)u.dwHighDateTime << 32 | u.dwLowDateTime)) * 100;
#elif defined(__linux__)
    clockid_t id;
    struct timespec ts;
    if (pthread_getcpuclockid(t->host, &id) || clock_gettime(id, &ts)) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#else
    (void)t;
    return 0;
#endif
}
void kernel_thread_loads(double secs, char *out, size_t n) {
    struct { const KThread *t; double load; } top[8];
    int k = 0;
    out[0] = 0;
    pthread_mutex_lock(&g_klock);
    for (KThread *t = g_threads; t; t = t->anext) {
        if (!t->started || t->finished) continue;
        uint64_t now = thread_cpu_ns(t);
        double load = secs > 0 && now > t->cpu_ns ? (double)(now - t->cpu_ns) / 1e7 / secs : 0;
        t->cpu_ns = now;
        if (load < 1) continue;
        int at = k < 8 ? k++ : 8;
        for (; at > 0 && top[at - 1].load < load; at--)
            if (at < 8) top[at] = top[at - 1];
        if (at < 8) top[at].t = t, top[at].load = load;
    }
    size_t o = 0;
    for (int i = 0; i < k && o < n; i++)
        o += (size_t)snprintf(out + o, n - o, "%s%.31s %.0f%%", i ? ", " : "", thread_name(top[i].t), top[i].load);
    pthread_mutex_unlock(&g_klock);
}

static KThread *thread_new(uint64_t entry, uint64_t arg, uint64_t stack_top, int prio, int core) {
    KThread *t = calloc(1, sizeof *t);
    pthread_cond_init(&t->cond, NULL);
    t->obj.type = KOBJ_THREAD;
    t->entry = entry;
    t->prio = prio;
    t->core = core < 0 ? 0 : core & 3;
    core_wait_init(t);
    atomic_store(&t->lent, NOT_LENT);
    t->id = next_thread_id++;
    t->cpu.x[0] = arg;
    t->cpu.sp = stack_top & ~15ull;
    t->cpu.excl_addr = ~0ull;
    t->tlr = tls_next;
    tls_next += 0x200;
    t->cpu.tpidrro = t->tlr;
    t->cpu.thread = t;
    pthread_mutex_lock(&g_klock);
    t->anext = g_threads;
    g_threads = t;
    pthread_mutex_unlock(&g_klock);
    return t;
}

static void thread_start(KThread *t) {  // (256 MB of stack: guest recursion runs on the host stack)
#ifdef _WIN32
    t->started = true;
    t->host = guest_thread_create(thread_main, t, 256u << 20);
    if (!t->host) FATAL("thread %x: could not start a game thread (%lu)\n", t->handle, (unsigned long)GetLastError());
#else
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256ull << 20);
    t->started = true;
    int e = pthread_create(&t->host, &attr, thread_main, t);
    pthread_attr_destroy(&attr);
    if (e) FATAL("thread %x: pthread_create failed (%d)\n", t->handle, e);
#endif
}

KThread *kernel_create_main_thread(uint64_t entry, uint64_t stack_size, int prio) {
    uint64_t stack = STACK_BASE + STACK_SIZE - ((stack_size + 0xFFFF) & ~0xFFFFull);
    region_add(stack, stack_size, 0xB, 3);
    KThread *t = thread_new(entry, 0, stack + stack_size, prio, 0);
    t->handle = kernel_new_handle(&t->obj);
    return t;
}

void kernel_run_main(KThread *t, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3, uint64_t x4) {
    t->cpu.x[0] = x0; t->cpu.x[1] = x1; t->cpu.x[2] = x2; t->cpu.x[3] = x3; t->cpu.x[4] = x4;
    thread_start(t);  // the host main thread goes on to run the window event loop
}

unsigned rt_thread_id(void) { return t_cur ? t_cur->handle : 0; }  // (sampleprof.c timeline_note)
Cpu *kernel_current_cpu(void) { return t_cur ? &t_cur->cpu : NULL; }
KThread *kernel_current_thread(void) { return t_cur; }

// ------------------------------------------------------------------ mutex / condvar (Horizon semantics)
// Mutex word: owner handle | WAITERS_BIT. Waiting threads sleep on the global cond and are handed ownership.

static uint32_t *u32p(uint64_t a) { return (uint32_t *)(uintptr_t)a; }

// Try to take mutex `m` for `tag`, or mark it contended. Returns true if acquired. Uses CAS so a
// concurrent user-space unlock (owner storing 0) is never overwritten.
static bool mutex_acquire_or_mark(uint64_t m, uint32_t tag) {
    for (;;) {
        uint32_t v = __atomic_load_n(u32p(m), __ATOMIC_SEQ_CST);
        if (v == 0) {
            if (__atomic_compare_exchange_n(u32p(m), &v, tag, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return true;
        } else {
            if ((v & WAITERS_BIT) ||
                __atomic_compare_exchange_n(u32p(m), &v, v | WAITERS_BIT, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                return false;
        }
    }
}

// Pick a thread waiting on mutex `addr` and give it ownership. Caller holds g_klock.
KThread *g_waitlist;
static KThread *mutex_owner(uint64_t addr) {
    KObject *o = handle_get(__atomic_load_n(u32p(addr), __ATOMIC_SEQ_CST) & ~WAITERS_BIT);
    return o && o->type == KOBJ_THREAD ? (KThread *)o : NULL;
}
// How urgent those who wait for o's mutexes make it (KThread.lent), and it whom it waits for itself. Caller holds g_klock.
static void lend(KThread *o) {
    for (int i = 0; o && i < 8; i++) {
        int best = NOT_LENT;
        for (KThread *w = g_waitlist; w; w = w->wnext)
            if (w->wait_kind == WAIT_MUTEX && urgency(w) < best && mutex_owner(w->wait_addr) == o) best = urgency(w);
        if (atomic_exchange(&o->lent, best) == best) return;
        if (one_core(o->core) && atomic_load(&core_of(o)->waiting)) {
            Core *k = core_of(o);
            pthread_mutex_lock(&k->lock);
            core_ask(k);
            KThread *n = core_next(k);
            if (n && !n->parked) core_wake(n);  // (it may be another now)
            pthread_mutex_unlock(&k->lock);
        }
        o = o->wait_kind == WAIT_MUTEX ? mutex_owner(o->wait_addr) : NULL;
    }
}

static KThread *mutex_release(uint64_t addr) {
    KThread *next = NULL;
    int count = 0;
    for (KThread *t = g_waitlist; t; t = t->wnext) {
        if (t->wait_kind == WAIT_MUTEX && t->wait_addr == addr) {
            if (!next || urgency(t) < urgency(next)) next = t;
            count++;
        }
    }
    if (!next) {
        __atomic_store_n(u32p(addr), 0, __ATOMIC_SEQ_CST);
        return NULL;
    }
    __atomic_store_n(u32p(addr), next->handle | (count > 1 ? WAITERS_BIT : 0), __ATOMIC_SEQ_CST);
    next->wait_kind = WAIT_NONE;
    next->wait_result = R_OK;
    wake(next);
    lend(next);
    if (t_cur) lend(t_cur);
    return next;
}

static void waitlist_add(KThread *t) { t->wnext = g_waitlist; g_waitlist = t; }
static void waitlist_remove(KThread *t) {
    for (KThread **p = &g_waitlist; *p; p = &(*p)->wnext)
        if (*p == t) { *p = t->wnext; return; }
}

// Block until wait_kind is cleared by a waker, or timeout. Caller holds g_klock.
// CancelSynchronization doesn't end these waits (mutex, condition variable, address arbiter), as on Horizon: its flag
// is for the thread's next WaitSynchronization only. Ending them used the flag up there:
// a thread another one cancels to wake it early could be woken late.
static uint32_t block_current(int64_t timeout_ns) {
    KThread *t = t_cur;
    struct timespec ts;
    if (timeout_ns >= 0) deadline(&ts, timeout_ns);
    waitlist_add(t);
    if (t->wait_kind == WAIT_MUTEX) lend(mutex_owner(t->wait_addr));
    while (t->wait_kind != WAIT_NONE) {
        if (!kwait(timeout_ns, &ts)) {
            if (t->wait_kind == WAIT_NONE) break;  // (woken just as the time ran out: the waker's result stands)
            KThread *o = t->wait_kind == WAIT_MUTEX ? mutex_owner(t->wait_addr) : NULL;
            t->wait_kind = WAIT_NONE;
            t->wait_result = R_TIMEOUT;
            lend(o);
            break;
        }
    }
    waitlist_remove(t);
    return t->wait_result;
}

static uint32_t svc_arbitrate_lock(uint32_t owner, uint64_t addr, uint32_t tag) {
    pthread_mutex_lock(&g_klock);
    uint32_t v = __atomic_load_n(u32p(addr), __ATOMIC_SEQ_CST);
    if (v != (owner | WAITERS_BIT)) {
        pthread_mutex_unlock(&g_klock);
        return R_OK;
    }
    KThread *t = t_cur;
    t->wait_kind = WAIT_MUTEX;
    t->wait_addr = addr;
    t->wait_tag = tag;
    uint32_t r = block_current(-1);
    pthread_mutex_unlock(&g_klock);
    return r == R_CANCELED ? R_OK : r;
}

static uint32_t svc_arbitrate_unlock(uint64_t addr) {
    pthread_mutex_lock(&g_klock);
    KThread *next = mutex_release(addr);
    if (next) core_hand(next);
    pthread_mutex_unlock(&g_klock);
    return R_OK;
}

static uint32_t svc_wait_process_wide_key(uint64_t mutex, uint64_t key, uint32_t tag, int64_t timeout) {
    pthread_mutex_lock(&g_klock);
    KThread *t = t_cur;
    // The key ("has waiters") is set before the mutex is released, as Horizon does: a guest thread takes a free
    // mutex in user mode (no kernel lock), and one that took it in between, changed the state and read the key
    // as 0 skipped its signal - this thread then slept forever (rare freezes at world transitions: the main
    // thread in CScopedSceneTransferLock, the graphics thread on a light event).
    __atomic_store_n(u32p(key), 1, __ATOMIC_SEQ_CST);
    mutex_release(mutex);
    t->wait_kind = WAIT_CONDVAR;
    t->wait_addr = key;
    t->wait_mutex = mutex;
    t->wait_tag = tag;
    // Timed out: returns without the mutex, as Horizon does - the SDK takes it again itself (nn::os TimedWait calls
    // the critical section's Enter on 0xEA01, as libnx's condvarWaitTimeout locks it). Taking it here as well left
    // the thread holding it when Enter ran: Enter found its own handle in the lock word and ArbitrateLock waited on
    // itself forever.
    uint32_t r = block_current(timeout);
    pthread_mutex_unlock(&g_klock);
    return r;
}

static void svc_signal_process_wide_key(uint64_t key, int32_t count) {
    pthread_mutex_lock(&g_klock);
    int woken = 0;
    bool any_left = false;
    for (;;) {
        if (count > 0 && woken >= count) break;
        KThread *best = NULL;
        for (KThread *t = g_waitlist; t; t = t->wnext)
            if (t->wait_kind == WAIT_CONDVAR && t->wait_addr == key && (!best || t->prio < best->prio)) best = t;
        if (!best) break;
        woken++;
        // the woken thread must reacquire its mutex
        uint64_t m = best->wait_mutex;
        best->wait_result = R_OK;
        if (mutex_acquire_or_mark(m, best->wait_tag)) {
            best->wait_kind = WAIT_NONE;
            wake(best);
        } else {
            best->wait_kind = WAIT_MUTEX;
            best->wait_addr = m;
            lend(mutex_owner(m));
        }
    }
    for (KThread *t = g_waitlist; t; t = t->wnext)
        if (t->wait_kind == WAIT_CONDVAR && t->wait_addr == key) any_left = true;
    if (!any_left) __atomic_store_n(u32p(key), 0, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&g_klock);
}

// ------------------------------------------------------------------ address arbiter
enum { ARB_WAIT_LESS = 0, ARB_DEC_WAIT_LESS = 1, ARB_WAIT_EQ = 2 };
enum { ARB_SIGNAL = 0, ARB_SIGNAL_INC_EQ = 1, ARB_SIGNAL_MOD_EQ = 2 };

static uint32_t svc_wait_for_address(uint64_t addr, uint32_t type, int32_t value, int64_t timeout) {
    pthread_mutex_lock(&g_klock);
    int32_t cur = (int32_t)__atomic_load_n(u32p(addr), __ATOMIC_SEQ_CST);
    bool wait;
    if (type == ARB_WAIT_LESS) wait = cur < value;
    else if (type == ARB_DEC_WAIT_LESS) {
        // Atomically, as Horizon: the game changes these words in user space (exclusive load / store, no kernel
        // lock), and a plain store of the value read before overwrote such a change - a lost signal.
        uint32_t v = (uint32_t)cur;
        while ((wait = (int32_t)v < value) &&
               !__atomic_compare_exchange_n(u32p(addr), &v, v - 1, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
    } else if (type == ARB_WAIT_EQ) wait = cur == value;
    else { pthread_mutex_unlock(&g_klock); return R_INVALID_ENUM; }
    if (!wait) { pthread_mutex_unlock(&g_klock); return R_INVALID_STATE; }
    if (timeout == 0) { pthread_mutex_unlock(&g_klock); return R_TIMEOUT; }
    t_cur->wait_kind = WAIT_ARBITER;
    t_cur->wait_addr = addr;
    uint32_t r = block_current(timeout);
    pthread_mutex_unlock(&g_klock);
    return r;
}

static int arbiter_wake(uint64_t addr, int32_t count) {  // (the most urgent waiters first, as Horizon)
    int woken = 0;
    while (count <= 0 || woken < count) {
        KThread *best = NULL;
        for (KThread *t = g_waitlist; t; t = t->wnext)
            if (t->wait_kind == WAIT_ARBITER && t->wait_addr == addr && (!best || t->prio < best->prio)) best = t;
        if (!best) break;
        best->wait_kind = WAIT_NONE;
        best->wait_result = R_OK;
        wake(best);
        woken++;
    }
    return woken;
}

// The word at addr from `expected` to `desired` if it still holds `expected`, in one compare-and-swap: user space
// may change it any time. (A read, then a store of the new value, would lose such changes.)
static bool arbiter_update(uint64_t addr, int32_t expected, int32_t desired) {
    uint32_t e = (uint32_t)expected;
    return __atomic_compare_exchange_n(u32p(addr), &e, (uint32_t)desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

static uint32_t svc_signal_to_address(uint64_t addr, uint32_t type, int32_t value, int32_t count) {
    pthread_mutex_lock(&g_klock);
    uint32_t r = R_OK;
    if (type == ARB_SIGNAL) {
        arbiter_wake(addr, count);
    } else if (type == ARB_SIGNAL_INC_EQ) {
        if (!arbiter_update(addr, value, value + 1)) r = R_INVALID_STATE;
        else arbiter_wake(addr, count);
    } else if (type == ARB_SIGNAL_MOD_EQ) {
        int waiting = 0;
        for (KThread *t = g_waitlist; t; t = t->wnext)
            if (t->wait_kind == WAIT_ARBITER && t->wait_addr == addr) waiting++;
        int32_t nv;
        if (count <= 0) nv = waiting > 0 ? value - 2 : value + 1;
        else nv = waiting == 0 ? value + 1 : (waiting <= count ? value - 1 : value);
        if (!arbiter_update(addr, value, nv)) r = R_INVALID_STATE;
        else arbiter_wake(addr, count);
    } else {
        r = R_INVALID_ENUM;
    }
    pthread_mutex_unlock(&g_klock);
    return r;
}

// ------------------------------------------------------------------ wait synchronization

static uint32_t svc_wait_synchronization(uint64_t handles_ptr, int32_t count, int64_t timeout, int32_t *index) {
    pthread_mutex_lock(&g_klock);
    struct timespec ts;
    if (timeout > 0) deadline(&ts, timeout);
    KThread *t = t_cur;
    uint32_t *hs = (uint32_t *)(uintptr_t)handles_ptr;
    uint32_t r;
    if (ENV("LARECOMP_VSYNC_BT")) {  // (debug) who waits for the display's vsync event: the game's frame loop
        extern uint32_t vi_vsync_handle(void);
        static int shown;
        for (int i = 0; i < count && shown < 2; i++)
            if (hs[i] && hs[i] == vi_vsync_handle()) {
                shown++;
                LOG("[vsync-bt] wait on vsync (%d handles, timeout %lld) lr %llx:\n", count, (long long)timeout,
                    (unsigned long long)(t ? t->cpu.x[30] : 0));
                plat_print_backtrace();
            }
    }
    for (;;) {
        for (int i = 0; i < count; i++) {
            KObject *o = handle_get(hs[i]);
            if (!o) { r = R_INVALID_HANDLE; goto out; }
            if (o->signaled) { *index = i; r = R_OK; goto out; }
        }
        if (timeout == 0) { r = R_TIMEOUT; goto out; }  // (before the cancel: a poll leaves it for the next real wait)
        if (t->cancel) { t->cancel = false; r = R_CANCELED; goto out; }
        t->in_sync_wait = true;
        t->snext = g_syncwaiters;
        g_syncwaiters = t;
        bool ok = kwait(timeout < 0 ? -1 : timeout, &ts);
        for (KThread **p = &g_syncwaiters; *p; p = &(*p)->snext)
            if (*p == t) { *p = t->snext; break; }
        t->in_sync_wait = false;
        if (!ok) { r = R_TIMEOUT; goto out; }
    }
out:
    pthread_mutex_unlock(&g_klock);
    return r;
}

// ------------------------------------------------------------------ debug output
static void debug_string(uint64_t p, uint64_t len) {
    fprintf(stderr, "[guest] %.*s", (int)len, (const char *)(uintptr_t)p);
    if (len && ((const char *)(uintptr_t)p)[len - 1] != '\n') fputc('\n', stderr);
}

// ------------------------------------------------------------------ SVC dispatch
static int trace_svc = -1;

static void svc_impl(Cpu *c, uint32_t imm, uint64_t pc);

static _Atomic uint64_t svc_wait_ns[32][0x80], svc_calls[32][0x80];
static int prof_svc = -1;

static void svc_entry(Cpu *c, uint32_t imm, uint64_t pc);
void rt_svc(Cpu *c, uint32_t imm, uint64_t pc) {
    kernel_host(true);
    svc_entry(c, imm, pc);
    kernel_host(false);
}

static void svc_entry(Cpu *c, uint32_t imm, uint64_t pc) {
    if (prof_svc < 0) prof_svc = ENV("LARECOMP_PROF_SVC") != NULL;
    if (prof_svc && imm < 0x80) {
        uint64_t a0 = c->x[0], a1 = c->x[1], a2 = c->x[2], a3 = c->x[3], lr = c->x[30];
        uint32_t h0 = imm == 0x18 && a2 ? *(uint32_t *)(uintptr_t)a1 : 0;
        uint64_t t0 = plat_now_ns();
        svc_impl(c, imm, pc);
        uint64_t dt = plat_now_ns() - t0;
        static _Atomic int nslow;
        if (((t_cur && t_cur->id == 80 && (imm == 0x18 || imm == 0x34)) || (dt > 10000000 && imm != 0x0b && imm != 0x1c)) && nslow < 20000) {
            nslow++;
            LOG("[slow] t%llu svc%02x %llums a=%llx,%llx,%llx,%llx h0=%x lr=%llx\n", (unsigned long long)(t_cur ? t_cur->id : 0), imm,
                (unsigned long long)(dt / 1000000), (unsigned long long)a0, (unsigned long long)a1, (unsigned long long)a2, (unsigned long long)a3, h0, (unsigned long long)lr);
        }
        unsigned tid = t_cur ? (unsigned)(t_cur->id & 31) : 31;
        svc_wait_ns[tid][imm] += dt;
        svc_calls[tid][imm]++;
        static _Atomic uint64_t last;
        uint64_t now = plat_now_ns();
        if (now - last > 2000000000ull) {
            last = now;
            for (int t = 0; t < 32; t++) {
                int any = 0;
                for (int i = 0; i < 0x80; i++)
                    if (svc_calls[t][i]) {
                        if (!any) { LOG("[svcprof] t%d", t); any = 1; }
                        LOG(" %02x:%llu/%llums", i, (unsigned long long)svc_calls[t][i], (unsigned long long)(svc_wait_ns[t][i] / 1000000));
                        svc_calls[t][i] = 0; svc_wait_ns[t][i] = 0;
                    }
                if (any) LOG("\n");
            }
        }
        return;
    }
    if (trace_svc < 0) trace_svc = getenv("LARECOMP_TRACE_SVC") != NULL;
    if (g_timeline) {
        static const char *const names[0x40] = {[0x0B] = "sleep", [0x18] = "wait for objects", [0x1A] = "lock", [0x1C] = "wait for a condition", [0x34] = "wait for an address"};
        uint64_t t0 = plat_now_ns(), what = imm == 0x1C || imm == 0x34 ? c->x[0] : imm == 0x0B ? c->x[0] : pc;
        svc_impl(c, imm, pc);
        if (imm == 0x0B) {  // (who sleeps: the guest's callers)
            uint64_t fp = c->x[29], lr[5] = {c->x[30]};
            for (int i = 1; i < 5 && in_guest(fp); i++) lr[i] = ((uint64_t *)fp)[1], fp = ((uint64_t *)fp)[0];
            LOG("[time] sleep from %llx %llx %llx %llx %llx\n", lr[0], lr[1], lr[2], lr[3], lr[4]);
        }
        if (plat_now_ns() - t0 > 300000) timeline_note(imm < 0x40 && names[imm] ? names[imm] : "svc", names[imm & 0x3F] ? what : imm, t0);
        return;
    }
    if (!trace_svc) return svc_impl(c, imm, pc);
    uint64_t in[4] = {c->x[0], c->x[1], c->x[2], c->x[3]};
    svc_impl(c, imm, pc);
    LOG("[svc] %02x(%llx, %llx, %llx, %llx) -> %llx %llx %llx  @%llx\n", imm, in[0], in[1], in[2], in[3], c->x[0],
        c->x[1], c->x[2], pc);
}

static void svc_impl(Cpu *c, uint32_t imm, uint64_t pc) {
    uint64_t *x = c->x;
    switch (imm) {
    case 0x01: {  // SetHeapSize
        uint64_t size = x[1];
        if (size > HEAP_REGION_SIZE) { x[0] = R_OUT_OF_RESOURCE; break; }
        heap_size = size;
        region_remove(HEAP_BASE);
        if (size) region_add(HEAP_BASE, size, 5, 3);
        x[0] = R_OK;
        x[1] = HEAP_BASE;
        break;
    }
    case 0x02: case 0x03: x[0] = R_OK; break;  // SetMemoryPermission / SetMemoryAttribute
    case 0x04:  // MapMemory(dst, src, size): src is inaccessible while mapped, so copying is equivalent
        memcpy((void *)x[0], (void *)x[1], x[2]);
        region_add(x[0], x[2], 0xB, 3);
        x[0] = R_OK;
        break;
    case 0x05:  // UnmapMemory(dst, src, size): copy back
        memcpy((void *)x[1], (void *)x[0], x[2]);
        region_remove(x[0]);
        x[0] = R_OK;
        break;
    case 0x06:  // QueryMemory(out_info, _, addr)
        query_memory(x[2], x[0]);
        x[0] = R_OK;
        x[1] = 0;
        break;
    case 0x07: LOG("ExitProcess\n"); app_quit();
    case 0x08: {  // CreateThread(_, entry, arg, stack_top, prio, core)
        KThread *t = thread_new(x[1], x[2], x[3], (int)x[4], (int)(int32_t)x[5]);
        t->handle = kernel_new_handle(&t->obj);
        LOG("[kernel] CreateThread entry=%llx stack=%llx prio=%d core=%d -> %x\n", x[1], x[3], (int)x[4], (int)(int32_t)x[5], t->handle);
        x[0] = R_OK;
        x[1] = t->handle;
        break;
    }
    case 0x09: {  // StartThread
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o || o->type != KOBJ_THREAD) { x[0] = R_INVALID_HANDLE; break; }
        thread_start((KThread *)o);
        core_hand((KThread *)o);
        x[0] = R_OK;
        break;
    }
    case 0x0A: longjmp(t_cur->unwind, 1);  // ExitThread: back to thread_main, which signals the thread object
    case 0x0B: {  // SleepThread
        const int64_t ns = (int64_t)x[0];
        if (ns <= 0) { if (!t_cur || !one_core(t_cur->core) || !core_let(t_cur, true)) sched_yield(); break; }  // (to others as urgent too)
        const uint64_t t0 = plat_now_ns();
        kernel_asleep();
        plat_sleep_guest((uint64_t)ns);
        g_blocked_ns += plat_now_ns() - t0;
        break;
    }
    case 0x0C: {  // GetThreadPriority(_, handle)
        KObject *o = handle_get((uint32_t)x[1]);
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        x[1] = o ? (uint64_t)((KThread *)o)->prio : 0;
        break;
    }
    case 0x0D: {  // SetThreadPriority
        KObject *o = handle_get((uint32_t)x[0]);
        if (o) set_prio((KThread *)o, (int)x[1]);
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        break;
    }
    case 0x0E: {  // GetThreadCoreMask(_, _, handle)
        KObject *o = handle_get((uint32_t)x[2]);
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        x[1] = o ? (uint64_t)((KThread *)o)->core : 0;
        x[2] = 0xF;
        break;
    }
    case 0x0F: {  // SetThreadCoreMask(handle, core, mask)
        KObject *o = handle_get((uint32_t)x[0]);
        int core = (int)(int32_t)x[1];
        if (core == -2) core = 0;  // (the process's own)
        if (core < 0 && (x[2] & 15)) core = __builtin_ctz((unsigned)x[2] & 15);
        if (o && core >= 0 && core < 4) set_core((KThread *)o, core);
        x[0] = R_OK;
        break;
    }
    case 0x10: x[0] = t_cur->core; break;  // GetCurrentProcessorNumber
    case 0x11: case 0x12: case 0x17: {  // SignalEvent / ClearEvent / ResetSignal
        pthread_mutex_lock(&g_klock);
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o) x[0] = R_INVALID_HANDLE;
        else {
            KObject *ev = o->type == KOBJ_EVENT ? o : NULL;
            if (!ev) x[0] = R_INVALID_HANDLE;
            else {
                if (imm == 0x11) kernel_signal(ev);
                else if (imm == 0x17 && !ev->signaled) { x[0] = R_INVALID_STATE; pthread_mutex_unlock(&g_klock); break; }
                else ev->signaled = false;
                x[0] = R_OK;
            }
        }
        pthread_mutex_unlock(&g_klock);
        break;
    }
    case 0x13: {  // MapSharedMemory(handle, addr, size, perm)
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o || o->type != KOBJ_SHMEM) { x[0] = R_INVALID_HANDLE; break; }
        KSharedMem *s = (KSharedMem *)o;
        LOG("[kernel] MapSharedMemory %llx+%llx\n", (unsigned long long)x[1], (unsigned long long)x[2]);
        memset((void *)x[1], 0, x[2]);
        s->guest_addr = x[1];  // HLE services write straight into the guest's mapping
        region_add(x[1], x[2], 6, 3);
        if (s->on_map) s->on_map(s);
        x[0] = R_OK;
        break;
    }
    case 0x14: region_remove(x[1]); x[0] = R_OK; break;  // UnmapSharedMemory
    case 0x15: {  // CreateTransferMemory(_, addr, size, perm)
        KTransferMem *t = calloc(1, sizeof *t);
        t->obj.type = KOBJ_TMEM;
        t->addr = x[1];
        t->size = x[2];
        x[0] = R_OK;
        x[1] = kernel_new_handle(&t->obj);
        break;
    }
    case 0x16:  // CloseHandle
        pthread_mutex_lock(&g_klock);
        handle_close((uint32_t)x[0]);
        pthread_mutex_unlock(&g_klock);
        x[0] = R_OK;
        break;
    case 0x18: {  // WaitSynchronization(_, handles, count, timeout)
        int32_t idx = -1;
        x[0] = svc_wait_synchronization(x[1], (int32_t)x[2], (int64_t)x[3], &idx);
        x[1] = (uint32_t)idx;
        break;
    }
    case 0x19: {  // CancelSynchronization
        pthread_mutex_lock(&g_klock);
        KObject *o = handle_get((uint32_t)x[0]);
        if (o && o->type == KOBJ_THREAD) {
            ((KThread *)o)->cancel = true;
            wake((KThread *)o);
            x[0] = R_OK;
        } else x[0] = R_INVALID_HANDLE;
        pthread_mutex_unlock(&g_klock);
        break;
    }
    case 0x1A: x[0] = svc_arbitrate_lock((uint32_t)x[0], x[1], (uint32_t)x[2]); break;
    case 0x1B: x[0] = svc_arbitrate_unlock(x[0]); break;
    case 0x1C: x[0] = svc_wait_process_wide_key(x[0], x[1], (uint32_t)x[2], (int64_t)x[3]); break;
    case 0x1D: svc_signal_process_wide_key(x[0], (int32_t)x[1]); x[0] = R_OK; break;
    case 0x1E: x[0] = rt_ticks(); break;
    case 0x1F: {  // ConnectToNamedPort(_, name)
        uint32_t h = ipc_connect_named_port((const char *)(uintptr_t)x[1]);
        x[0] = h ? R_OK : R_NOT_FOUND;
        x[1] = h;
        break;
    }
    case 0x21: kernel_asleep(); x[0] = ipc_handle_request(c, (uint32_t)x[0]); break;  // SendSyncRequest (the caller sleeps until the answer)
    case 0x22: {  // SendSyncRequestWithUserBuffer(buf, size, handle)
        kernel_asleep();
        uint64_t saved = c->tpidrro;
        c->tpidrro = x[0];
        x[0] = ipc_handle_request(c, (uint32_t)x[2]);
        c->tpidrro = saved;
        break;
    }
    case 0x24: x[0] = R_OK; x[1] = 0x81; break;  // GetProcessId
    case 0x25: {  // GetThreadId(_, handle)
        KObject *o = handle_get((uint32_t)x[1]);
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        x[1] = o ? ((KThread *)o)->id : 0;
        break;
    }
    case 0x26:  // Break
        if (x[0] & 0x80000000u) { LOG("[kernel] Break notification %llx\n", x[0]); x[0] = R_OK; break; }
        if (x[2] == 4 && x[1] >= GUEST_LO && x[1] + 4 <= GUEST_HI) {  // (an abort's info: its Result)
            uint32_t r = *(const uint32_t *)(uintptr_t)x[1];
            fprintf(stderr, "[kernel] svcBreak info: result %#x (module %u, description %u)\n", r, r & 0x1FF, (r >> 9) & 0x1FFF);
        }
        {   // the guest's call chain through its frame records (x29: [fp] the caller's fp, [fp + 8] its return address)
            uint64_t fp = x[29];
            fprintf(stderr, "[kernel] guest stack: lr %llx", (unsigned long long)x[30]);
            for (int i = 0; i < 24 && fp >= GUEST_LO && fp + 16 <= GUEST_HI && !(fp & 7); i++) {
                uint64_t lr = ((const uint64_t *)(uintptr_t)fp)[1];
                fprintf(stderr, " %llx", (unsigned long long)lr);
                uint64_t next = ((const uint64_t *)(uintptr_t)fp)[0];
                if (next <= fp) break;
                fp = next;
            }
            fprintf(stderr, "\n");
        }
        FATAL("svcBreak(reason=%llx, info=%llx, size=%llx) at %llx\n", x[0], x[1], x[2], pc);
    case 0x27: debug_string(x[0], x[1]); x[0] = R_OK; break;
    case 0x29: {  // GetInfo(_, id0, handle, id1)
        uint32_t id0 = (uint32_t)x[1];
        uint64_t v = 0;
        uint32_t r = R_OK;
        switch (id0) {
        case 0: v = 0xF; break;
        case 1: v = 0xFFFFFFFFFFFFFFFFull; break;
        case 2: v = ALIAS_BASE; break;
        case 3: v = ALIAS_SIZE; break;
        case 4: v = HEAP_BASE; break;
        case 5: v = HEAP_REGION_SIZE; break;
        case 6: case 21: v = 0xCD500000ull; break;  // application memory (3.2 GB, as on hardware)
        // (Eden's 6 / 8 GB Memory Layout tried 2026-11-29: the allocator then spreads the game's memory past 4 GB,
        // further than shaders can reach - their global memory is one storage buffer binding, at most 4 GB on
        // NVIDIA - and the characters' textures read as zero: black silhouettes. Needs 64-bit buffer addresses.)
        case 7: case 22:  // used: the heap and the modules (main's .bss is most of the console's memory: rt.h MAIN_BASE)
            v = heap_size;
            for (int i = 0; i < g_nmodules; i++) v += g_modules[i].size;
            break;
        case 8: v = 0; break;
        case 9: v = 0; break;
        case 11: v = ((uint64_t)arc4random() << 32) | arc4random(); break;
        case 12: v = GUEST_LO; break;
        case 13: v = GUEST_HI - GUEST_LO; break;
        case 14: v = STACK_BASE; break;
        case 15: v = STACK_SIZE; break;
        case 16: v = g_system_resource_size; break;  // (total; used: none - the host keeps no page tables there)
        case 17: v = 0; break;
        case 18: v = game_info()->title; break;  // program id
        case 20: v = 0; break;
        case 28: v = 0; break;  // extra alias region (firmware 18 on: SDK 18 asks at startup)
        default: r = R_INVALID_ENUM; LOG("[kernel] GetInfo unknown id %u/%llu\n", id0, x[3]);
        }
        x[0] = r;
        x[1] = v;
        break;
    }
    case 0x2C: x[0] = phys_map(x[0], x[1], true); break;   // MapPhysicalMemory(addr, size)
    case 0x2D: x[0] = phys_map(x[0], x[1], false); break;  // UnmapPhysicalMemory(addr, size)
    case 0x34: x[0] = svc_wait_for_address(x[0], (uint32_t)x[1], (int32_t)x[2], (int64_t)x[3]); break;
    case 0x35: x[0] = svc_signal_to_address(x[0], (uint32_t)x[1], (int32_t)x[2], (int32_t)x[3]); break;
    case 0x45: {  // CreateEvent -> w1 writable, w2 readable
        KObject *ev = calloc(1, sizeof *ev);
        ev->type = KOBJ_EVENT;
        x[0] = R_OK;
        x[1] = kernel_new_handle(ev);
        x[2] = kernel_new_handle(ev);
        if (ENV("LARECOMP_PROF_SVC")) LOG("[evt] guest w=%llx r=%llx lr=%llx\n", (unsigned long long)x[1], (unsigned long long)x[2], (unsigned long long)x[30]);
        break;
    }
    default:
        FATAL("unimplemented svc 0x%x at %llx (x0=%llx x1=%llx x2=%llx)\n", imm, pc, x[0], x[1], x[2]);
    }
}

// (debug) LARECOMP_HANG_DUMP=<seconds>: every so often, each guest thread's wait state, registers and guest call
// stack (the frame pointer chain; the recompiled code keeps guest registers in memory, so they can be read from
// here) - where a boot that stops making progress is stuck
static bool guest_ptr_ok(uint64_t p) { return p >= GUEST_LO && p + 16 <= GUEST_HI && !(p & 7); }

static void dump_threads_(bool running_only) {
    static const char *const kinds[] = {"run", "mutex", "condvar", "arbiter"};
    // (a deadlock may hold the kernel lock: read the thread list without it after a few seconds of trying; a short
    // stall's report doesn't wait - the lock held may be the stall)
    bool locked = false;
    for (int i = 0; i < (running_only ? 1 : 300) && !(locked = pthread_mutex_trylock(&g_klock) == 0); i++)
        plat_sleep_until_ns(plat_now_ns() + 10000000);
    if (!locked) LOG("[hang] (kernel lock held: reading the threads without it)\n");
    LOG("[hang] ---- threads\n");
    int skipped[5] = {0};  // (running_only: the threads left out, by what they wait on; [4] a GPU sync)
    for (KThread *t = g_threads; t; t = t->anext) {
        if (running_only && (t->finished || !t->started)) continue;
        if (running_only && ((t->wait_kind & 3) || t->in_sync_wait)) {  // (a short stall: who is doing work)
            skipped[t->in_sync_wait ? 4 : t->wait_kind & 3]++;
            continue;
        }
        Cpu *c = &t->cpu;
        uint64_t off;
        const char *en = loader_symbol_at(t->entry, &off);
        static const char *const cores[] = {"without it", "has it", "has it, in the runtime"};
        LOG("[hang] thread %x prio %d core %d (%s) entry %llx (%s) %s%s wait_addr %llx\n", t->handle, t->prio, t->core, cores[atomic_load(&t->core_state) % 3],
            (unsigned long long)t->entry, en ? en : "?", kinds[t->wait_kind & 3], t->in_sync_wait ? " +sync" : "",
            (unsigned long long)t->wait_addr);
        if (t->last_fn) {
            const char *fn = loader_symbol_at(t->last_fn, &off);
            uint64_t o2;
            const char *fl = loader_symbol_at(t->last_fn_lr, &o2);
            LOG("[hang]   last fn %llx %s+%llx (from %llx %s+%llx)\n", (unsigned long long)t->last_fn, fn ? fn : "?",
                (unsigned long long)off, (unsigned long long)t->last_fn_lr, fl ? fl : "?", (unsigned long long)o2);
        }
        const char *ln = loader_symbol_at(c->x[30], &off);
        LOG("[hang]   pc %llx lr %llx %s+%llx sp %llx x0 %llx x1 %llx x2 %llx\n", (unsigned long long)c->pc,
            (unsigned long long)c->x[30], ln ? ln : "?", (unsigned long long)off, (unsigned long long)c->sp,
            (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2]);
        uint64_t fp = c->x[29];
        for (int i = 0; i < 24 && guest_ptr_ok(fp); i++) {
            uint64_t ra = *(uint64_t *)(uintptr_t)(fp + 8);
            const char *n = loader_symbol_at(ra, &off);
            LOG("[hang]     #%d %llx %s+%llx\n", i, (unsigned long long)ra, n ? n : "?", (unsigned long long)off);
            uint64_t next = *(uint64_t *)(uintptr_t)fp;
            if (next <= fp) break;
            fp = next;
        }
    }
    if (running_only)
        LOG("[hang]   (waiting: %d on a mutex, %d on a condvar, %d on an arbiter, %d on a GPU sync)\n", skipped[1],
            skipped[2], skipped[3], skipped[4]);
    if (locked) pthread_mutex_unlock(&g_klock);
}
static void dump_threads(void) { dump_threads_(false); }

// Short stalls (on by default; LARECOMP_SHORT_STALL_MS=<ms>, 0 = off; 300): a frame that takes that long - the
// game standing still - logs the guest threads that are running then (not waiting): what the game was doing. 16 times a session at most.
static void *short_stall_watch(void *arg) {
    uint64_t lim = (uint64_t)(*(double *)arg * 1e6);
    extern uint64_t renderer_present_count(void);
    extern _Atomic uint64_t g_audio_ticks;  // (runtime/services/audio.c: its renderer thread's frames)
    uint64_t last = renderer_present_count(), since = plat_now_ns(), audio0 = 0;
    bool dumped = false;
    int left = 16;
    while (left > 0) {
        plat_sleep_until_ns(plat_now_ns() + 25000000ull);
        uint64_t n = renderer_present_count(), now = plat_now_ns();
        if (n != last) {
            if (dumped)  // (5 ms frames: a sound that kept playing made about one per 5 ms)
                LOG("[stall] frame %llu came after %.0f ms; the sound made %llu frames meanwhile\n", (unsigned long long)n,
                    (now - since) / 1e6, (unsigned long long)(g_audio_ticks - audio0));
            last = n; since = now; dumped = false;
            audio0 = g_audio_ticks;
            continue;
        }
        if (!dumped && now - since > lim) {
            bool klock_free = pthread_mutex_trylock(&g_klock) == 0;
            if (klock_free) pthread_mutex_unlock(&g_klock);
            LOG("[stall] no frame for %.0f ms (frame %llu; kernel lock %s; sound frames since: %llu): the running "
                "guest threads\n", (now - since) / 1e6, (unsigned long long)last, klock_free ? "free" : "HELD",
                (unsigned long long)(g_audio_ticks - audio0));
            dump_threads_(true);
            dumped = true;
            left--;
        }
    }
    return NULL;
}

// Stall watch (on by default; LARECOMP_STALL_DUMP=<seconds>, 0 = off): when no frame has been presented for that
// long, the guest threads are dumped once (per stall) - an intermittent freeze in the menus and the intro left
// nothing in the log, and the periodic LARECOMP_HANG_DUMP (the kernel lock every few seconds) seems to hide it.
static void *stall_watch(void *arg) {
    double secs = *(double *)arg;
    extern uint64_t renderer_present_count(void);
    uint64_t last = renderer_present_count(), since = plat_now_ns();
    bool dumped = false;
    for (;;) {
        plat_sleep_until_ns(plat_now_ns() + 1000000000ull);
        uint64_t n = renderer_present_count(), now = plat_now_ns();
        if (n != last) { last = n; since = now; dumped = false; continue; }
        if (!dumped && last > 0 && now - since > (uint64_t)(secs * 1e9)) {
            LOG("[hang] no frame presented for %.0f s (frame %llu): guest threads\n", secs, (unsigned long long)last);
            dump_threads();
            dumped = true;
        }
    }
    return NULL;
}

static void *hang_watch(void *arg) {
    double every = *(double *)arg;
    for (;;) {
        plat_sleep_until_ns(plat_now_ns() + (uint64_t)(every * 1e9));
        dump_threads();
    }
    return NULL;
}

void kernel_init(void) {
    // Reserve the heap, alias, stack, and TLS regions.
    region_add(TLS_BASE, TLS_SIZE, 0xC, 3);
    // Host-owned guest addresses (the HLE stubs' fake addresses, the HLE heap) are in use as well: the SDK places
    // shared memory and other mappings at random free addresses it finds with QueryMemory. (Reported free, the HLE
    // heap took the HID shared memory over host allocations: the touch screen ring held garbage and the main thread
    // spun forever in GetTouchScreenStates - a rare freeze at the title screen.)
    region_add(HLE_BASE, HLE_SIZE, 0xC, 1);
    region_add(HLE_HEAP, HLE_HEAP_SIZE, 0xC, 3);
    for (int i = 0; i < g_nmodules; i++) {
        Module *m = &g_modules[i];
        region_add(m->base + m->text_off, m->ro_off - m->text_off, 3, 5);
        region_add(m->base + m->ro_off, m->data_off - m->ro_off, 3, 1);
        region_add(m->base + m->data_off, m->size - m->data_off, 4, 3);
    }
#ifdef _WIN32
    static bool jitter;
    if (!jitter && getenv("LARECOMP_CORE_JITTER") && atoi(getenv("LARECOMP_CORE_JITTER")) > 0) {
        pthread_t th;
        jitter = !pthread_create(&th, NULL, core_jitter, (void *)(uintptr_t)atoi(getenv("LARECOMP_CORE_JITTER")));
    }
#endif
    static double hang_every;
    static bool hang_started;
    if (!hang_started && getenv("LARECOMP_HANG_DUMP") && (hang_every = atof(getenv("LARECOMP_HANG_DUMP"))) > 0) {
        pthread_t th;
        hang_started = !pthread_create(&th, NULL, hang_watch, &hang_every);
    }
    static double stall_secs = -1;
    if (stall_secs < 0) {
        const char *e = getenv("LARECOMP_STALL_DUMP");
        stall_secs = e ? atof(e) : 10;
        pthread_t th;
        if (stall_secs > 0) pthread_create(&th, NULL, stall_watch, &stall_secs);
        static double short_ms;
        e = getenv("LARECOMP_SHORT_STALL_MS");
        short_ms = e ? atof(e) : 300;
        if (short_ms > 0) pthread_create(&th, NULL, short_stall_watch, &short_ms);
    }
}

KEvent *kernel_create_event_pair(uint32_t *w, uint32_t *r) {
    KObject *ev = calloc(1, sizeof *ev);
    ev->type = KOBJ_EVENT;
    *w = kernel_new_handle(ev);
    *r = kernel_new_handle(ev);
    if (ENV("LARECOMP_PROF_SVC")) { const char *s = plat_symbol((uint64_t)(uintptr_t)__builtin_return_address(0), NULL); LOG("[evt] hle w=%x r=%x from %s\n", *w, *r, s ? s : "?"); }
    return ev;
}

KSharedMem *kernel_create_shared_memory(uint64_t size, void (*on_map)(KSharedMem *), uint32_t *handle) {
    KSharedMem *s = calloc(1, sizeof *s);
    s->obj.type = KOBJ_SHMEM;
    s->size = size;
    s->on_map = on_map;
    *handle = kernel_new_handle(&s->obj);
    return s;
}
