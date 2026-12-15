/* What differs between Linux and the Switch: threads (and pausing them), the guest address window,
 * crash handlers and backtraces. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "host.h"
#include "rt.h"
#include <pthread.h>
#ifdef __SWITCH__
#include <switch.h>
#include <malloc.h>
#include <stdalign.h>
#endif

struct HostThread {
    void (*fn)(void *);
    void *arg;
#ifdef __SWITCH__
    Thread thr;
    Mutex m;
    CondVar cv;
    int wakes, stopped;  /* resumes not yet used up; paused by another thread (svcSetThreadActivity) */
#else
    pthread_t pt;
    int wake[2];
    volatile int pause_balance;
#endif
};

static __thread HostThread *self;
HostThread *host_thread_self(void) { return self; }

#ifdef __SWITCH__
/* ======================================================================== Switch */

static void thread_entry(void *p) {
    self = p;
    self->fn(self->arg);
}

/* Guest threads run at 0x3B, the one priority Horizon time-slices, spread over the three cores the
 * application gets: the game spins on Sleep(0) and on its own flags, and at any other priority a
 * spinning thread keeps its core from everything at or below it. */
static int only_core = -1;

/* The game's CRI audio engine races when its threads run in parallel (the "sound loops forever" bug the
 * PC fix works around by pinning the game to one core): with a core given here, every guest thread,
 * the calling one included, is confined to it. */
void host_use_single_core(int core) {
    only_core = core;
    if (core >= 0) svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
}

HostThread *host_thread_start(void (*fn)(void *), void *arg, size_t stack) {
    static int next_core;
    HostThread *t = calloc(1, sizeof *t);
    t->fn = fn;
    t->arg = arg;
    Result rc = threadCreate(&t->thr, thread_entry, t, NULL, stack, 0x3B, only_core >= 0 ? only_core : next_core++ % 3);
    if (R_FAILED(rc)) rt_fatal("threadCreate: %x", rc);
    threadStart(&t->thr);
    return t;
}

HostThread *host_thread_adopt(void) {
    self = calloc(1, sizeof *self);
    return self;
}

void host_thread_exit(void) { threadExit(); }

/* A resume may land before the pause it answers (SuspendThread counts under a lock, then pauses
 * outside it, and CRI's worker suspends itself while another thread resumes it): it is kept as a
 * wake that the pause then uses up instead of stopping. */
void host_thread_pause(HostThread *t) {
    mutexLock(&t->m);
    if (t == self) {  /* Horizon pauses other threads only: a thread suspending itself waits here */
        while (!t->wakes) condvarWait(&t->cv, &t->m);
        t->wakes--;
    } else if (t->wakes) t->wakes--;
    else if (t->thr.handle) {
        t->stopped = 1;
        svcSetThreadActivity(t->thr.handle, ThreadActivity_Paused);
    }
    mutexUnlock(&t->m);
}

void host_thread_resume(HostThread *t) {
    mutexLock(&t->m);
    if (t->stopped) {
        t->stopped = 0;
        svcSetThreadActivity(t->thr.handle, ThreadActivity_Runnable);
    } else {
        t->wakes++;
        condvarWakeOne(&t->cv);
    }
    mutexUnlock(&t->m);
}

/* ---- the guest window: 4 GB of address space, memory mapped in as the guest needs it ----
 * Heap memory is aliased as code memory (svcMapProcessCodeMemory), which may then be mapped at any
 * address of the window (svcMapProcessMemory); the same sequence the NFSMW port uses. */
#define WINDOW (1ull << 32)
#define CHUNK_ALIGN 0x200000u
static uint8_t *window;

static Handle proc(void) { return envGetOwnProcessHandle(); }

void *host_arena_reserve(void) {
    virtmemLock();
    window = virtmemFindAslr(WINDOW, CHUNK_ALIGN);
    if (window) virtmemAddReservation(window, WINDOW);
    virtmemUnlock();
    if (!window) rt_fatal("cannot reserve the guest window");
    return window;
}

void host_arena_decommit(uint32_t va, uint32_t len) { (void)va; (void)len; }

void host_arena_commit(uint32_t va, uint32_t len) {
    uint32_t lo = va & ~0xFFFu, hi = (va + len + 0xFFFu) & ~0xFFFu;
    size_t n = hi - lo, align = (n >= CHUNK_ALIGN && !(lo & (CHUNK_ALIGN - 1))) ? CHUNK_ALIGN : 0x1000;
    void *backing = memalign(align, n);
    if (!backing) rt_fatal("out of memory committing %u KB of guest memory", (unsigned)(n >> 10));
    memset(backing, 0, n);
    virtmemLock();
    void *shadow = virtmemFindCodeMemory(n, align);
    Result rc = shadow ? svcMapProcessCodeMemory(proc(), (u64)shadow, (u64)backing, n) : MAKERESULT(Module_Libnx, 1);
    virtmemUnlock();
    if (R_SUCCEEDED(rc)) rc = svcSetProcessMemoryPermission(proc(), (u64)shadow, n, Perm_Rw);
    if (R_SUCCEEDED(rc)) rc = svcMapProcessMemory(window + lo, proc(), (u64)shadow, n);
    if (R_FAILED(rc)) rt_fatal("mapping guest memory %08X+%X failed: %x", lo, (unsigned)n, rc);
}

/* libnx calls this for any CPU exception in the process. The log gets pc/lr relative to main(), so
 * they can be looked up in the ELF (addr2line -e build/switch/sh2.elf) with main's link address. */
static void (*crash_cb)(uintptr_t);
alignas(16) u8 __nx_exception_stack[0x10000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);
extern int main(int, char **);

void __libnx_exception_handler(ThreadExceptionDump *ctx) {
    FILE *f = fopen("sh2-crash.log", "w");
    if (f) {
        fprintf(f, "exception %u: pc main+%llX lr main+%llX far %llX\n", ctx->error_desc,
                (unsigned long long)(ctx->pc.x - (u64)main), (unsigned long long)(ctx->lr.x - (u64)main),
                (unsigned long long)ctx->far.x);
        fclose(f);
    }
    if (crash_cb) crash_cb(ctx->far.x);  /* rt_fatal appends the guest view and exits */
}

void host_crash_handlers(void (*on_crash)(uintptr_t addr)) { crash_cb = on_crash; }
void host_backtrace(int fd) { (void)fd; }

int host_console_docked(void) { return appletGetOperationMode() == AppletOperationMode_Console; }
void host_pause_defer(int delta) { (void)delta; }

#else
/* ======================================================================== Linux */
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sched.h>
#include <sys/mman.h>
#include <execinfo.h>

/* SIGUSR2 parks a thread in this handler until host_thread_resume drops pause_balance <= 0
 * and writes a byte to its pipe. Tracking pause_balance atomically makes parking immune to
 * SIGUSR2 coalescing in the Linux kernel and handles resumes arriving before their pause.
 * Deferring while holding host locks prevents async SIGUSR2 from parking inside libc/pthread locks. */
static __thread int pause_defer;
static __thread volatile sig_atomic_t pause_pending;
static void park_self(void) {
    char c;
    while (self && __atomic_load_n(&self->pause_balance, __ATOMIC_ACQUIRE) > 0) {
        if (read(self->wake[0], &c, 1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
    }
}
static void on_pause(int sig) {
    (void)sig;
    if (pause_defer) { pause_pending = 1; return; }
    park_self();
}
void host_pause_defer(int delta) {
    pause_defer += delta;
    __asm__ volatile("" ::: "memory");
    if (pause_defer == 0 && pause_pending) {
        pause_pending = 0;
        park_self();
    }
}

static void alt_stack(void);
static int linux_only_core = -1;
static void apply_core_affinity(int core) {
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (core == 0 && ncpu >= 4) core = (int)(ncpu - 1);  /* keep guest workers off core 0 (main/IRQs) */
    if (core < 0 || core >= CPU_SETSIZE) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
}
void host_use_single_core(int core) {
    if (getenv("SH2_NO_SINGLE_CORE")) { linux_only_core = -1; return; }
    if (getenv("SH2_SINGLE_CORE")) core = atoi(getenv("SH2_SINGLE_CORE"));
    linux_only_core = core;
    /* Only pin the main/calling thread if explicitly requested: pinning main before
     * SDL/EGL init forces all Mali GLES driver threads onto the same single core. */
    if (core >= 0 && getenv("SH2_PIN_MAIN")) apply_core_affinity(core);
}
int host_console_docked(void) {
    if (getenv("SH2_DOCKED")) return 1;
    if (getenv("SH2_HANDHELD")) return 0;
#if defined(__aarch64__) || defined(__arm__)
    return 0; /* Handheld by default on ARM Linux / R36S */
#else
    return 1;
#endif
}

static void *thread_entry(void *p) {
    self = p;
    if (linux_only_core >= 0) apply_core_affinity(linux_only_core);
    alt_stack();
    self->fn(self->arg);
    return NULL;
}

static HostThread *new_thread(void) {
    HostThread *t = calloc(1, sizeof *t);
    if (pipe(t->wake)) rt_fatal("pipe");
    fcntl(t->wake[1], F_SETFL, O_NONBLOCK);
    static int installed;
    if (!installed++) {
        struct sigaction sa = {.sa_handler = on_pause, .sa_flags = SA_RESTART};
        sigaction(SIGUSR2, &sa, NULL);
    }
    return t;
}

HostThread *host_thread_start(void (*fn)(void *), void *arg, size_t stack) {
    HostThread *t = new_thread();
    t->fn = fn;
    t->arg = arg;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, stack);
    if (pthread_create(&t->pt, &a, thread_entry, t)) rt_fatal("pthread_create failed");
    pthread_detach(t->pt);
    return t;
}

HostThread *host_thread_adopt(void) {
    self = new_thread();
    self->pt = pthread_self();
    return self;
}

void host_thread_exit(void) { pthread_exit(NULL); }

void host_thread_pause(HostThread *t) {
    if (__atomic_add_fetch(&t->pause_balance, 1, __ATOMIC_SEQ_CST) > 0) {
        if (t == self) park_self();
        else pthread_kill(t->pt, SIGUSR2);
    }
}

void host_thread_resume(HostThread *t) {
    if (__atomic_sub_fetch(&t->pause_balance, 1, __ATOMIC_SEQ_CST) <= 0) {
        if (write(t->wake[1], "", 1) < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
            rt_log("resume: wake failed");
    }
}

void host_thread_signal(HostThread *t, int sig) { pthread_kill(t->pt, sig); }

void *host_arena_reserve(void) {
    void *p = mmap(NULL, 1ull << 32, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) rt_fatal("cannot reserve the 4 GB guest arena");
    return p;
}

void host_arena_commit(uint32_t va, uint32_t len) {
    uintptr_t lo = va & ~0xFFFu, hi = ((uintptr_t)va + len + 0xFFF) & ~(uintptr_t)0xFFF;
    if (mprotect((uint8_t *)g_xbox_mem_offset + lo, hi - lo, PROT_READ | PROT_WRITE))
        rt_fatal("cannot commit guest memory %08X", va);
}

void host_arena_decommit(uint32_t va, uint32_t len) {
    uintptr_t lo = ((uintptr_t)va + 0xFFFu) & ~(uintptr_t)0xFFF;
    uintptr_t hi = ((uintptr_t)va + len) & ~(uintptr_t)0xFFF;
    if (hi > lo)
        madvise((uint8_t *)g_xbox_mem_offset + lo, hi - lo, MADV_DONTNEED);
}

static void (*crash_cb)(uintptr_t);
static void on_signal(int sig, siginfo_t *si, void *uc) {
    (void)sig;
    (void)uc;
    crash_cb((uintptr_t)si->si_addr);
}

/* Each thread gets an alternate signal stack, so a stack overflow still reaches the handler. */
static void alt_stack(void) {
    stack_t ss = {.ss_sp = malloc(1 << 16), .ss_size = 1 << 16};
    sigaltstack(&ss, NULL);
}

void host_crash_handlers(void (*on_crash)(uintptr_t addr)) {
    crash_cb = on_crash;
    alt_stack();
    struct sigaction sa = {.sa_sigaction = on_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);  /* glibc's heap checks (double free...) end here */
}

void host_backtrace(int fd) {
    void *bt[48];
    backtrace_symbols_fd(bt, backtrace(bt, 48), fd);
}
#endif
