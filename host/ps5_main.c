/* PS5 entry point (homebrew, payload SDK). Built only for __PROSPERO__.
 *
 * The console starts the title with no arguments, and a title may not chdir,
 * so every path is made absolute here before the ordinary host main runs.
 *
 * The title folder (PPSA42069, seen as /app0) holds:
 *   twin-snakes/<any>.iso     the two discs, .iso or .gcm, any names: the disc
 *                             number is read from each image's header
 *   twin-snakes/env.txt       optional KEY=VALUE lines (MGS_* switches)
 * and the program writes, beside them when the folder is writable, else in
 * /data/twin-snakes:
 *   log.txt                   this run's output
 *   saves/slot_a.raw          memory card A
 *   twin-snakes/settings.ini  settings
 */
#if defined(__PROSPERO__)
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <ps5platform/klog.h>

int sceSystemServiceHideSplashScreen(void);
int sceSystemServiceLoadExec(const char* path, const char* const* argv);
int sceKernelUsleep(uint32_t microseconds);
extern FILE* __stderrp;

int mgs_host_main(int argc, char** argv);

/* SDL's process API refers to these; no system module exports them to a
 * title, and nothing here starts a process. */
#include <errno.h>
pid_t setsid(void) { errno = ENOSYS; return -1; }
pid_t vfork(void) { errno = ENOSYS; return -1; }

/* Returning from main or calling exit() is reported as a crash; the title
 * asks the shell to close it and waits. The CRT calls this after main. */
void catchReturnFromMain(int status)
{
    printf("[ps5] exit status %d: asking the shell to close the title\n", status);
    fflush(NULL);
    (void)sceSystemServiceLoadExec("exit", NULL);
    for (;;) sceKernelUsleep(100000);
}

static int has_file(const char* p)
{
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static int is_disc_name(const char* n)
{
    size_t l = strlen(n);
    return (l > 4 && (!strcasecmp(n + l - 4, ".iso") || !strcasecmp(n + l - 4, ".gcm"))) ||
           (l > 7 && !strcmp(n + l - 7, ".part00"));
}

/* Disc 1 and disc 2 by the number in each image's header (offset 6). */
static void find_discs(const char* root, char* d1, char* d2, size_t n)
{
    DIR* d = opendir(root);
    struct dirent* e;
    d1[0] = d2[0] = '\0';
    if (!d) return;
    while ((e = readdir(d)) != NULL) {
        char p[512];
        unsigned char h[8];
        FILE* f;
        if (!is_disc_name(e->d_name)) continue;
        snprintf(p, sizeof p, "%s/%s", root, e->d_name);
        if (!(f = fopen(p, "rb"))) continue;
        if (fread(h, 1, sizeof h, f) == sizeof h && !memcmp(h, "GGS", 3)) {
            char* slot = h[6] == 0 ? d1 : h[6] == 1 ? d2 : NULL;
            if (slot && !slot[0]) snprintf(slot, n, "%s", p);
            printf("[ps5] %s: %.6s disc %u\n", p, (const char*)h, h[6] + 1u);
        } else {
            printf("[ps5] %s: not a Twin Snakes disc, ignored\n", p);
        }
        fclose(f);
    }
    closedir(d);
}

static void load_env(const char* path)
{
    char line[512];
    FILE* f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char* eq;
        line[strcspn(line, "\r\n")] = '\0';
        if (!line[0] || line[0] == '#' || !(eq = strchr(line, '='))) continue;
        *eq = '\0';
        setenv(line, eq + 1, 1);
        printf("[ps5] env %s=%s (%s)\n", line, eq + 1, path);
    }
    fclose(f);
}

int main(int argc, char** argv)
{
    static char root[128], wroot[128], disc1[512], disc2[512], path[512];
    static char* args[8];
    int n = 0;
    FILE* lf;
    (void)argc; (void)argv;

    (void)ps5_klog_capture_stderr("[twin-snakes] ");
    (void)sceSystemServiceHideSplashScreen();

    snprintf(root, sizeof root, "/app0/twin-snakes");
    snprintf(wroot, sizeof wroot, "%s", root);
    snprintf(path, sizeof path, "%s/log.txt", wroot);
    if (!(lf = freopen(path, "w", stdout))) {
        snprintf(wroot, sizeof wroot, "/data/twin-snakes");
        mkdir("/data", 0777);
        mkdir(wroot, 0777);
        snprintf(path, sizeof path, "%s/log.txt", wroot);
        lf = freopen(path, "w", stdout);
    }
    if (lf) {
        setvbuf(stdout, NULL, _IOLBF, 0);
        dup2(fileno(stdout), 2);
        __stderrp = stdout;
    }
    printf("[ps5] Metal Gear Solid: The Twin Snakes - discs in %s, writes to %s\n", root, wroot);
    /* Which build this is, so a log says whether the eboot was replaced. */
    printf("[ps5] build 2026-12-02g (L1 = Z, first-person invert Y, rumble, notices, controller port, disc 2)\n");

    load_env("/app0/twin-snakes/env.txt");
    if (strcmp(wroot, root)) {
        snprintf(path, sizeof path, "%s/env.txt", wroot);
        load_env(path);
    }

    /* Saves and settings in the write folder. */
    snprintf(path, sizeof path, "%s/saves", wroot);
    mkdir(path, 0777);
    snprintf(path, sizeof path, "%s/saves/slot_a.raw", wroot);
    if (!getenv("MGS_CARD_PATH")) setenv("MGS_CARD_PATH", path, 1);
    if (!getenv("XDG_CONFIG_HOME")) setenv("XDG_CONFIG_HOME", wroot, 1);
    /* Texture packs (Dolphin's format): their GGSEA4 folder in "textures"
     * next to the discs. */
    if (!getenv("MGS_TEXTURES_DIR")) {
        char td[512];
        snprintf(td, sizeof td, "%s/textures", root);
        setenv("MGS_TEXTURES_DIR", td, 1);
    }
    if (!getenv("HOME")) setenv("HOME", wroot, 1);
    /* SDL's own messages in the log: why a GPU device was or was not made. */
    if (!getenv("SDL_LOGGING"))
        setenv("SDL_LOGGING", "app=info,gpu=debug,render=info,video=info,assert=warn,*=error", 1);
    snprintf(path, sizeof path, "%s/twin-snakes", wroot);
    mkdir(path, 0777);

    find_discs(root, disc1, disc2, sizeof disc1);
    if (!disc1[0] && strcmp(wroot, root)) find_discs(wroot, disc1, disc2, sizeof disc1);
    if (!disc1[0]) {
        printf("[ps5] no disc 1 found: put your Twin Snakes disc images (.iso) in %s\n", root);
        fflush(NULL);
    }

    args[n++] = (char*)"/app0/eboot.bin";
    args[n++] = (char*)"--play";
    if (disc1[0]) { args[n++] = (char*)"--disc1"; args[n++] = disc1; }
    if (disc2[0]) { args[n++] = (char*)"--disc2"; args[n++] = disc2; }
    args[n] = NULL;
    return mgs_host_main(n, args);
}
#endif
