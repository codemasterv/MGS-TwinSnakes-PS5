/* MGS_PROF=<file>: a sampling profiler for the host's own threads.
 *
 * gdb's attach-and-backtrace stops every thread for a long time, and the
 * render thread was mostly caught waiting for the game thread it had just
 * been stopped with. This samples only threads that are using the CPU
 * (ITIMER_PROF counts process CPU time) and records the interrupted pc and
 * the thread, written at exit with /proc/self/maps for tools to resolve. */
#define _GNU_SOURCE
#if defined(__linux__)
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <pthread.h>
#include <dirent.h>
#include <time.h>

#define PROF_MAX (1u << 20)
static uint64_t* s_pc;
static uint32_t* s_tid;
static volatile unsigned s_n;
static const char* s_path;
/* The maps as they were once everything was loaded: at exit the module has
 * been unloaded already. Taken (and retaken) by a small thread. */
static char s_maps[1u << 18];
static char s_names[8192];
static void* maps_thread(void* u)
{
    (void)u;
    for (;;) {
        static char tmp[1u << 18];
        FILE* m;
        size_t n;
        sleep(10);
        m = fopen("/proc/self/maps", "r");
        if (!m) continue;
        n = fread(tmp, 1, sizeof tmp - 1u, m);
        fclose(m);
        tmp[n] = 0;
        if (strstr(tmp, "recomp")) memcpy(s_maps, tmp, n + 1u);
        {   DIR* d = opendir("/proc/self/task");
            struct dirent* de;
            size_t at = 0;
            while (d && (de = readdir(d)) != NULL) {
                char pth[300], nm[64] = "";
                FILE* t;
                if (de->d_name[0] == '.') continue;
                snprintf(pth, sizeof pth, "/proc/self/task/%s/comm", de->d_name);
                t = fopen(pth, "r");
                if (t) { if (!fgets(nm, sizeof nm, t)) nm[0] = 0; fclose(t); }
                at += (size_t)snprintf(s_names + at, sizeof s_names - at, "T %s %s", de->d_name, nm);
                if (at > sizeof s_names - 128u) break;
            }
            if (d) closedir(d);
        }
    }
    return NULL;
}

static void on_prof(int sig, siginfo_t* si, void* uc_)
{
    ucontext_t* uc = (ucontext_t*)uc_;
    unsigned i;
    (void)sig; (void)si;
    i = __atomic_fetch_add(&s_n, 1u, __ATOMIC_RELAXED);
    if (i >= PROF_MAX) return;
#if defined(__x86_64__)
    s_pc[i] = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
#else
    s_pc[i] = 0;
#endif
    s_tid[i] = (uint32_t)syscall(SYS_gettid);
}

static void prof_dump(void)
{
    FILE* f;
    FILE* m;
    char line[512];
    unsigned i, n = s_n < PROF_MAX ? s_n : PROF_MAX;
    if (!s_path) return;
    f = fopen(s_path, "w");
    if (!f) return;
    if (s_maps[0]) {
        const char* p = s_maps;
        while (*p) {
            const char* e = strchr(p, '\n');
            size_t len = e ? (size_t)(e - p) : strlen(p);
            fprintf(f, "M %.*s\n", (int)len, p);
            p += len + (e ? 1u : 0u);
        }
    } else {
        m = fopen("/proc/self/maps", "r");
        while (m && fgets(line, sizeof line, m)) fprintf(f, "M %s", line);
        if (m) fclose(m);
    }
    for (i = 0; i < n; ++i) fprintf(f, "S %u %llx\n", s_tid[i], (unsigned long long)s_pc[i]);
    fputs(s_names, f);
    if (0) {   /* thread names */
        FILE* t;
        char p[64];
        unsigned k, seen[64], ns = 0;
        for (i = 0; i < n && ns < 64u; ++i) {
            for (k = 0; k < ns; ++k) if (seen[k] == s_tid[i]) break;
            if (k < ns) continue;
            seen[ns++] = s_tid[i];
            snprintf(p, sizeof p, "/proc/self/task/%u/comm", s_tid[i]);
            t = fopen(p, "r");
            if (t && fgets(line, sizeof line, t)) fprintf(f, "T %u %s", s_tid[i], line);
            if (t) fclose(t);
        }
    }
    fclose(f);
}

/* Each thread to be sampled calls this: a timer on ITS OWN cpu time that
 * signals it alone (SDL threads block SIGPROF, process timers miss them). */
void mgs_prof_thread(void);
void mgs_prof_thread(void)
{
    timer_t tm;
    struct sigevent ev;
    struct itimerspec its;
    sigset_t set;
    clockid_t clk;
    if (!s_path) return;
    sigemptyset(&set); sigaddset(&set, SIGPROF);
    pthread_sigmask(SIG_UNBLOCK, &set, NULL);
    if (pthread_getcpuclockid(pthread_self(), &clk) != 0) return;
    memset(&ev, 0, sizeof ev);
    ev.sigev_notify = SIGEV_THREAD_ID;
    ev.sigev_signo = SIGPROF;
    ev._sigev_un._tid = (pid_t)syscall(SYS_gettid);
    if (timer_create(clk, &ev, &tm) != 0) return;
    its.it_interval.tv_sec = 0; its.it_interval.tv_nsec = 1000000;
    its.it_value = its.it_interval;
    timer_settime(tm, 0, &its, NULL);
}

void mgs_prof_start(void);
void mgs_prof_start(void)
{
    struct sigaction sa;
    struct itimerval it;
    s_path = getenv("MGS_PROF");
    if (!s_path || !*s_path) { s_path = NULL; return; }
    s_pc = (uint64_t*)malloc(sizeof *s_pc * PROF_MAX);
    s_tid = (uint32_t*)malloc(sizeof *s_tid * PROF_MAX);
    if (!s_pc || !s_tid) { s_path = NULL; return; }
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_prof;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGPROF, &sa, NULL);
    it.it_interval.tv_sec = 0; it.it_interval.tv_usec = 1000;
    it.it_value = it.it_interval;
    setitimer(ITIMER_PROF, &it, NULL);
    atexit(prof_dump);
    {   pthread_t th; pthread_create(&th, NULL, maps_thread, NULL); pthread_detach(th); }
    it.it_value.tv_usec = 0; it.it_interval.tv_usec = 0;
    setitimer(ITIMER_PROF, &it, NULL);      /* per thread instead: */
    mgs_prof_thread();
    fprintf(stderr, "[prof] sampling to %s\n", s_path);
}

__attribute__((constructor)) static void prof_auto(void) { mgs_prof_start(); }

/* Write what has been gathered now (timeouts end the process by signal). */
void mgs_prof_dump_now(void);
void mgs_prof_dump_now(void) { prof_dump(); }
#else
void mgs_prof_thread(void);
void mgs_prof_thread(void) {}
void mgs_prof_start(void);
void mgs_prof_start(void) {}
void mgs_prof_dump_now(void);
void mgs_prof_dump_now(void) {}
#endif
