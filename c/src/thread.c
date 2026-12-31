/* A minimal portable parallel-for: POSIX threads or the Win32 API.
 * Copyright (c) 2026 Taiizor. MIT License. */
#include "common.h"

typedef struct { void (*fn)(void *, int); void *ctx; int count, next; } Pool;

#if defined(SCHEAT_NO_THREADS)
int sch_cpu_count(void) { return 1; }
void sch_once(void (*fn)(void)) { static int done; if (!done) { fn(); done = 1; } }
size_t sch_add(size_t *shared, size_t v) { return *shared += v; }
void sch_parallel(int threads, int count, void (*fn)(void *, int), void *ctx) {
    (void)threads;
    for (int i = 0; i < count; i++) fn(ctx, i);
}
#else

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#if !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0601
#endif
#include <windows.h>
typedef HANDLE thread_t;
int sch_cpu_count(void) { SYSTEM_INFO si; GetSystemInfo(&si); return (int)si.dwNumberOfProcessors; }
static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK once_cb(PINIT_ONCE o, PVOID fn, PVOID *c) { (void)o; (void)c; (*(void (**)(void))fn)(); return TRUE; }
void sch_once(void (*fn)(void)) { InitOnceExecuteOnce(&once, once_cb, &fn, NULL); }
static int pool_take(Pool *p) { return (int)InterlockedIncrement((volatile LONG *)&p->next) - 1; }
size_t sch_add(size_t *shared, size_t v) {
    static SRWLOCK lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lock);
    const size_t r = *shared += v;
    ReleaseSRWLockExclusive(&lock);
    return r;
}
static void pool_run(Pool *p) { for (int i; (i = pool_take(p)) < p->count;) p->fn(p->ctx, i); }
static DWORD WINAPI worker(LPVOID v) { pool_run(v); return 0; }
static int start(thread_t *t, Pool *p) { return (*t = CreateThread(NULL, 0, worker, p, 0, NULL)) != NULL; }
static void join(thread_t t) { WaitForSingleObject(t, INFINITE); CloseHandle(t); }
#else
#include <pthread.h>
#include <unistd.h>
typedef pthread_t thread_t;
int sch_cpu_count(void) { long n = sysconf(_SC_NPROCESSORS_ONLN); return n < 1 ? 1 : (int)n; }
static pthread_once_t once = PTHREAD_ONCE_INIT;
void sch_once(void (*fn)(void)) { pthread_once(&once, fn); }
static pthread_mutex_t pool_lock = PTHREAD_MUTEX_INITIALIZER;
static int pool_take(Pool *p) {
    pthread_mutex_lock(&pool_lock);
    int i = p->next++;
    pthread_mutex_unlock(&pool_lock);
    return i;
}
size_t sch_add(size_t *shared, size_t v) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    const size_t r = *shared += v;
    pthread_mutex_unlock(&lock);
    return r;
}
static void pool_run(Pool *p) { for (int i; (i = pool_take(p)) < p->count;) p->fn(p->ctx, i); }
static void *worker(void *v) { pool_run(v); return NULL; }
static int start(thread_t *t, Pool *p) {
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 1u << 20); /* some platforms default to 128 KB or less */
    int ok = !pthread_create(t, &a, worker, p);
    pthread_attr_destroy(&a);
    return ok;
}
static void join(thread_t t) { pthread_join(t, NULL); }
#endif

void sch_parallel(int threads, int count, void (*fn)(void *, int), void *ctx) {
    Pool p = { fn, ctx, count, 0 };
    thread_t th[SCHEAT_MAX_THREADS];
    int n = 0, want = (threads < count ? threads : count) - 1;
    if (want > SCHEAT_MAX_THREADS) want = SCHEAT_MAX_THREADS;
    while (n < want && start(&th[n], &p)) n++; /* fewer threads than asked for is fine */
    pool_run(&p);
    for (int i = 0; i < n; i++) join(th[i]);
}
#endif
