/**
 * Vexx - Recompiled: Linux entry point (R36S and other Linux devices).
 *
 * The POSIX counterpart of main.c, with the same start-up order:
 *   find the game files, load default.xbe, map the Xbox memory layout,
 *   bring up the APU and USB models, the kernel replacement and the kernel
 *   bridge, set the guest stack, build the dispatch table, start the
 *   watchdog, install the GLES renderer, and call the recompiled entry point.
 *
 * Differences from the Windows build:
 *   - A SIGSEGV/SIGBUS handler stands in for the vectored exception handler.
 *     Trapped hardware registers (APU, AC'97, USB) are serviced through
 *     xbox_PosixMmioFault, which decodes the faulting instruction on arm64.
 *   - No dbghelp: a crash prints the guest registers and the guest return
 *     addresses found on the guest stack. Build with symbols and use
 *     addr2line on the host address for the native side.
 *   - Logging goes to vexx_log.txt beside the executable unless stderr is a
 *     terminal, because PortMaster launches without one.
 *
 * Game files are never shipped: the player supplies their own disc.
 */
#if !defined(_WIN32)

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <limits.h>
#include <pthread.h>
#include <semaphore.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/statfs.h>
#include <errno.h>
#include <time.h>
#include <sys/utsname.h>
#include <SDL.h>

#include <xbox/xboxrecomp.h>

#define VEXX_ENTRY_POINT 0x00111224

#ifndef RECOMP_FIXED_REGS   /* else recomp_host_regs.h has them */
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
#endif
extern ptrdiff_t g_xbox_mem_offset;
extern uint32_t g_xbox_code_lo, g_xbox_code_hi;

extern void xbe_entry_point(void);
extern int recomp_dispatch_init(void);   /* generated (recomp_dispatch.c) */

extern MCPXAPUState *mcpx_apu_init_standalone(uint8_t *ram_ptr);
extern MCPXAPUState *g_apu_state;

/* Tried in order; the first that holds default.xbe wins. Relative entries
 * are resolved against the executable's folder. */
static const char *const k_game_dir_candidates[] = {
    "Vexx",
    "game",
    "../../../xboxrecomp/game_files",
};

static char s_exe_dir[PATH_MAX];
static char s_game_dir[PATH_MAX];
static char s_xbe_path[PATH_MAX + 16];

static void init_exe_dir(void)
{
    ssize_t n = readlink("/proc/self/exe", s_exe_dir, sizeof s_exe_dir - 1);
    char *slash;
    if (n <= 0) {
        if (!getcwd(s_exe_dir, sizeof s_exe_dir)) strcpy(s_exe_dir, ".");
        return;
    }
    s_exe_dir[n] = '\0';
    slash = strrchr(s_exe_dir, '/');
    if (slash) *slash = '\0';
}

static bool try_game_dir(const char *dir, char *out)
{
    char joined[PATH_MAX + 256], full[PATH_MAX], xbe[PATH_MAX + 16];
    struct stat st;

    if (!dir || !*dir) return false;
    if (strlen(dir) > 255) return false;
    if (dir[0] == '/') snprintf(joined, sizeof joined, "%s", dir);
    else snprintf(joined, sizeof joined, "%s/%s", s_exe_dir, dir);
    if (!realpath(joined, full)) return false;
    snprintf(xbe, sizeof xbe, "%s/default.xbe", full);
    if (stat(xbe, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    snprintf(out, PATH_MAX, "%s", full);
    return true;
}

static bool find_game_dir(void)
{
    const char *env = getenv("VEXX_GAME_DIR");
    size_t i;

    if (env && try_game_dir(env, s_game_dir)) goto found;
    for (i = 0; i < sizeof k_game_dir_candidates / sizeof k_game_dir_candidates[0]; i++)
        if (try_game_dir(k_game_dir_candidates[i], s_game_dir)) goto found;
    return false;
found:
    snprintf(s_xbe_path, sizeof s_xbe_path, "%s/default.xbe", s_game_dir);
    return true;
}

/* for the level list in the settings menu */
const char *vexx_game_dir(void) { return s_game_dir; }

static void init_logging(void)
{
    char log_path[PATH_MAX + 32];
    if (isatty(STDERR_FILENO) || getenv("VEXX_LOG_STDERR")) return;
    snprintf(log_path, sizeof log_path, "%s/vexx_log.txt", s_exe_dir);
    if (freopen(log_path, "w", stdout) && !freopen(log_path, "a", stderr))
        return;
}

/* Same defaults as the Windows build; anything already set wins. */
static void set_default_env(void)
{
    static const char *const k_defaults[][2] = {
        { "RECOMP_PB_EXEC",    "1" },
        { "RECOMP_VBLANK",     "paced" },
        { "RECOMP_AC97_READY", "1" },
        { "RECOMP_USB",        "1" },
        { "RECOMP_KEYBOARD",   "1" },
        /* Keeps DPCs and raised threads from running beside each other: without
         * it the game sometimes crashes in DirectSound's DoWork (docs/status.md). */
        { "RECOMP_DISPATCH_GATE", "1" },
        /* Memory the game frees is used again. Off, as the toolkit has it, the
         * 64 MB of contiguous memory drained a little with every level loaded,
         * and after some ten the game stopped at "There's a problem with the
         * disc you're using" (docs/status.md). */
        { "RECOMP_CONTIG_RECLAIM", "1" },
        /* The same for the ordinary heap: 32 of its 48 MB are the game's own arenas,
         * and level buffers broke up the rest until a load stopped for good. */
        { "RECOMP_HEAP_RECLAIM", "1" },
        /* The executor's report is hundreds of lines, written on the thread
         * that draws: hourly instead of every 10 s. */
        { "RECOMP_PB_REPORT_MS", "3600000" },
        /* The GPU thread sleeps this long when it has nothing to do instead of
         * spinning: a quarter of a handheld's CPU otherwise. */
        { "RECOMP_GPU_NAP_US", "100" },
        /* No log line for each file read and every 200 draws: thousands a
         * minute, written to the SD card. */
        { "RECOMP_LOG_BRIEF", "1" },
        /* 3D sounds by delay and level alone. The full head filter is 31 taps
         * an ear per voice, most of a slow core in a busy scene. "1": all of it. */
        { "RECOMP_APU_HRTF", "simple" },
    };
    size_t i;
    if (getenv("VEXX_NO_DEFAULTS")) return;
    for (i = 0; i < sizeof k_defaults / sizeof k_defaults[0]; i++)
        setenv(k_defaults[i][0], k_defaults[i][1], 0);
}

static void *log_flush_thread(void *unused)
{
    struct timespec ts = { 0, 250 * 1000 * 1000 };
    (void)unused;
    for (;;) {
        nanosleep(&ts, NULL);
        fflush(stdout);
        fflush(stderr);
    }
    return NULL;
}

/* What the first run on a new device needs to tell us: the system, how much
 * memory is free, the CPU count, the SDL in use and the settings in effect. */
static void log_system(void)
{
    static const char *const k_vars[] = {
        "RECOMP_PB_EXEC", "RECOMP_VBLANK", "RECOMP_AC97_READY", "RECOMP_USB",
        "RECOMP_KEYBOARD", "VEXX_GPU", "VEXX_GAME_DIR", "VEXX_CONFIG_DIR",
        "SDL_VIDEODRIVER", "SDL_GAMECONTROLLERCONFIG",
    };
    struct utsname u;
    SDL_version linked;
    char line[256];
    long mem_total = -1, mem_avail = -1;
    FILE *f;
    size_t i;

    /* The installer leaves the version beside the program. */
    snprintf(line, sizeof line, "%s/VERSION", s_exe_dir);
    f = fopen(line, "r");
    if (f) {
        if (fgets(line, sizeof line, f))
            printf("[SYS] Vexx - Recompiled %.*s\n", (int)strcspn(line, "\r\n"), line);
        fclose(f);
    }
    if (uname(&u) == 0)
        printf("[SYS] %s %s %s\n", u.sysname, u.release, u.machine);
    f = fopen("/etc/os-release", "r");
    if (f) {
        while (fgets(line, sizeof line, f))
            if (!strncmp(line, "PRETTY_NAME=", 12)) {
                const char *name = line + 12 + (line[12] == '"');
                printf("[SYS] %.*s\n", (int)strcspn(name, "\"\r\n"), name);
            }
        fclose(f);
    }
    f = fopen("/proc/meminfo", "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            sscanf(line, "MemTotal: %ld kB", &mem_total);
            sscanf(line, "MemAvailable: %ld kB", &mem_avail);
        }
        fclose(f);
    }
    printf("[SYS] memory %ld MB total, %ld MB available; %ld CPUs online\n",
           mem_total / 1024, mem_avail / 1024, sysconf(_SC_NPROCESSORS_ONLN));
    SDL_GetVersion(&linked);
    printf("[SYS] SDL %d.%d.%d\n", linked.major, linked.minor, linked.patch);
    for (i = 0; i < sizeof k_vars / sizeof k_vars[0]; i++) {
        const char *v = getenv(k_vars[i]);
        if (!v) continue;
        if (!strcmp(k_vars[i], "SDL_GAMECONTROLLERCONFIG"))
            printf("[SYS] %s is set (%zu characters)\n", k_vars[i], strlen(v));
        else
            printf("[SYS] %s=%s\n", k_vars[i], v);
    }
}

/* ---- crash handler -------------------------------------------------------- */

static struct sigaction s_prev_segv, s_prev_bus;

/* Only async-signal-safe output in here: snprintf into a buffer + write(2). */
static void crash_write(const char *s)
{
    ssize_t r = write(STDERR_FILENO, s, strlen(s));
    (void)r;
}

static void crash_report(int sig, uintptr_t fault)
{
    char line[192];
    uintptr_t base = (uintptr_t)g_xbox_mem_offset;
    int shown = 0, i;

    fflush(stdout);
    fflush(stderr);
    snprintf(line, sizeof line, "\n=== CRASH: signal %d at host address %p ===\n",
             sig, (void *)fault);
    crash_write(line);
    if (base && fault >= base && fault < base + 0x10000000u) {
        snprintf(line, sizeof line, "  Xbox VA: 0x%08X\n", (unsigned)(fault - base));
        crash_write(line);
    }
    snprintf(line, sizeof line,
             "  EAX=%08X ECX=%08X EDX=%08X EBX=%08X ESP=%08X ESI=%08X EDI=%08X\n",
             g_eax, g_ecx, g_edx, g_ebx, g_esp, g_esi, g_edi);
    crash_write(line);
    if (base && g_esp) {
        const uint32_t *sp = (const uint32_t *)(base + g_esp);
        crash_write("  Guest return addresses on the stack:\n");
        for (i = 0; i < 256 && shown < 16; i++) {
            uint32_t v = sp[i];
            if (v > g_xbox_code_lo && v < g_xbox_code_hi) {
                snprintf(line, sizeof line, "    [esp+0x%03X] 0x%08X\n", i * 4, v);
                crash_write(line);
                shown++;
            }
        }
    }
}

static void fault_handler(int sig, siginfo_t *si, void *ucv)
{
    uintptr_t fault = (uintptr_t)si->si_addr;
    struct sigaction *prev = sig == SIGBUS ? &s_prev_bus : &s_prev_segv;

    /* Trapped hardware registers: emulate the access and resume. */
    if (xbox_PosixMmioFault(ucv, fault))
        return;
    /* Anything else installed before us (none today) gets its turn. */
    if ((prev->sa_flags & SA_SIGINFO) && prev->sa_sigaction) {
        prev->sa_sigaction(sig, si, ucv);
        return;
    }
    crash_report(sig, fault);
    signal(sig, SIG_DFL);
    raise(sig);
}

/* Installed before the toolkit's own handlers (the debug watch chains to
 * whatever was there), so a trapped register is serviced first. */
static void install_fault_handler(void)
{
    struct sigaction sa;
    static uint8_t alt_stack[64 * 1024];
    stack_t ss;

    ss.ss_sp = alt_stack;
    ss.ss_size = sizeof alt_stack;
    ss.ss_flags = 0;
    sigaltstack(&ss, NULL);

    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = fault_handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &s_prev_segv);
    sigaction(SIGBUS, &sa, &s_prev_bus);
}

/* Leaving. The game may be in the middle of a save, so the program ends once
 * it has not changed a file for a second (6 s at most), and what it wrote is
 * put on the disk first. A thread of its own does the waiting: the game has to
 * keep running meanwhile. */
#define QUIT_QUIET_MS 1000
#define QUIT_LIMIT_MS 6000
static sem_t s_quit_sem;
static volatile sig_atomic_t s_quit_ready, s_quit_asked;

static void *quit_thread(void *unused)
{
    extern uint32_t xbox_FileQuietMs(void);
    int waited = 0;
    (void)unused;
    while (sem_wait(&s_quit_sem) != 0) { }
    while (xbox_FileQuietMs() < QUIT_QUIET_MS && waited < QUIT_LIMIT_MS) {
        usleep(20000);
        waited += 20;
    }
    sync();
    _exit(0);
    return NULL;
}

/* Only async-signal-safe calls in here: the signal handler uses it. A second
 * request does not wait. */
void vexx_quit_request(void)
{
    if (s_quit_ready && !s_quit_asked) {
        s_quit_asked = 1;
        sem_post(&s_quit_sem);
        return;
    }
    sync();
    _exit(0);
}

/* A shutdown asked for from outside: the firmware's power menu, PortMaster
 * stopping the port, Ctrl+C. */
static void quit_handler(int sig)
{
    static const char msg[] = "\n[BOOT] asked to stop: saving and exiting\n";
    ssize_t r = write(STDERR_FILENO, msg, sizeof msg - 1);
    (void)r;
    (void)sig;
    vexx_quit_request();
}

static void install_quit_handler(void)
{
    struct sigaction sa;
    pthread_t th;
    if (sem_init(&s_quit_sem, 0, 0) == 0 && pthread_create(&th, NULL, quit_thread, NULL) == 0) {
        pthread_detach(th);
        s_quit_ready = 1;
    }
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = quit_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
}

/* ---- Save locations ------------------------------------------------------- */

/* The kernel keeps two kinds of files:
 *   - the title's saves (UDATA, TDATA, its cache): small files, which go to
 *     RECOMP_SAVE_DIR when it is set (the launcher points it at the SD card);
 *   - the Xbox hard disk partition images (Partition0-5.img): sparse files
 *     several GB long that stay almost empty. On FAT or exFAT a sparse file
 *     is written out in full, so those belong on a Linux file system.
 * VEXX_SYSTEM_DIR picks the folder for the second kind; unset, the kernel
 * uses $XDG_DATA_HOME/xboxrecomp (or ~/.local/share/xboxrecomp). */
static bool mkdir_p(const char *path)
{
    char buf[PATH_MAX];
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof buf) return false;
    memcpy(buf, path, n + 1);
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(buf, 0755) != 0 && errno != EEXIST) return false;
        *p = '/';
    }
    return mkdir(buf, 0755) == 0 || errno == EEXIST;
}

static const char *fs_name(const char *path)
{
    struct statfs st;
    if (statfs(path, &st) != 0) return NULL;
    switch ((unsigned long)st.f_type) {
    case 0x4d44UL:     return "FAT";
    case 0x2011BAB0UL: return "exFAT";
    case 0x65735546UL: return "FUSE (exFAT or NTFS)";
    case 0x5346544eUL: return "NTFS";
    default:           return NULL;
    }
}

static const char *system_dir(void)
{
    const char *dir = getenv("VEXX_SYSTEM_DIR");
    const char *fs;
    if (!dir || !*dir) return NULL;
    if (!mkdir_p(dir)) {
        fprintf(stderr, "[BOOT] could not create VEXX_SYSTEM_DIR %s; "
                        "using the default folder\n", dir);
        return NULL;
    }
    fs = fs_name(dir);
    if (fs)
        fprintf(stderr, "[BOOT] warning: VEXX_SYSTEM_DIR %s is on %s, which cannot "
                        "hold the partition images sparsely; they may take several "
                        "GB. Point it at the Linux partition instead.\n", dir, fs);
    return dir;
}

static void log_save_dirs(void)
{
    const char *saves = getenv("RECOMP_SAVE_DIR");
    if (saves && *saves) {
        if (!mkdir_p(saves))
            fprintf(stderr, "[BOOT] could not create RECOMP_SAVE_DIR %s\n", saves);
        printf("Save dir: %s\n", saves);
    }
}

/* ---- XBE ---------------------------------------------------------------- */

static bool load_xbe(const char *path, void **out_data, size_t *out_size)
{
    FILE *f = fopen(path, "rb");
    long size;
    void *data;

    if (!f) { fprintf(stderr, "Cannot open XBE: %s\n", path); return false; }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0) { fclose(f); return false; }
    data = malloc((size_t)size);
    if (!data) { fclose(f); return false; }
    if (fread(data, 1, (size_t)size, f) != (size_t)size) {
        free(data);
        fclose(f);
        return false;
    }
    fclose(f);
    *out_data = data;
    *out_size = (size_t)size;
    return true;
}

/* The toolkit keeps a file handle per open guest file; Vexx opens many of
 * its archives at once. Raise the soft limit to the hard limit. */
static void raise_file_limit(void)
{
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < rl.rlim_max) {
        rl.rlim_cur = rl.rlim_max;
        setrlimit(RLIMIT_NOFILE, &rl);
    }
}

int main(int argc, char **argv)
{
    void *xbe_data = NULL;
    size_t xbe_size = 0;
    pthread_t th;

    (void)argc;
    (void)argv;
#if defined(RECOMP_FIXED_REGS)
    RECOMP_HOST_THREAD_INIT();
#endif

    init_exe_dir();
    init_logging();
    set_default_env();

    if (getenv("RECOMP_LOG_UNBUFFERED")) {
        setvbuf(stdout, NULL, _IONBF, 0);
        setvbuf(stderr, NULL, _IONBF, 0);
    } else {
        static char s_out_buf[1 << 16], s_err_buf[1 << 18];
        setvbuf(stdout, s_out_buf, _IOFBF, sizeof s_out_buf);
        setvbuf(stderr, s_err_buf, _IOFBF, sizeof s_err_buf);
        if (pthread_create(&th, NULL, log_flush_thread, NULL) == 0)
            pthread_detach(th);
    }

    printf("=== Vexx - Static Recompilation (Linux) ===\n");
    printf("Exe dir: %s\n", s_exe_dir);
    log_system();
    if (chdir(s_exe_dir) != 0)
        fprintf(stderr, "[BOOT] could not change to %s\n", s_exe_dir);
    raise_file_limit();

    if (!find_game_dir()) {
        fprintf(stderr,
                "Could not find the Vexx game files (default.xbe).\n\n"
                "Looked in:\n"
                "  $VEXX_GAME_DIR\n"
                "  %s/Vexx\n"
                "  %s/game\n"
                "  %s/../../../xboxrecomp/game_files\n\n"
                "Put the contents of your own Vexx disc in one of those folders,\n"
                "or set VEXX_GAME_DIR to the folder that holds default.xbe.\n",
                s_exe_dir, s_exe_dir, s_exe_dir);
        fflush(stderr);
        return 1;
    }
    printf("Game dir: %s\n", s_game_dir);

    install_fault_handler();
    install_quit_handler();

    if (!load_xbe(s_xbe_path, &xbe_data, &xbe_size)) {
        fprintf(stderr, "Found default.xbe but could not read it.\n");
        return 1;
    }
    printf("XBE loaded: %zu bytes\n", xbe_size);

    /* Address space for 128 MB, as on a development console; the game is still
     * told 64. Its own heap grows a little with the levels it loads, in arenas
     * that double in size, and each is reserved whole: on the console that is
     * free, here it needs mapped space. With 64 MB mapped, a level stopped
     * loading for good after 700 to 1000 loads in one session. */
    if (!getenv("VEXX_MAP_64MB"))
        xbox_SetMapSize(128u << 20);
    if (!xbox_MemoryLayoutInit(xbe_data, xbe_size)) {
        fprintf(stderr, "Failed to initialize the Xbox memory layout: the low "
                        "virtual address range may be unavailable "
                        "(check vm.mmap_min_addr).\n");
        free(xbe_data);
        return 1;
    }
    g_xbox_mem_offset = xbox_GetMemoryOffset();
    printf("Xbox memory mapped. Offset: 0x%llX\n", (unsigned long long)g_xbox_mem_offset);

    if (getenv("RECOMP_AC97_READY")) {
        g_apu_state = mcpx_apu_init_standalone((uint8_t *)xbox_GetMemoryBase());
        fprintf(stderr, "[BOOT] emulated APU %s\n", g_apu_state ? "up" : "FAILED to initialise");
    }
    {
        extern void xbox_OhciInit(void);
        xbox_OhciInit();
    }

    xbox_kernel_init();
    {
        extern void xbox_path_init(const char *game_dir, const char *save_dir);
        const char *sys = system_dir();
        log_save_dirs();
        xbox_path_init(s_game_dir, sys);
        if (sys) printf("System dir: %s\n", sys);
    }
    xbox_kernel_bridge_init();
    g_esp = XBOX_STACK_TOP;

    printf("Entry point: 0x%08X  ESP: 0x%08X\n", VEXX_ENTRY_POINT, g_esp);
    if (!recomp_dispatch_init())
        fprintf(stderr, "[BOOT] flat dispatch unavailable; "
                        "indirect calls will use the binary search\n");
    xbox_WatchdogStart();

    if (getenv("RECOMP_PB_EXEC")) {
        extern void vexx_gpu_backend_install(void);
        vexx_gpu_backend_install();
    }

    {
        extern void vexx_language_apply(void);
        vexx_language_apply();
    }

    printf("\nStarting game...\n");
    fflush(stdout);
    fflush(stderr);

    xbe_entry_point();

    printf("\nGame returned. Cleaning up...\n");
    xbox_kernel_shutdown();
    xbox_MemoryLayoutShutdown();
    free(xbe_data);
    return 0;
}

#endif /* !_WIN32 */
