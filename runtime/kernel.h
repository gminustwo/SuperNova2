// Kernel object types shared by kernel.c and the IPC/service layer.
#pragma once
#include <setjmp.h>
#include <stdatomic.h>

#include "rt.h"

#define STACK_BASE (GUEST_WINDOW + 0x200000000ull)  // (rt.h)
#define STACK_SIZE 0x0040000000ull

typedef enum { KOBJ_THREAD = 1, KOBJ_EVENT, KOBJ_SESSION, KOBJ_SHMEM, KOBJ_TMEM } KType;
typedef enum { WAIT_NONE = 0, WAIT_MUTEX, WAIT_CONDVAR, WAIT_ARBITER } WaitKind;

typedef struct KObject {
    KType type;
    int refs;
    bool signaled;
} KObject;

typedef KObject KEvent;

struct KThread {
    KObject obj;  // signaled when the thread exits
    Cpu cpu;
#ifdef _WIN32
    uintptr_t host;  // (platform/windows_threads.h: a stack reserved, not committed)
#else
    pthread_t host;
#endif
    uint64_t entry, tlr, id;
    uint32_t handle;
    int prio, core;
    bool cancel, in_sync_wait;
    // wait state (protected by g_klock)
    WaitKind wait_kind;
    uint64_t wait_addr, wait_mutex;
    uint32_t wait_tag, wait_result;
    KThread *wnext;
    KThread *snext;        // in WaitSynchronization (g_syncwaiters)
    pthread_cond_t cond;   // each thread sleeps on its own condition; wakers signal it directly
    jmp_buf unwind;        // thread_main's setjmp point: svcExitThread ends the thread there
    bool started, finished;
    // the console's core it runs on (kernel.c, "the console's cores"; protected by the core's lock)
    atomic_int core_state, give_way;  // CORE_NONE, _GAME or _HOST; a more urgent thread waits for its core
    atomic_int lent;                  // the priority of the most urgent thread that waits for a mutex it has (kernel.c lend)
    uint64_t core_since, core_ns;     // since when it has it; for how long it had it (kernel_core_loads)
    uint32_t host_calls;              // how many of the runtime's functions and system calls it has called
    const char *host_call;            // which function of the runtime's it's in or was in last, NULL a system call
    bool raised;                      // it took the top priority itself, to keep others out
    int nested;                       // in game code that a runtime function called
    bool parked;                      // (Windows) stopped in the middle of the game's code
    KThread *cnext;                   // in Core.wait
#ifdef _WIN32
    void *core_event;
#else
    pthread_cond_t core_cond;
#endif
    KThread *anext;        // every thread of this boot (g_klock)
    uint64_t cpu_ns;       // (kernel_thread_loads: its CPU time when last asked)
    uint64_t last_fn, last_fn_lr;  // (debug, with the function profiler on: the last guest function entered)
};

typedef struct KSharedMem {
    KObject obj;
    uint64_t size, guest_addr;  // guest_addr: where the guest mapped it (0 if not mapped)
    void (*on_map)(struct KSharedMem *s);  // HLE owner fills initial contents
    void *owner;
} KSharedMem;

KSharedMem *kernel_create_shared_memory(uint64_t size, void (*on_map)(KSharedMem *), uint32_t *handle);

typedef struct {
    KObject obj;
    uint64_t addr, size;
} KTransferMem;

extern pthread_mutex_t g_klock;
extern KThread *g_waitlist;

KObject *handle_get(uint32_t h);
uint32_t kernel_new_handle(KObject *o);
void kernel_signal(KObject *o);  // caller holds g_klock
KEvent *kernel_create_event_pair(uint32_t *writable, uint32_t *readable);
KThread *kernel_current_thread(void);
// The current thread goes into the runtime's code, or back into the game's, where it needs its core (kernel.c, "the
// console's cores"); true: it was in ours before
bool kernel_host(bool in);
bool kernel_nested(bool in);  // around the game's code called from ours (guest_call); in: false if it isn't
void kernel_asleep(void);    // it waits for something in the runtime's code: its core is the others' until it's back
void kernel_give_way(void);  // (KThread.give_way: at an indirect call)
void kernel_core_loads(char *out, size_t n);  // who had the console's cores for how many ms since the last call
void kernel_thread_loads(double secs, char *out, size_t n);  // "main 41%, ...": each busy thread since the last call
uint64_t kernel_heap_size(void);  // bytes from HEAP_BASE set by SetHeapSize
extern uint64_t g_system_resource_size;  // main.npdm's (GetInfo 16; runtime/main.c sets it)
