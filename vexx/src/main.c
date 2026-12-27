/**
 * Vexx - Recompiled Game Entry Point
 *
 * This is the Windows executable that hosts the recompiled game code.
 * It performs the following initialization sequence:
 *
 * 1. Load the original XBE file from disk
 * 2. Initialize the Xbox memory layout (map data sections to original VAs)
 * 3. Initialize the Xbox kernel replacement layer
 * 4. Initialize the kernel bridge (thunk table in Xbox memory)
 * 5. Set up game file paths for I/O redirection
 * 6. Initialize the stack pointer
 * 7. Install VEH crash handler for diagnostics
 * 8. Call the game's original entry point (recompiled)
 *
 * Customize this file for your game:
 *   - Set YOUR_GAME_ENTRY_POINT to the XBE entry point address
 *   - Set YOUR_GAME_XBE_PATH to where the XBE file lives
 *   - Set YOUR_GAME_DIR to the game data directory
 *   - Add any CRT global pre-initialization your game needs
 *   - Customize the VEH handler for game-specific crash diagnosis
 *
 * XBE Details (fill in from xbe_parser output):
 *   Title:       Vexx
 *   Title ID:    0x41430005
 *   Base addr:   0x00010000
 *   Entry point: 0x00111224
 *   Code size:   ~??? KB (.text)
 *   Sections:    ?? (list them)
 *   Kernel imports: ??
 */

#include <windows.h>
#include <dbghelp.h>
#include <shellapi.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "shell32.lib")
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>

/* xboxrecomp runtime headers */
#include <xbox/xboxrecomp.h>

/*
 * If xboxrecomp.h is not an umbrella header in your setup, include
 * the individual headers directly:
 *
 * #include "kernel.h"
 * #include "xbox_memory_layout.h"
 * #include "d3d8_xbox.h"
 * #include "dsound_xbox.h"
 * #include "xinput_xbox.h"
 */

/* ── Global register state (defined in xbox_memory_layout.c) ── */

/* RECOMP_TLS is not optional here. The runtime defines these thread-local, and
 * a plain `extern` referencing a __declspec(thread) variable does not resolve
 * to the calling thread's copy -- it resolves to the image's TLS template. The
 * host side then writes g_esp somewhere the generated code never reads, so the
 * guest starts with every register at zero and faults immediately, having
 * apparently ignored the setup that visibly ran. */
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
extern RECOMP_TLS uint32_t g_seh_ebp;
/* x87 and SSE state. Global for the same reason the volatile GPRs are: one
 * guest routine can lift to several C functions, so a value written in one
 * body is read in the next. Defined in xbox_memory_layout.c like the rest of
 * the register file. */
extern RECOMP_TLS double g_fp_stack[8];
extern RECOMP_TLS int g_fp_top;
extern RECOMP_TLS uint16_t g_fp_control_word;
extern RECOMP_TLS uint32_t g_mxcsr;
extern RECOMP_TLS int g_fp_cmp;
extern RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3;
extern RECOMP_TLS RecompXmm g_xmm4, g_xmm5, g_xmm6, g_xmm7;
extern ptrdiff_t g_xbox_mem_offset;

/* ── XBE Constants ─────────────────────────────────────────── */

/*
 * TODO: Set these from your xbe_parser output.
 * Run: py -3 -m tools.xbe_parser game/default.xbe
 */
#define YOUR_GAME_ENTRY_POINT   0x00111224  /* XBE entry point VA */

/* Where the extracted disc lives. Tried in order, first one that holds a
 * default.xbe wins:
 *   1. %VEXX_GAME_DIR%                         (explicit override)
 *   2. <exe dir>\Vexx                          (shipping layout)
 *   3. <exe dir>\game
 *   4. <exe dir>\..\..\..\xboxrecomp\game_files (dev tree: exe in vexx\build\Release)
 * All relative candidates are resolved against the .exe's folder, not the
 * current directory, so double-clicking, launching from VS, or running from a
 * shell elsewhere all find the same files. */
static const char *const k_game_dir_candidates[] = {
    "Vexx",
    "game",
    "..\\..\\..\\xboxrecomp\\game_files",
};

static char s_exe_dir[MAX_PATH];
static int  s_player_run;          /* the log is ours: nobody redirected it */
int vexx_bug_report(const char *graphics);
static char s_game_dir[MAX_PATH];
static char s_xbe_path[MAX_PATH];

/* ── Forward declarations ──────────────────────────────────── */

static BOOL load_xbe(const char *path, void **out_data, size_t *out_size);
extern int recomp_dispatch_init(void);   /* generated (recomp_dispatch.c) */
/* Background flusher for the buffered log (see WinMain). */
static void log_flush_all(void)
{
    fflush(stdout);
    fflush(stderr);
}

static DWORD WINAPI log_flush_thread(LPVOID unused)
{
    (void)unused;
    for (;;) {
        Sleep(250);
        log_flush_all();
    }
}


/* ── Sampling profiler (RECOMP_PROFILE=<seconds>) ──────────────
 *
 * The watchdog shows one moment; a title that is slow rather than stuck needs
 * to know where the time goes. When RECOMP_PROFILE is set, a thread samples
 * the guest thread's native instruction pointer about every millisecond and,
 * every RECOMP_PROFILE seconds, prints the busiest functions (cumulative).
 *
 * Samples are grouped by the x64 unwind entry that contains them (one per
 * compiled function) and named through dbghelp, which reads the exe's PDB
 * (CMakeLists links with /DEBUG for this). sub_XXXXXXXX is guest code at that
 * Xbox address; anything else is the toolkit runtime or Windows.
 *
 * The target is suspended only long enough to read its context. Nothing that
 * could take a lock (allocation, dbghelp, the loader) runs while it is
 * suspended, so the profiler cannot deadlock against a lock the game holds.
 */
#define PROF_SLOTS   16384u
#define PROF_THREADS 4

typedef struct { DWORD64 key; unsigned count; } prof_slot_t;

/* One table per sampled thread: the game thread, plus any thread that asks
 * to be watched (vexx_prof_watch_this_thread) -- the GPU back end registers
 * the NV2A poll thread, which is where a slow frame goes when the game
 * thread is only waiting in D3D's kickoff spin. */
typedef struct {
    HANDLE      h;
    const char *name;
    prof_slot_t tab[PROF_SLOTS];
    unsigned    total, failed, dropped;
} prof_thr_t;

static prof_thr_t    s_prof[PROF_THREADS];
static volatile LONG s_prof_n;
static unsigned      s_prof_secs;

static void prof_add(prof_thr_t *p, DWORD64 key)
{
    unsigned h = (unsigned)((key >> 4) * 2654435761u) & (PROF_SLOTS - 1);
    unsigned i;
    for (i = 0; i < PROF_SLOTS; i++, h = (h + 1) & (PROF_SLOTS - 1)) {
        if (p->tab[h].key == key) { p->tab[h].count++; return; }
        if (p->tab[h].key == 0) { p->tab[h].key = key; p->tab[h].count = 1; return; }
    }
    p->dropped++;
}

static int prof_cmp(const void *a, const void *b)
{
    unsigned x = ((const prof_slot_t *)a)->count, y = ((const prof_slot_t *)b)->count;
    return (x < y) - (x > y);
}

static void prof_name(DWORD64 addr, char *out, size_t cap)
{
    char buf[sizeof(SYMBOL_INFO) + 256];
    SYMBOL_INFO *sym = (SYMBOL_INFO *)buf;
    DWORD64 disp = 0;
    HMODULE mod = NULL;
    char path[MAX_PATH], *base;

    memset(buf, 0, sizeof(buf));
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    if (SymFromAddr(GetCurrentProcess(), addr, &disp, sym)) {
        snprintf(out, cap, "%s", sym->Name);
        return;
    }
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)(uintptr_t)addr, &mod) && mod &&
        GetModuleFileNameA(mod, path, MAX_PATH)) {
        base = strrchr(path, '\\');
        snprintf(out, cap, "%s+0x%llX", base ? base + 1 : path,
                 (unsigned long long)(addr - (DWORD64)(uintptr_t)mod));
        return;
    }
    snprintf(out, cap, "0x%016llX", (unsigned long long)addr);
}

static void prof_report(unsigned elapsed)
{
    static prof_slot_t sorted[PROF_SLOTS];
    char name[300];
    LONG t, nthr = s_prof_n;

    for (t = 0; t < nthr && t < PROF_THREADS; t++) {
        prof_thr_t *p = &s_prof[t];
        unsigned n = 0, i;
        for (i = 0; i < PROF_SLOTS; i++)
            if (p->tab[i].key)
                sorted[n++] = p->tab[i];
        qsort(sorted, n, sizeof(sorted[0]), prof_cmp);
        fprintf(stderr, "\n[PROFILE] %us, %s thread: %u samples (%u failed, %u dropped), "
                        "%u distinct functions\n",
                elapsed, p->name, p->total, p->failed, p->dropped, n);
        for (i = 0; i < n && i < 30; i++) {
            prof_name(sorted[i].key, name, sizeof(name));
            fprintf(stderr, "[PROFILE] %-4s %6.2f%% %7u  %s\n", p->name,
                    p->total ? 100.0 * sorted[i].count / p->total : 0.0,
                    sorted[i].count, name);
        }
    }
    fflush(stderr);
}

static void prof_sample(prof_thr_t *p)
{
    CONTEXT ctx;
    DWORD64 image = 0, key;
    PRUNTIME_FUNCTION fe;

    memset(&ctx, 0, sizeof(ctx));
    ctx.ContextFlags = CONTEXT_CONTROL;
    if (SuspendThread(p->h) == (DWORD)-1) { p->failed++; return; }
    if (!GetThreadContext(p->h, &ctx)) {
        ResumeThread(p->h);
        p->failed++;
        return;
    }
    ResumeThread(p->h);
    fe = RtlLookupFunctionEntry(ctx.Rip, &image, NULL);
    key = fe ? image + fe->BeginAddress : (ctx.Rip & ~(DWORD64)0xFF);
    prof_add(p, key);
    p->total++;
}

static DWORD WINAPI prof_thread(LPVOID unused)
{
    ULONGLONG start = GetTickCount64(), next = start + (ULONGLONG)s_prof_secs * 1000u;
    (void)unused;

    timeBeginPeriod(1);
    for (;;) {
        LONG t, nthr;
        ULONGLONG now;

        Sleep(1);
        nthr = s_prof_n;
        for (t = 0; t < nthr && t < PROF_THREADS; t++)
            prof_sample(&s_prof[t]);

        now = GetTickCount64();
        if (now >= next) {
            prof_report((unsigned)((now - start) / 1000u));
            next += (ULONGLONG)s_prof_secs * 1000u;
        }
    }
}

/* Add the calling thread to the profile (no-op unless RECOMP_PROFILE is set).
 * Called by the GPU back end from the NV2A poll thread. */
void vexx_prof_watch_this_thread(const char *name)
{
    LONG slot;
    HANDLE h;
    if (!s_prof_secs)
        return;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                         FALSE, 0))
        return;
    slot = InterlockedIncrement(&s_prof_n) - 1;
    if (slot >= PROF_THREADS) { CloseHandle(h); return; }
    s_prof[slot].name = name;
    s_prof[slot].h = h;          /* a sample taken before this lands just counts as failed */
    fprintf(stderr, "[PROFILE] also sampling the %s thread\n", name);
}

/* Call from the thread that will run guest code. */
static void prof_start(void)
{
    const char *e = getenv("RECOMP_PROFILE");
    HANDLE h;

    if (!e || !*e || (s_prof_secs = (unsigned)atoi(e)) == 0)
        return;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                         &s_prof[0].h,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                         FALSE, 0)) {
        fprintf(stderr, "[PROFILE] could not open the game thread (%lu)\n", GetLastError());
        s_prof_secs = 0;
        return;
    }
    s_prof[0].name = "game";
    s_prof_n = 1;
    h = CreateThread(NULL, 0, prof_thread, NULL, 0, NULL);
    if (h) {
        SetThreadPriority(h, THREAD_PRIORITY_HIGHEST);
        CloseHandle(h);
        fprintf(stderr, "[PROFILE] sampling the game thread, report every %us\n", s_prof_secs);
    }
}


/* Fill s_exe_dir with the folder that holds this .exe (no trailing slash). */
static void init_exe_dir(void)
{
    char *slash;
    DWORD n = GetModuleFileNameA(NULL, s_exe_dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        GetCurrentDirectoryA(MAX_PATH, s_exe_dir);
        return;
    }
    slash = strrchr(s_exe_dir, '\\');
    if (slash) *slash = '\0';
}

/* Does <dir>\default.xbe exist? Writes the absolute dir into out on success. */
static BOOL try_game_dir(const char *dir, char *out)
{
    char joined[MAX_PATH], full[MAX_PATH], xbe[MAX_PATH];
    DWORD attr;

    if (!dir || !*dir) return FALSE;
    /* Absolute path (drive letter or UNC) is used as-is. */
    if ((dir[0] && dir[1] == ':') || (dir[0] == '\\' && dir[1] == '\\'))
        snprintf(joined, sizeof(joined), "%s", dir);
    else
        snprintf(joined, sizeof(joined), "%s\\%s", s_exe_dir, dir);

    if (!GetFullPathNameA(joined, MAX_PATH, full, NULL)) return FALSE;
    {
        size_t len = strlen(full);
        if (len > 0 && full[len - 1] == '\\') full[len - 1] = '\0';
    }
    snprintf(xbe, sizeof(xbe), "%s\\default.xbe", full);
    attr = GetFileAttributesA(xbe);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY))
        return FALSE;
    snprintf(out, MAX_PATH, "%s", full);
    return TRUE;
}

/* VEXX_BOOT_LEVEL=data\levels\...\x.atr (as in the disc's Game.txt): start in
 * that level instead of the front end, for tests. It replaces the name of the
 * first level in the loaded program, so it can be at most as long. Pause and
 * saving do not work in a game started this way. */
static void boot_level(void)
{
    static const char first[] = "$\\Data\\Levels\\frontend\\MemoryCard\\Begin\\Begin.atr";
    const char *want = getenv("VEXX_BOOT_LEVEL");
    char *p, *end;
    if (!want || !*want) return;
    if (strlen(want) + 2 >= sizeof first) {
        fprintf(stderr, "[BOOT] VEXX_BOOT_LEVEL is too long (at most %d characters)\n", (int)sizeof first - 3);
        return;
    }
    p = (char *)((uintptr_t)XBOX_BASE_ADDRESS + g_xbox_mem_offset);
    for (end = p + 0x2F0000; p < end; p++)   /* the whole program */
        if (*p == '$' && !memcmp(p, first, sizeof first)) {
            snprintf(p, sizeof first, "$\\%s", want);
            fprintf(stderr, "[BOOT] starting in %s\n", p);
            return;
        }
    fprintf(stderr, "[BOOT] VEXX_BOOT_LEVEL: first level name not found\n");
}

static BOOL find_game_dir(void)
{
    const char *env = getenv("VEXX_GAME_DIR");
    size_t i;

    if (env && try_game_dir(env, s_game_dir)) goto found;
    for (i = 0; i < sizeof(k_game_dir_candidates) / sizeof(k_game_dir_candidates[0]); i++)
        if (try_game_dir(k_game_dir_candidates[i], s_game_dir)) goto found;
    return FALSE;

found:
    snprintf(s_xbe_path, sizeof(s_xbe_path), "%s\\default.xbe", s_game_dir);
    return TRUE;
}

/* For the settings menu's level list (nv2a_d3d11_backend.c). */
const char *vexx_game_dir(void) { return s_game_dir; }

/* ── A bug report file (the F10 menu) ──────────────────────────
 *
 * One file to attach to a report: this build, the PC, the settings and both
 * logs. The logs hold full paths, so the name in every \Users\<name> is
 * blanked. Nothing is sent anywhere. */
static void report_text(FILE *out, char *p, size_t n)
{
    size_t i = 0, from = 0;
    while (i + 7 < n) {
        if ((p[i] == '\\' || p[i] == '/') && !_strnicmp(p + i + 1, "Users", 5)
            && (p[i + 6] == '\\' || p[i + 6] == '/')) {
            size_t j = i + 7;
            while (j < n && !strchr("\\/\"\r\n", p[j])) j++;
            while (j < n && (p[j] == '\\' || p[j] == '/') && j == i + 7) j++;   /* "Users\\name" */
            while (j < n && !strchr("\\/\"\r\n", p[j])) j++;
            fwrite(p + from, 1, i + 7 - from, out);
            fputs("(user)", out);
            i = from = j;
            continue;
        }
        i++;
    }
    fwrite(p + from, 1, n - from, out);
}

/* The last part of a file in the exe's folder. */
static void report_file(FILE *out, const char *name, long most)
{
    char path[MAX_PATH], *buf;
    FILE *f;
    long size, skip;
    size_t got;

    fprintf(out, "\n===== %s =====\n", name);
    snprintf(path, sizeof path, "%s\\%s", s_exe_dir, name);
    f = fopen(path, "rb");
    if (!f) { fputs("(none)\n", out); return; }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    skip = size > most ? size - most : 0;
    fseek(f, skip, SEEK_SET);
    if (skip) fprintf(out, "(the first %ld bytes are left out)\n", skip);
    buf = (char *)malloc((size_t)(size - skip) + 1);
    if (buf) {
        got = fread(buf, 1, (size_t)(size - skip), f);
        report_text(out, buf, got);
        free(buf);
    }
    fclose(f);
}

int vexx_bug_report(const char *graphics)
{
    typedef LONG (WINAPI *version_fn)(OSVERSIONINFOW *);
    version_fn version = (version_fn)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlGetVersion");
    const char *quiet = getenv("VEXX_REPORT_QUIET");
    char path[MAX_PATH], args[MAX_PATH + 16];
    OSVERSIONINFOW os;
    MEMORYSTATUSEX mem;
    SYSTEM_INFO si;
    SYSTEMTIME now;
    FILE *out;

    log_flush_all();
    snprintf(path, sizeof path, "%s\\vexx_bug_report.txt", s_exe_dir);
    out = fopen(path, "wb");
    if (!out) return 0;
    memset(&os, 0, sizeof os);
    os.dwOSVersionInfoSize = sizeof os;
    if (version) version(&os);
    memset(&mem, 0, sizeof mem);
    mem.dwLength = sizeof mem;
    GlobalMemoryStatusEx(&mem);
    GetSystemInfo(&si);
    GetLocalTime(&now);
    fprintf(out, "Vexx bug report, %04u-%02u-%02u %02u:%02u\n", now.wYear, now.wMonth, now.wDay,
            now.wHour, now.wMinute);
    fputs("Say here what happened, and where in the game:\n\n\n", out);
    fputs("Read the rest before you send it. Windows user names in paths are blanked.\n", out);
    fprintf(out, "Program built %s %s\n", __DATE__, __TIME__);
    fprintf(out, "Windows %lu.%lu build %lu, %lu logical processors, %llu MB of memory\n",
            os.dwMajorVersion, os.dwMinorVersion, os.dwBuildNumber, si.dwNumberOfProcessors,
            (unsigned long long)(mem.ullTotalPhys >> 20));
    fprintf(out, "%s\n", graphics ? graphics : "");
    report_file(out, "vexx_settings.ini", 32 * 1024);
    report_file(out, "vexx_log.txt", 256 * 1024);
    report_file(out, "vexx_log_previous.txt", 256 * 1024);
    if (fclose(out)) return 0;
    fprintf(stderr, "[REPORT] written\n");
    if (!quiet || !*quiet || *quiet == '0') {
        snprintf(args, sizeof args, "/select,\"%s\"", path);
        ShellExecuteA(NULL, "open", "explorer.exe", args, NULL, SW_SHOWNORMAL);
    }
    return 1;
}

/* This is a WIN32-subsystem exe, so when it is double-clicked stdout/stderr
 * are not connected to anything and every diagnostic -- including the crash
 * report from the VEH handler -- is silently thrown away. If nobody redirected
 * them, send both to vexx_log.txt beside the exe. A launch with `2>file` or
 * from a console that passes handles keeps its own redirection. */
static void init_logging(void)
{
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    if (h == NULL || h == INVALID_HANDLE_VALUE || GetFileType(h) == FILE_TYPE_UNKNOWN) {
        char log_path[MAX_PATH];
        char old_path[MAX_PATH];
        snprintf(log_path, sizeof(log_path), "%s\\vexx_log.txt", s_exe_dir);
        /* The run before this one: after a crash people start the game again
         * before they look for the log. */
        snprintf(old_path, sizeof(old_path), "%s\\vexx_log_previous.txt", s_exe_dir);
        MoveFileExA(log_path, old_path, MOVEFILE_REPLACE_EXISTING);
        freopen(log_path, "w", stdout);
        freopen(log_path, "a", stderr);
        s_player_run = 1;
    }
}

/* A crash nothing handled. veh_handler has put the details in the log; without
 * this the window just vanishes. Only for a player's run: a test or a console
 * run keeps its output and must not stop at a message box. */
static DWORD WINAPI crash_report_thread(LPVOID ok)
{
    *(volatile int *)ok = vexx_bug_report("Written after a crash");
    return 0;
}

static LONG WINAPI crash_filter(PEXCEPTION_POINTERS ep)
{
    static volatile LONG once;
    static volatile int written;
    HANDLE t;

    if (InterlockedExchange(&once, 1)) Sleep(INFINITE);        /* one report */
    fprintf(stderr, "[CRASH] unhandled exception 0x%08lX\n",
            (unsigned long)ep->ExceptionRecord->ExceptionCode);
    /* On its own thread with a limit: the crashed one may hold a lock. */
    t = CreateThread(NULL, 0, crash_report_thread, (LPVOID)&written, 0, NULL);
    if (t) WaitForSingleObject(t, 10000);
    MessageBoxA(NULL, written
                ? "Vexx has stopped because of an error.\n\n"
                  "A report was written and is shown in its folder:\n"
                  "vexx_bug_report.txt\n\n"
                  "Please attach it to an issue on the project's page."
                : "Vexx has stopped because of an error.\n\n"
                  "The details are in vexx_log.txt beside Vexx.exe.",
                "Vexx", MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
    TerminateProcess(GetCurrentProcess(), ep->ExceptionRecord->ExceptionCode);
    return EXCEPTION_EXECUTE_HANDLER;
}

/* Runtime settings Vexx needs to play, applied when the environment does not
 * already set them.
 *
 * These used to exist only in '04 run the game.ps1'. Launched any other way
 * (double-clicked, a shortcut, Steam, a debugger) the exe started with none
 * of them: no GPU command execution, so a black screen; no USB pad, so no
 * controller; no APU, so no sound; and no 60 Hz vblank, which D3D waits on.
 * Anything set beforehand still wins, so the script and a manual override
 * keep working, and VEXX_NO_DEFAULTS=1 turns this off for toolkit testing.
 * _putenv_s updates the process environment as well as the CRT's copy, so
 * code that reads either sees the same values. */
static void set_default_env(void)
{
    static const char *const k_defaults[][2] = {
        { "RECOMP_PB_EXEC",    "1" },      /* execute the game's GPU command stream */
        { "RECOMP_VBLANK",     "paced" },  /* 60 Hz vblank; D3D hooks one and waits on it */
        { "RECOMP_AC97_READY", "1" },      /* emulated MCPX sound chip */
        { "RECOMP_USB",        "1" },      /* emulated USB host with a pad on port 1 */
        { "RECOMP_KEYBOARD",   "1" },      /* keyboard drives that pad; XInput works too */
        /* The console has one CPU and DirectSound's worker thread relies on it:
         * DoWork pops streams off a list that the game thread frees from. On
         * two host cores that raced (a freed stream still queued, garbage
         * links, a crash in sub_001B17C0 / sub_001B1A20). DoWork runs as a DPC,
         * so what has to hold is the console's rule for one: nothing else at
         * DISPATCH_LEVEL runs beside it. The toolkit's gate enforces that and
         * leaves the threads on their own cores. Pinning every guest thread
         * to one core (RECOMP_GUEST_CPUS=one, the default before) only made
         * the race rarer -- it still crashed once in 100 level loads -- and
         * was slower. With the gate: 64 of 64 clean. */
        { "RECOMP_DISPATCH_GATE", "1" },
        /* Memory the game frees is used again. Off, as the toolkit has it, the
         * 64 MB of contiguous memory drained a little with every level loaded,
         * and after some ten the game stopped at "There's a problem with the
         * disc you're using" (docs/status.md). */
        { "RECOMP_CONTIG_RECLAIM", "1" },
        /* The executor's status report: hundreds of lines, written on the
         * thread that draws. Every 10 s by default, which is a regular
         * hitch in play; hourly here. Set it lower to debug. */
        { "RECOMP_PB_REPORT_MS", "3600000" },
        /* No log line for each file read and every 200 draws: thousands a
         * minute, 600 KB of log. "0" brings them back. */
        { "RECOMP_LOG_BRIEF", "1" },
        /* The thread that draws sleeps until the game submits something. */
        { "RECOMP_GPU_WAKE", "1" },
    };
    size_t i;

    if (getenv("VEXX_NO_DEFAULTS"))
        return;
    for (i = 0; i < sizeof(k_defaults) / sizeof(k_defaults[0]); i++)
        if (!getenv(k_defaults[i][0]))
            _putenv_s(k_defaults[i][0], k_defaults[i][1]);
    /* VEXX_WINDOW=toolkit asks for the toolkit's framebuffer window, which
     * only opens with RECOMP_FB_WINDOW (the run script pairs them). */
    {
        const char *w = getenv("VEXX_WINDOW");
        if (w && !strcmp(w, "toolkit") && !getenv("RECOMP_FB_WINDOW"))
            _putenv_s("RECOMP_FB_WINDOW", "1");
    }
}

/* Stall reporter.
 *
 * A freeze while loading (seen going from the hub into sundial1: the vblank
 * and kernel reports carried on, no frame was ever drawn again, and the log
 * said nothing about where the game was) leaves no crash report, because
 * nothing crashed. When no frame has been presented for STALL_SECS, this
 * writes the game thread's guest call chain and recent indirect calls to the
 * log, once per stall, and again a minute later to show whether it moved.
 * It only reads; the game keeps running. RECOMP_STALL_SECS=0 turns it off. */
#define STALL_SECS_DEFAULT 20
extern volatile LONG vexx_flip_count;          /* nv2a_d3d11_backend.c */
extern int xbox_HostPaused(void);
static uint32_t *s_stall_esp;
static uint32_t *s_stall_regs[6];

static void stall_dump(unsigned secs)
{
    const uint8_t *mem = (const uint8_t *)g_xbox_mem_offset;
    uint32_t esp = s_stall_esp ? *s_stall_esp : 0, i, k;
    int shown = 0;

    fprintf(stderr, "[STALL] no frame for %us; game thread esp=0x%08X "
                    "eax=%08X ecx=%08X edx=%08X ebx=%08X esi=%08X edi=%08X\n",
            secs, esp,
            *s_stall_regs[0], *s_stall_regs[1], *s_stall_regs[2],
            *s_stall_regs[3], *s_stall_regs[4], *s_stall_regs[5]);
    {
        extern volatile uint32_t g_icall_trace[16];
        extern volatile uint32_t g_icall_trace_idx;
        fprintf(stderr, "[STALL] recent ICALL targets:");
        for (k = 0; k < 16; k++)
            fprintf(stderr, " %08X", g_icall_trace[(g_icall_trace_idx + k) & 15]);
        fprintf(stderr, "\n");
    }
    fprintf(stderr, "[STALL] guest return addresses, innermost first:\n");
    for (i = 0; i < 1024 && esp && shown < 40; i++) {
        uint32_t a = esp + i * 4, v;
        if (a >= XBOX_STACK_TOP) break;
        v = *(const uint32_t *)(mem + a);
        if (v > g_xbox_code_lo && v < g_xbox_code_hi) {
            fprintf(stderr, "    [esp+%-4u] 0x%08X\n", i * 4, v);
            shown++;
        }
    }
    fflush(stderr);
}

static DWORD WINAPI stall_thread(LPVOID arg)
{
    unsigned limit = (unsigned)(uintptr_t)arg, idle = 0, next = limit;
    LONG last = vexx_flip_count;

    for (;;) {
        LONG now;
        Sleep(1000);
        now = vexx_flip_count;
        if (xbox_HostPaused()) { idle = 0; next = limit; continue; }      /* in the background */
        if (now != last || now == 0) {    /* drawing, or not started yet */
            if (idle >= limit)
                fprintf(stderr, "[STALL] frames again after %us\n", idle);
            last = now;
            idle = 0;
            next = limit;
            continue;
        }
        if (++idle >= next) {
            stall_dump(idle);
            next = idle + 60;
        }
    }
}

/* Call from the thread that runs guest code (its registers are thread-local). */
static void stall_start(void)
{
    const char *e = getenv("RECOMP_STALL_SECS");
    unsigned secs = e && *e ? (unsigned)atoi(e) : STALL_SECS_DEFAULT;
    HANDLE h;

    if (!secs || !getenv("RECOMP_PB_EXEC"))
        return;
    s_stall_esp = &g_esp;
    s_stall_regs[0] = &g_eax; s_stall_regs[1] = &g_ecx; s_stall_regs[2] = &g_edx;
    s_stall_regs[3] = &g_ebx; s_stall_regs[4] = &g_esi; s_stall_regs[5] = &g_edi;
    h = CreateThread(NULL, 0, stall_thread, (LPVOID)(uintptr_t)secs, 0, NULL);
    if (h) {
        SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL);
        CloseHandle(h);
    }
}

/* Tell Windows the game window draws at real pixels.
 *
 * Without this the process is DPI-unaware, and on a display scaled above
 * 100% Windows gives it a smaller virtual screen and stretches the window
 * itself. The picture looks right, but the Xbox Game Bar (and other capture
 * tools) record the unscaled swap chain, so the game came out in a corner of
 * the recording. Per-monitor v2 on Windows 10 1703 and later, the older
 * system-wide call before that. Looked up at run time so the exe still starts
 * on Windows 7. */
static void init_dpi_awareness(void)
{
    typedef BOOL (WINAPI *SetCtxFn)(HANDLE);
    HMODULE user = GetModuleHandleA("user32.dll");
    SetCtxFn set_ctx = user ? (SetCtxFn)(void *)GetProcAddress(user, "SetProcessDpiAwarenessContext") : NULL;
    /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 is ((HANDLE)-4) */
    if (set_ctx && set_ctx((HANDLE)(intptr_t)-4))
        return;
    SetProcessDPIAware();
}

/* Recompiled entry point (generated by recomp pipeline) */
extern void xbe_entry_point(void);

/* ── VEH crash handler ─────────────────────────────────────── */

/*
 * Vectored Exception Handler for crash diagnostics.
 *
 * When the recompiled game hits an access violation, this handler prints
 * the faulting address, all Xbox register values, and a native stack trace.
 * This is your primary debugging tool during bring-up.
 *
 * Customize this for your game:
 *   - Add game-specific address checks (GPU register probes, etc.)
 *   - Add dumps of game-specific globals (heap handles, state flags)
 *   - Add SEH simulation if your game uses __try/__except
 */
/* Name the guest function a fault happened in, and recover the call chain.
 *
 * Recompiled code faults as ordinary native code, so the exception record
 * carries a host RIP and nothing else -- there is no guest program counter to
 * report, and the host address changes every build. Two things recover the
 * guest view:
 *
 *   - every generated function is a real symbol in the image (sub_005A03C0
 *     and so on), so the linker's PDB already maps host address back to guest
 *     function. dbghelp turns an anonymous RIP into that name.
 *
 *   - every lifted call pushes its guest return address onto the guest stack
 *     before jumping, so the stack still holds the chain. Scanning up from esp
 *     for values inside the code sections recovers it.
 *
 * ponytail: the stack scan is a scan, not a frame walk -- these are FPO frames
 * with no reliable ebp chain, so there is nothing to walk. It over-reports,
 * since addresses from returned-from calls linger below esp, but naming the
 * guest function is the whole question at a fault.
 *
 * Requires linking dbghelp and keeping the .pdb beside the .exe.
 */
static void print_guest_context(void *rip)
{
    /* SYMBOL_INFO is variable-length: the name is written past the struct, so
     * it must be over-allocated with MaxNameLen set to the slack. */
    char buf[sizeof(SYMBOL_INFO) + 256];
    SYMBOL_INFO *sym = (SYMBOL_INFO *)buf;
    DWORD64 disp = 0;

    memset(buf, 0, sizeof(buf));
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    if (SymFromAddr(GetCurrentProcess(), (DWORD64)(uintptr_t)rip, &disp, sym))
        fprintf(stderr, "  in %s+0x%llX\n",
                sym->Name, (unsigned long long)disp);

    if (g_xbox_mem_offset && g_esp) {
        const uint32_t *sp =
            (const uint32_t *)((uintptr_t)g_xbox_mem_offset + g_esp);
        int shown = 0, i;
        fprintf(stderr, "  guest stack (return addresses, innermost first):\n");
        for (i = 0; i < 256 && shown < 24; i++) {
            uint32_t v = sp[i];
            if (v > g_xbox_code_lo && v < g_xbox_code_hi) {
                fprintf(stderr, "    [esp+%-4d] 0x%08X\n", i * 4, v);
                shown++;
            }
        }
        /* When the frame is gone, say so, and fall back on what is left.
         *
         * A fault inside a block copy leaves no return address in range: the
         * copy is a host memmove and its caller's frame is further up than
         * this reaches. Worse, a copy that ran past its buffer overwrites the
         * stack itself, so the list comes out empty exactly when it is most
         * needed -- and an empty list under a promising heading reads like
         * "nothing to see" rather than "the evidence is destroyed". */
        if (!shown)
            fprintf(stderr, "    (no return addresses in range)\n");

        /* Everything below only pays for itself when the scan came back
         * empty. A crash where the chain was recovered already says what
         * happened, and burying that under another twenty lines makes the
         * common report worse to read. */
        if (!shown) {
            uint32_t k;

            /* The indirect-call history, which the stack cannot overwrite.
             * recomp_manual.c prints this too, but only from
             * recomp_icall_fail_log -- a page fault inside a block copy
             * never reaches that path, and this is the same information by
             * the route the fault actually took.
             *
             * Declared here rather than included: main.c does not pull in
             * recomp_types.h, and recomp_manual.c spells it the same way. */
            extern volatile uint32_t g_icall_trace[16];
            extern volatile uint32_t g_icall_trace_idx;

            fprintf(stderr, "  recent ICALL targets:");
            for (k = 0; k < 16; k++)
                fprintf(stderr, " %08X",
                        g_icall_trace[(g_icall_trace_idx + k) & 15]);
            fprintf(stderr, "\n");

            /* The frame unfiltered. The pointers and lengths handed to
             * whatever faulted live here and look nothing like code, so the
             * filter above drops exactly what is wanted. On the crash this
             * was written for, one of these words was the end of the mapped
             * RAM mirror -- which is what identified the fault as a copy
             * running off its buffer rather than a stray pointer. */
            for (i = 0; i < 20; i++)
                fprintf(stderr, "    raw[esp+%-4d] 0x%08X\n", i * 4, sp[i]);
        }
    }
}

/* The emulated APU.
 *
 * Two entry points that had no callers anywhere in the tree. apu_mmio_hook.c
 * documents apu_hook_handle_mmio as "called from VEH in main.c" and no main.c
 * called it; apu_decode_and_handle's first line is `if (!g_apu_state) return
 * false` and nothing assigned g_apu_state. So with RECOMP_AC97_READY set the
 * APU's registers were unmapped to be trapped, and every trap was then
 * declined and surfaced as an access violation on the first register
 * DirectSound touched. The VEH below now reaches apu_hook_handle_mmio
 * through the toolkit's xbox_VehMmioFault.
 *
 * Declared rather than included so this does not depend on src/apu being on
 * the include path. */
typedef struct MCPXAPUState MCPXAPUState;
extern MCPXAPUState *mcpx_apu_init_standalone(uint8_t *ram_ptr);
extern MCPXAPUState *g_apu_state;

static LONG CALLBACK veh_handler(PEXCEPTION_POINTERS ep)
{
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        uintptr_t fault_addr = ep->ExceptionRecord->ExceptionInformation[1];

        /*
         * GPU register probe at 0xFD000000 range.
         * Some games probe NV2A registers directly. On real hardware this
         * returns GPU state; here we just skip the instruction.
         * TODO: Implement mini x86-64 decoder for instruction skipping,
         * or connect to the xbox_nv2a library for proper handling.
         */
        if (fault_addr >= 0xFD000000 && fault_addr < 0xFE000000) {
            return EXCEPTION_CONTINUE_SEARCH;
        }

        /* Trapped hardware registers (APU, USB OHCI) -> their models.
         *
         * The other half of RECOMP_AC97_READY: reporting the codec ready is
         * what lets DirectSoundCreate past its first gate, and from there it
         * drives the APU directly, so the registers have to fault to be seen.
         * "Handled" means the access was decoded and the instruction stepped
         * over, so execution resumes instead of unwinding. */
        if (xbox_VehMmioFault(ep))
            return EXCEPTION_CONTINUE_EXECUTION;

        fprintf(stderr, "[CRASH] Access violation at RIP=0x%llX, fault addr=0x%llX (%s)\n",
            (unsigned long long)ep->ContextRecord->Rip,
            (unsigned long long)fault_addr,
            ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read");
        fprintf(stderr, "  Xbox regs: eax=0x%08X ecx=0x%08X edx=0x%08X esp=0x%08X\n",
            g_eax, g_ecx, g_edx, g_esp);
        fprintf(stderr, "  Xbox regs: ebx=0x%08X esi=0x%08X edi=0x%08X\n",
            g_ebx, g_esi, g_edi);
        fprintf(stderr, "  Xbox VA of fault: 0x%08X\n",
            (uint32_t)(fault_addr - (uintptr_t)g_xbox_mem_offset));
        print_guest_context((void *)ep->ContextRecord->Rip);

        /*
         * TODO: Add game-specific diagnostics here. Examples:
         *
         * Dump CRT heap handle:
         *   uint32_t heap = *(uint32_t *)((uint8_t *)g_xbox_mem_offset + HEAP_HANDLE_VA);
         *   fprintf(stderr, "  CRT heap handle: 0x%08X\n", heap);
         *
         * Dump game state:
         *   uint32_t state = *(uint32_t *)((uint8_t *)g_xbox_mem_offset + GAME_STATE_VA);
         *   fprintf(stderr, "  Game state: %u\n", state);
         */

        /* Print native stack return addresses for debugging */
        {
            uintptr_t *sp = (uintptr_t *)ep->ContextRecord->Rsp;
            fprintf(stderr, "  Native stack (first 8 return addrs):\n");
            for (int i = 0; i < 64 && sp[i]; i++) {
                if (sp[i] >= 0x140000000ULL && sp[i] < 0x150000000ULL) {
                    fprintf(stderr, "    [%d] 0x%llX\n", i, (unsigned long long)sp[i]);
                }
            }
        }
        fflush(stderr);
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

/* ── WinMain ───────────────────────────────────────────────── */

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance,
                   LPSTR lpCmdLine, int nCmdShow)
{
    void *xbe_data = NULL;
    size_t xbe_size = 0;

    (void)hInstance;
    (void)hPrevInstance;
    (void)lpCmdLine;
    (void)nCmdShow;

    init_exe_dir();
    init_logging();
    if (s_player_run) SetUnhandledExceptionFilter(crash_filter);
    set_default_env();
    init_dpi_awareness();

    /* Log buffering. Unbuffered stdio made every log line its own write, and
     * RECOMP_PROFILE measured the game thread spending 75-80% of its time in
     * NtWriteFile and most of the rest queued on the stream lock behind the
     * vblank thread's logging -- archive loading crawled at ~1.7 s per 512-byte
     * read. Buffered output plus a flush every 250 ms keeps the log close to
     * live; the crash handler and the watchdog flush before the process ends.
     * RECOMP_LOG_UNBUFFERED=1 restores the old behaviour for a crash that
     * kills the process too hard for a flush. */
    if (getenv("RECOMP_LOG_UNBUFFERED")) {
        setvbuf(stdout, NULL, _IONBF, 0);
        setvbuf(stderr, NULL, _IONBF, 0);
    } else {
        static char s_out_buf[1 << 16], s_err_buf[1 << 18];
        HANDLE fh;
        setvbuf(stdout, s_out_buf, _IOFBF, sizeof(s_out_buf));
        setvbuf(stderr, s_err_buf, _IOFBF, sizeof(s_err_buf));
        atexit(log_flush_all);
        fh = CreateThread(NULL, 0, log_flush_thread, NULL, 0, NULL);
        if (fh) CloseHandle(fh);
    }

    printf("=== Vexx - Static Recompilation ===\n");
    printf("Exe dir: %s\n", s_exe_dir);
    {   /* What a first run on a new machine needs to tell us. */
        MEMORYSTATUSEX ms;
        SYSTEM_INFO si;
        ms.dwLength = sizeof(ms);
        GetSystemInfo(&si);
        if (GlobalMemoryStatusEx(&ms))
            printf("[SYS] memory %llu MB total, %llu MB available; %lu CPUs\n",
                   (unsigned long long)(ms.ullTotalPhys >> 20),
                   (unsigned long long)(ms.ullAvailPhys >> 20),
                   (unsigned long)si.dwNumberOfProcessors);
    }

    /* Run with the exe's folder as the working directory so anything the
     * runtime resolves relative to the CWD lands in a predictable place. */
    SetCurrentDirectoryA(s_exe_dir);

    if (!find_game_dir()) {
        char msg[1024];
        snprintf(msg, sizeof(msg),
                 "Could not find the Vexx game files (default.xbe).\n\n"
                 "Looked in:\n"
                 "  %%VEXX_GAME_DIR%%\n"
                 "  %s\\Vexx\n"
                 "  %s\\game\n"
                 "  %s\\..\\..\\..\\xboxrecomp\\game_files\n\n"
                 "Put the extracted disc contents in one of those folders,\n"
                 "or set VEXX_GAME_DIR to the folder that holds default.xbe.",
                 s_exe_dir, s_exe_dir, s_exe_dir);
        fprintf(stderr, "%s\n", msg);
        MessageBoxA(NULL, msg, "Vexx", MB_ICONERROR);
        return 1;
    }
    printf("Game dir: %s\n", s_game_dir);
    printf("Loading XBE...\n");

    /* Install VEH handler (first handler in chain) */
    /* Load symbols up front rather than from inside the handler: at fault
     * time the process is already in a bad way, and SymInitialize
     * allocates. Failure is not fatal -- the handler prints no name. */
    SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME);
    SymInitialize(GetCurrentProcess(), NULL, TRUE);
    AddVectoredExceptionHandler(1, veh_handler);

    /* Step 1: Load XBE */
    if (!load_xbe(s_xbe_path, &xbe_data, &xbe_size)) {
        MessageBoxA(NULL, "Found default.xbe but could not read it.\n"
                    "Check the file is not locked or truncated.",
                    "Vexx", MB_ICONERROR);
        return 1;
    }
    printf("XBE loaded: %zu bytes\n", xbe_size);

    /* Step 2: Initialize Xbox memory layout */
    printf("Initializing Xbox memory layout...\n");
    if (!xbox_MemoryLayoutInit(xbe_data, xbe_size)) {
        MessageBoxA(NULL, "Failed to initialize Xbox memory layout.\n"
                    "The required virtual address range may be unavailable.",
                    "Recomp", MB_ICONERROR);
        free(xbe_data);
        return 1;
    }

    g_xbox_mem_offset = xbox_GetMemoryOffset();
    boot_level();
    printf("Xbox memory mapped. Offset: 0x%llX\n", (unsigned long long)g_xbox_mem_offset);

    /* Back the kernel thunk addresses (0xFE000000 + 4 * slot) with memory.
     * The game's DirectSound worker thread keeps an imported kernel function
     * address in edi, and DoWork's list walk can call a method that treats
     * the caller's saved edi as an object and increments [edi + 4]. On the
     * console that lands in kernel code, which is harmless; here the address
     * is synthetic and unmapped, so it was an access violation at
     * 0xFE00019C (sub_001B1A20). A zeroed page absorbs it. */
    if (!VirtualAlloc((char *)g_xbox_mem_offset + 0xFE000000u, 0x10000,
                      MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))
        fprintf(stderr, "[WARN] could not back the kernel thunk range (error %lu)\n",
                GetLastError());

    /* Bring up the emulated APU.
     *
     * Gated on the same variable that unmaps its registers, because the two
     * halves are useless apart: a trap with no model declines every access,
     * and a model nothing traps into never sees a register. The APU walks
     * Xbox physical RAM to find voice buffers, so it gets the guest RAM
     * base. */
    if (getenv("RECOMP_AC97_READY")) {
        g_apu_state = mcpx_apu_init_standalone((uint8_t *)xbox_GetMemoryBase());
        fprintf(stderr, "[BOOT] emulated APU %s\n",
                g_apu_state ? "up" : "FAILED to initialise");
    }

    /* Bring up the emulated USB host controllers (OHCI) and their pad.
     *
     * Vexx reads its controller through XAPI's own USB driver, statically
     * linked, which drives the MCPX OHCI registers directly. The model in
     * src/usb answers them, but only once xbox_OhciInit has unmapped the
     * registers so they trap -- and nothing called it: neither this file
     * (copied from the template) nor the runtime. RECOMP_USB=1 was set and
     * the game still saw no controller and the log no [OHCI] line. Needs
     * guest memory mapped (done above); a no-op unless RECOMP_USB is set. */
    {
        extern void xbox_OhciInit(void);
        xbox_OhciInit();
    }

    /* Step 3: Initialize Xbox kernel */
    printf("Initializing Xbox kernel replacement...\n");
    xbox_kernel_init();

    /* Step 4: Set game directory for file I/O path translation */
    {
        extern void xbox_path_init(const char *game_dir, const char *save_dir);
        /* Saves and the emulated hard disk: %LOCALAPPDATA%\xboxrecomp, or this
         * folder, so that a test run leaves the player's saves alone. */
        const char *save_dir = getenv("VEXX_SAVE_DIR");
        xbox_path_init(s_game_dir, save_dir && *save_dir ? save_dir : NULL);
    }

    /* Step 5: Initialize kernel bridge (thunk table in Xbox memory) */
    printf("Initializing kernel bridge...\n");
    xbox_kernel_bridge_init();

    /* Step 6: Initialize stack */
    g_esp = XBOX_STACK_TOP;

    /*
     * TODO: Pre-initialize CRT globals if needed.
     *
     * Many Xbox games use the MSVC CRT. The CRT's __heap_init sets up a
     * heap descriptor at a game-specific address. You may need to
     * pre-initialize __active_heap to avoid small-block heap issues:
     *
     *   uint32_t *active_heap = (uint32_t *)((uint8_t *)g_xbox_mem_offset + ACTIVE_HEAP_VA);
     *   *active_heap = 1;  // 1 = system heap (HeapAlloc), avoids SBH init
     *
     * Find ACTIVE_HEAP_VA by searching the disassembly for __heap_init
     * or by looking for the CRT's __active_heap global in the data section.
     */

    printf("\n=== Initialization complete ===\n");
    printf("Entry point: 0x%08X\n", YOUR_GAME_ENTRY_POINT);
    printf("ESP: 0x%08X\n", g_esp);

    /* Build the flat dispatch table before the guest runs.
     *
     * Without this recomp_lookup falls back to a binary search over the
     * whole function table -- roughly log2(n) branches on *every*
     * indirect call, which for a 45,000-function C++ title is about 16
     * every time the game goes through a vtable. Half-Life 2 spent most
     * of its static initialisation inside recomp_lookup for exactly this
     * reason, and it read as a hang.
     *
     * Optional by design: if the allocation fails the search still works,
     * so a failure is worth one line and not a fatal error. */
    if (!recomp_dispatch_init())
        fprintf(stderr, "[BOOT] flat dispatch unavailable; "
                        "indirect calls will use the binary search\n");

    /* Arm the hang watchdog. Does nothing unless RECOMP_WATCHDOG_SECS is set,
     * and must be called from this thread -- the guest registers it samples are
     * thread-local, so it has to be handed the copies belonging to the thread
     * that runs guest code.
     *
     * Not optional boilerplate: without this call RECOMP_WATCHDOG_SECS is
     * silently inert, and the one diagnostic that tells a hang from slowness
     * does nothing while appearing to be set. */
    xbox_WatchdogStart();

    /* Log where the game thread is if frames stop (a freeze, not a crash). */
    stall_start();

    /* Sampling profiler; does nothing unless RECOMP_PROFILE is set. */
    prof_start();

    /* GPU rendering: hand the pushbuffer executor's decoded draws to Direct3D 11
     * (src/nv2a_d3d11_backend.c) instead of its CPU rasteriser. Only meaningful
     * with RECOMP_PB_EXEC; VEXX_GPU=cpu keeps the CPU rasteriser. */
    if (getenv("RECOMP_PB_EXEC")) {
        extern void vexx_gpu_backend_install(void);
        vexx_gpu_backend_install();
    }

    /* The North American game never asks the console for its language: a start-up
     * routine copies the "American" entry of its language table (0x002434A8)
     * into the current language. Put another entry there before it runs, and
     * the game loads its text from that language's folder on the disc. */
    {
        const char *lang = getenv("VEXX_LANGUAGE");   /* set from [game] language= */
        uint32_t from = 0;
        if (lang && !_stricmp(lang, "french"))  from = 0x002434B0u;
        if (lang && !_stricmp(lang, "german"))  from = 0x002434B4u;
        if (lang && !_stricmp(lang, "spanish")) from = 0x002434BCu;
        if (lang && !_stricmp(lang, "italian")) from = 0x002434C0u;
        if (from) {
            static const uint32_t american[] = { 0x002434A8u, 0x0021D8D0u, 0x0021D8D4u };
            uint32_t name = *(const uint32_t *)((uintptr_t)from + g_xbox_mem_offset);
            int i;
            for (i = 0; i < 3; i++)
                *(uint32_t *)((uintptr_t)american[i] + g_xbox_mem_offset) = name;
            printf("Language: %s\n", lang);
        }
    }

    /* Step 7: Call the recompiled entry point */
    printf("\nStarting game...\n");
    fflush(stdout);

    xbe_entry_point();

    printf("\nGame returned. Cleaning up...\n");

    /* Cleanup */
    xbox_kernel_shutdown();
    xbox_MemoryLayoutShutdown();
    free(xbe_data);

    return 0;
}

/* ── XBE Loading ───────────────────────────────────────────── */

static BOOL load_xbe(const char *path, void **out_data, size_t *out_size)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "Cannot open XBE: %s\n", path);
        return FALSE;
    }

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    if (size <= 0) {
        fclose(f);
        return FALSE;
    }

    void *data = malloc((size_t)size);
    if (!data) {
        fclose(f);
        return FALSE;
    }

    if (fread(data, 1, (size_t)size, f) != (size_t)size) {
        free(data);
        fclose(f);
        return FALSE;
    }

    fclose(f);
    *out_data = data;
    *out_size = (size_t)size;
    return TRUE;
}

/* Console entry point (for debugging -- lets you see printf output) */
int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return WinMain(GetModuleHandle(NULL), NULL, GetCommandLineA(), SW_SHOW);
}
