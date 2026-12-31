/**
 * Manual function overrides and ICALL diagnostics
 *
 * This file provides:
 *   - recomp_lookup_manual()  : intercept specific Xbox VAs with hand-written code
 *   - recomp_icall_fail_log() : log when an indirect call target can't be resolved
 *   - ICALL trace ring buffer  : globals used by the RECOMP_ICALL macro
 *
 * The recomp pipeline generates an auto-dispatch table (recomp_lookup) that
 * resolves most function addresses. recomp_lookup_manual() is called FIRST,
 * giving you a chance to override any function with a custom implementation.
 *
 * Common reasons to add manual overrides:
 *   - Trace a function to understand call flow (wrap the generated version)
 *   - Fix a function the lifter translated incorrectly
 *   - Stub out a function that crashes (return early, set eax to a safe value)
 *   - Redirect a function to a native implementation (e.g., skip CRT init)
 *   - Intercept D3D/audio calls for custom rendering or sound
 */

#include <time.h>
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>   /* ptrdiff_t */

/* ── ICALL trace ring buffer ───────────────────────────────── */

/*
 * These globals are written by the RECOMP_ICALL macro (defined in
 * recomp_types.h) every time an indirect call is dispatched. When a
 * crash occurs, the VEH handler or recomp_icall_fail_log() can dump
 * the last 16 call targets to help you trace what happened.
 *
 * The runtime owns them: xbox_kernel defines all three in
 * src/kernel/xbox_memory_layout.c, and recomp_types.h declares them extern.
 * Declare, do not define -- a definition here as well is a duplicate symbol,
 * and a project copied from this template failed to link on all three:
 *
 *   xbox_memory_layout.obj : error LNK2005: g_icall_count already defined
 *                            in recomp_manual.obj
 */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;
extern volatile uint64_t g_icall_count;

typedef void (*recomp_func_t)(void);

/* ── Register state (defined in xbox_memory_layout.c) ──────── */

/* The guest registers are thread-local (RECOMP_TLS in recomp_types.h); a plain
 * extern here would name a different object. Same conditions as there. */
#if defined(_MSC_VER)
#  define VEXX_TLS __declspec(thread)
#elif defined(__GNUC__) || defined(__clang__)
#  define VEXX_TLS __thread
#else
#  define VEXX_TLS _Thread_local
#endif
#ifndef RECOMP_FIXED_REGS   /* else recomp_host_regs.h has them */
extern VEXX_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern VEXX_TLS uint32_t g_ebx, g_esi, g_edi;
#endif
extern ptrdiff_t g_xbox_mem_offset;

/* ── Vexx: XDK Direct3D fence semaphore ────────────────────── */

/*
 * Vexx statically links the XDK's D3D. D3D tracks GPU progress through a
 * semaphore: it emits BACK_END_WRITE_SEMAPHORE_RELEASE (method 0x1D70) with a
 * fence number after each batch, and its fence wait spins until the semaphore
 * reaches the fence it needs. The pushbuffer executor (RECOMP_PB_EXEC) only
 * writes those releases somewhere once the project tells it where, and nothing
 * did -- so the semaphore stayed at 3, and the first fence wait (for 5) spun
 * forever inside D3D under device creation. Watchdog evidence: guest stack in
 * 0x00191ED0's loop, edx = 0x80001000 (the semaphore), NV2A USER PUT == GET.
 *
 * Title-specific addresses (found by disassembling default.xbe):
 *   0x0019C548  global pointer to the D3D device
 *   device+0x2C write sequence, device+0x30 pointer to the GPU semaphore
 *   0x00191D20  D3D insert-fence: writes the 0x1D70 release into the pushbuffer
 *   0x00191DD0  D3D_BlockOnTime: the fence wait
 *
 * Both are hooked with entry hooks (sub_X_enter runs at the top of the
 * generated sub_X for every caller; the game's own code stays generated).
 * Insert-fence always runs before the executor can see a release, so the
 * target is in place before the first value needs writing. The address is
 * re-checked on every call because D3D rewrites the field on device reset.
 * See xboxrecomp/docs/technical/d3d8ltcg-device-context.md.
 */
#define VEXX_D3D_DEVICE_PTR  0x0019C548u
#define VEXX_D3D_DEV_SEMA    0x30u

extern void nv2a_pb_set_semaphore_target(uint32_t guest_va);

static uint32_t vexx_guest_rd32(uint32_t va)
{
    return *(volatile uint32_t *)((uintptr_t)va + g_xbox_mem_offset);
}

static void vexx_sync_gpu_semaphore(void)
{
    static uint32_t s_registered;
    uint32_t dev = vexx_guest_rd32(VEXX_D3D_DEVICE_PTR);
    uint32_t sema;

    if (!dev)
        return;
    sema = vexx_guest_rd32(dev + VEXX_D3D_DEV_SEMA);
    if (sema && sema != s_registered) {
        s_registered = sema;
        nv2a_pb_set_semaphore_target(sema);
        fprintf(stderr, "[D3D] GPU semaphore at 0x%08X (device 0x%08X, value %u)\n",
                sema, dev, vexx_guest_rd32(sema));
        fflush(stderr);
    }
}

/* D3D insert-fence */
void sub_00191D20_enter(void)
{
    vexx_sync_gpu_semaphore();
}

/* D3D_BlockOnTime (fence wait) */
void sub_00191DD0_enter(void)
{
    vexx_sync_gpu_semaphore();
}

/* ── Vexx: crash trace for the camera chain (temporary diagnostics) ──
 *
 * Crash: sub_00098170 reads [ecx+0x34] with ecx = 0xBEFFF938 -- the bit
 * pattern of the float -0.49995, not a pointer. The pointer travels
 *   0x98B70 (ecx = object, passes ebp+0x78 on the stack)
 *     -> 0x98980 (eax = object, stack arg 0 = that pointer)
 *       -> 0x97A90 (stack arg 2 = the pointer)
 *         -> 0x97F80 (eax = the pointer)
 *           -> 0x98170 (ecx = the pointer)      <- faults
 * and the Xbox code at each hop moves it faithfully, so one of the
 * translated hops does not. These entry hooks log the first time each hop
 * receives something that is not a guest pointer, with the registers and
 * stack arguments, so the log names the hop. Remove once found.
 */
static int vexx_is_ptr(uint32_t p)
{
    return (p >= 0x00010000u && p < 0x08000000u)       /* RAM; 128 MB is mapped, see main.c */
        || (p >= 0x80000000u && p < 0x84000000u);      /* contiguous window */
}

static void vexx_chain_bad(const char *fn, const char *what, uint32_t val)
{
    static volatile long s_logged;
    uint32_t esp = g_esp;
    if (s_logged >= 32)
        return;
    s_logged++;
    fprintf(stderr,
            "[CHAIN] %s: %s = 0x%08X is not a pointer | eax=%08X ecx=%08X edx=%08X "
            "ebx=%08X esi=%08X edi=%08X esp=%08X | ret=%08X a0=%08X a1=%08X a2=%08X a3=%08X\n",
            fn, what, val, g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi, esp,
            vexx_guest_rd32(esp), vexx_guest_rd32(esp + 4), vexx_guest_rd32(esp + 8),
            vexx_guest_rd32(esp + 12), vexx_guest_rd32(esp + 16));
    fflush(stderr);
}

/* 0x98B70: ecx = camera object */
void sub_00098B70_enter(void)
{
    if (!vexx_is_ptr(g_ecx)) vexx_chain_bad("98B70", "ecx(object)", g_ecx);
}

/* 0x98980: eax = object, [esp+4] = pointer */
void sub_00098980_enter(void)
{
    if (!vexx_is_ptr(g_eax)) vexx_chain_bad("98980", "eax(object)", g_eax);
    if (!vexx_is_ptr(vexx_guest_rd32(g_esp + 4)))
        vexx_chain_bad("98980", "arg0", vexx_guest_rd32(g_esp + 4));
}

/* 0x97A90: stdcall, 3 stack args; arg2 is the pointer */
void sub_00097A90_enter(void)
{
    if (!vexx_is_ptr(vexx_guest_rd32(g_esp + 12)))
        vexx_chain_bad("97A90", "arg2", vexx_guest_rd32(g_esp + 12));
}

/* 0x97F80: eax = pointer */
void sub_00097F80_enter(void)
{
    if (!vexx_is_ptr(g_eax)) vexx_chain_bad("97F80", "eax", g_eax);
}

/* 0x98170: ecx = pointer (faults at fld [ecx+0x34]) */
void sub_00098170_enter(void)
{
    if (!vexx_is_ptr(g_ecx)) vexx_chain_bad("98170", "ecx", g_ecx);
}

/* ── Manual function overrides ─────────────────────────────── */

/*
 * Return a function pointer to override the given Xbox VA, or NULL
 * to fall through to the auto-generated dispatch table.
 *
 * This is called on every indirect call (RECOMP_ICALL) and every
 * direct call through the dispatch table, so keep it fast. A chain
 * of if-statements on uint32_t compiles to a simple comparison
 * sequence; for large override tables, consider a sorted array
 * with binary search.
 *
 * Examples of common override patterns:
 *
 *   // Trace wrapper: log entry/exit around the generated function
 *   extern void sub_00012345(void);
 *   static void traced_sub_00012345(void) {
 *       fprintf(stderr, "[TRACE] sub_00012345 entered, eax=0x%08X\n", g_eax);
 *       sub_00012345();
 *       fprintf(stderr, "[TRACE] sub_00012345 returned, eax=0x%08X\n", g_eax);
 *   }
 *
 *   // Stub: skip a function entirely (return 0 in eax)
 *   static void stub_00067890(void) {
 *       g_eax = 0;
 *   }
 *
 *   // Fix: replace a broken lifted function with correct C
 *   static void fixed_sub_000ABCDE(void) {
 *       // Read arguments from stack/registers per calling convention
 *       uint32_t arg1 = g_ecx;
 *       uint32_t arg2 = MEM32(g_esp + 4);
 *       // ... correct implementation ...
 *       g_eax = result;
 *   }
 */
recomp_func_t recomp_lookup_manual(uint32_t xbox_va)
{
    /*
     * TODO: Add your overrides here. Examples:
     *
     * if (xbox_va == 0x00012345) return traced_sub_00012345;
     * if (xbox_va == 0x00067890) return stub_00067890;
     * if (xbox_va == 0x000ABCDE) return fixed_sub_000ABCDE;
     */

    (void)xbox_va;
    return (recomp_func_t)0;
}

/* ── ICALL failure logging ─────────────────────────────────── */

/*
 * Called when RECOMP_ICALL cannot resolve a target address.
 * This usually means one of:
 *   - A vtable dispatch to an address not in the dispatch table
 *   - A function pointer loaded from uninitialized or corrupt memory
 *   - A kernel thunk address that the bridge doesn't handle
 *
 * During early bring-up you will see many of these. Most are harmless
 * (the ICALL macro pops the dummy return address and continues).
 * Focus on the ones that cause crashes or incorrect behavior.
 */
void recomp_icall_fail_log(uint32_t va)
{
    fprintf(stderr, "[ICALL] Failed to resolve VA 0x%08X (total calls: %llu)\n",
            va, (unsigned long long)g_icall_count);

    /* Dump last 16 call targets from the ring buffer */
    fprintf(stderr, "  Recent ICALL targets:\n");
    for (int i = 0; i < 16; i++) {
        int idx = (g_icall_trace_idx - 16 + i) & 15;
        if (g_icall_trace[idx])
            fprintf(stderr, "    [%2d] 0x%08X\n", i, g_icall_trace[idx]);
    }
    fflush(stderr);
}

/* An indirect call whose target is not code: a null or wild function pointer.
 *
 * Skipping these is right -- calling a data address is worse -- but skipping
 * them *silently* is not. They almost always arrive inside a loop, so the
 * symptom is a hang with no output rather than a diagnosable null vtable call.
 *
 * Rate-limited per address: a spin can produce millions of these, and the
 * useful information is which addresses occur, not how often.
 */
void recomp_icall_not_code_log(uint32_t va)
{
    enum { SLOTS = 16 };
    static uint32_t seen[SLOTS];
    static uint64_t hits[SLOTS];
    static int count;
    int i;

    for (i = 0; i < count; i++)
        if (seen[i] == va)
            break;
    if (i == count) {
        if (count == SLOTS)
            return;
        seen[count] = va;
        hits[count] = 0;
        count++;
    }
    hits[i]++;
    /* Report at 1, 10, 100, 1000 ... rather than once. A single line says a
     * wild pointer was skipped; the progression says it is being skipped in a
     * loop, which is the difference between a curiosity and the reason the
     * title is hung. */
    {
        uint64_t n = hits[i];
        while (n >= 10 && n % 10 == 0)
            n /= 10;
        if (n != 1)
            return;
    }
    fprintf(stderr, "[ICALL] target 0x%08X is not code -- skipped %llu time(s) "
                    "(null or wild function pointer, at call #%llu)\n",
            va, (unsigned long long)hits[i],
            (unsigned long long)g_icall_count);
    /* Who called: the return address is on top of the guest stack, the
     * callers' below it (with some stale values between). */
    {
        uint32_t k, shown = 0, v;
        fprintf(stderr, "[ICALL]   called from:");
        for (k = 0; k < 400 && shown < 14; k++) {
            v = vexx_guest_rd32(g_esp + k * 4);
            if (v >= 0x11000u && v < 0x1FE000u) {
                fprintf(stderr, " %08X", v);
                shown++;
            }
        }
        fprintf(stderr, "\n");
    }
    fflush(stderr);
}

/* ── Untranslated instructions ───────────────────────────────────────────
 *
 * The lifter emits RECOMP_UNIMPL(text, va) at every instruction it has no
 * translation for, in place of the bare comment it used to leave. The
 * instruction is still a no-op; this only stops the omission being silent.
 * RECOMP_UNIMPL_TRAP=1 aborts at the first hit, at the guest address of the
 * cause rather than wherever the damage surfaces. */
#include <stdlib.h>

void recomp_unimpl(const char *text, uint32_t va)
{
    static int printed;
    const char *trap = getenv("RECOMP_UNIMPL_TRAP");
    int stop = trap && *trap && *trap != '0';

    if (printed < 50 || stop) {
        printed++;
        fprintf(stderr,
                "[UNIMPL] untranslated instruction REACHED: `%s` at 0x%08X"
                " (a no-op; set RECOMP_UNIMPL_TRAP=1 to stop here)\n",
                text, va);
        fflush(stderr);
    }
    if (stop) abort();
}

/* ── Vexx: true widescreen ───────────────────────────────────
 *
 * The game has no 16:9 code: shown at 16:9 its picture is only stretched.
 * Its cameras (0x1B4 bytes) hold the horizontal field of view in radians at
 * +0xEC and derive the vertical one from it, the viewport (+0xD8..+0xE4, left
 * top right bottom) and a pixel aspect (+0xE8).
 *
 * Widening tan(fov/2) by k and dividing the pixel aspect by k gives a view
 * that is k times wider and exactly as tall, which the presenter's stretch
 * then turns into square pixels again. The camera's stored values are only
 * changed while the four functions that turn them into a projection or a
 * visibility test run, and put back after, so game code that reads or animates
 * a field of view never sees the wide one.
 *
 *   0x000115C0  makes a camera current: copies it to 0x24FCE8, sets matrices
 *   0x0001A880  the cached projection scales (x at arg 0)
 *   0x0001B3E0, 0x0001C1F0  sphere / box in view
 */
#include <math.h>
extern float vexx_view_widen(void);           /* 1 = as made; nv2a_d3d11_backend.c */
extern void sub_000115C0_gen(void);
extern void sub_0001A880_gen(void);
extern void sub_0001B3E0_gen(void);
extern void sub_0001C1F0_gen(void);

#define CAM_LEFT 0xD8u
#define CAM_ASPECT 0xE8u
#define CAM_FOV 0xECu
#define VEXX_CUR_CAMERA 0x24FCE8u

typedef struct { uint32_t cam, aspect, fov; } WideSave;
static WideSave s_wide;                       /* the camera widened now; cam 0 = none */

static void vexx_guest_wr32(uint32_t va, uint32_t v)
{
    *(volatile uint32_t *)((uintptr_t)va + g_xbox_mem_offset) = v;
}
static float vexx_rdf(uint32_t va) { union { uint32_t u; float f; } c; c.u = vexx_guest_rd32(va); return c.f; }
static void vexx_wrf(uint32_t va, float f) { union { uint32_t u; float f; } c; c.f = f; vexx_guest_wr32(va, c.u); }

/* How much wider this camera should see: only cameras drawing to the screen's
 * 640-wide picture; shadow and reflection cameras draw to square textures. */
static float cam_widen(uint32_t cam)
{
    float k = vexx_view_widen();
    int w;
    if (k == 1.0f || !vexx_is_ptr(cam)) return 1.0f;
    w = (int)(vexx_guest_rd32(cam + CAM_LEFT + 8) - vexx_guest_rd32(cam + CAM_LEFT));
    return w >= 600 ? k : 1.0f;
}

static WideSave wide_begin(uint32_t cam)
{
    WideSave old = s_wide;
    float k, t;
    if (old.cam == cam && cam) return old;    /* already wide */
    k = cam_widen(cam);
    s_wide.cam = 0;
    if (k == 1.0f) return old;
    s_wide.cam = cam;
    s_wide.aspect = vexx_guest_rd32(cam + CAM_ASPECT);
    s_wide.fov = vexx_guest_rd32(cam + CAM_FOV);
    t = tanf(vexx_rdf(cam + CAM_FOV) * 0.5f);
    vexx_wrf(cam + CAM_FOV, 2.0f * atanf(t * k));
    vexx_wrf(cam + CAM_ASPECT, vexx_rdf(cam + CAM_ASPECT) / k);
    return old;
}

static void wide_end(WideSave old)
{
    if (s_wide.cam && s_wide.cam != old.cam) {
        vexx_guest_wr32(s_wide.cam + CAM_ASPECT, s_wide.aspect);
        vexx_guest_wr32(s_wide.cam + CAM_FOV, s_wide.fov);
    }
    s_wide = old;
}

void sub_000115C0(void)
{
    uint32_t cam = vexx_guest_rd32(g_esp + 4);
    WideSave old = wide_begin(cam), now = s_wide;
    sub_000115C0_gen();
    if (now.cam == cam && cam) {              /* its copy keeps the game's values */
        vexx_guest_wr32(VEXX_CUR_CAMERA + CAM_ASPECT, now.aspect);
        vexx_guest_wr32(VEXX_CUR_CAMERA + CAM_FOV, now.fov);
    }
    wide_end(old);
}

void sub_0001B3E0(void)
{
    WideSave old = wide_begin(g_ecx);
    sub_0001B3E0_gen();
    wide_end(old);
}

void sub_0001C1F0(void)
{
    WideSave old = wide_begin(g_ecx);
    sub_0001C1F0_gen();
    wide_end(old);
}

/* This one caches its result in the camera, so it always works on the game's
 * own values and the answer is widened on the way out. */
void sub_0001A880(void)
{
    uint32_t cam = g_esi, out = vexx_guest_rd32(g_esp + 4);
    float k = cam_widen(cam);
    WideSave w = s_wide;
    if (w.cam == cam && cam) {
        vexx_guest_wr32(cam + CAM_ASPECT, w.aspect);
        vexx_guest_wr32(cam + CAM_FOV, w.fov);
        s_wide.cam = 0;
    }
    sub_0001A880_gen();
    if (w.cam == cam && cam) wide_begin(cam);
    if (k != 1.0f) vexx_wrf(out, vexx_rdf(out) / k);
}

/* ── Vexx: Quit at high frame rates ────────────────────────────
 *
 * Quit -> Yes sometimes went back to the level. The pause screen's script
 * resets the game's variables, which ends the pause, and 10 ms later loads the
 * title level. The pause screen is put to sleep with it, so that last
 * step only ever happened if it fell due in the same frame: always at 60 fps,
 * never when a frame takes under 10 ms.
 *
 * 0x00056330 counts one timed step down (esi = the step: countdown at +4, runs
 * left at +0x14; args: frame time, level). On a level told to close (+0x311)
 * or to go to sleep (+0x312: it stays loaded, as the pause screen does), a
 * step on its last run and due within one 60 fps frame runs now, exactly as
 * it does at 60 fps.
 *
 * The memory card screens need the same for a second reason. The space check
 * after the title screen sets a variable to -1 from a 10 ms step, and its
 * watcher reads it once, about five frames after the screen opens (event 0x1D
 * from sub_000AE790). Above some 400 frames a second the watcher read first,
 * nothing asked again and the screen stayed black.
 */
static int guest_str_has(uint32_t str, const char *what);

void sub_00056330_enter(void)
{
    uint32_t level = vexx_guest_rd32(g_esp + 8);
    float dt = vexx_rdf(g_esp + 4), left;
    if (!vexx_is_ptr(level) || !vexx_is_ptr(g_esi)
        || vexx_guest_rd32(g_esi + 0x14) != 1)
        return;
    left = vexx_rdf(g_esi + 4);
    if (left > dt && left <= 1.0f / 60.0f
        && ((vexx_guest_rd32(level + 0x310) & 0x00FFFF00u)
            || guest_str_has(vexx_guest_rd32(level + 0x2C), "\\memorycard\\")))
        vexx_wrf(g_esi + 4, dt);
}

/* ── Vexx: the game runs ahead of the renderer ──────────────────
 *
 * D3D's KickOff (0x00191BD0, ecx = device) asks the memory controller to flush
 * its write buffer (0x100410 bit 16), spins until that is done, and then moves
 * DMA_PUT (+0x40 of the channel at +0x17BC). The flush takes nanoseconds on
 * the console. Here the thread that draws answers it between commands, so
 * every kickoff waited for whatever was being drawn. Memory is coherent here:
 * there is nothing to flush, and the kickoff only has to move PUT. What does
 * keep the game off data still in use, its fences and the ring's GET, is
 * reported as the drawing gets there.
 *
 * With the game ahead, D3D_BlockOnTime (0x00191DD0) has real waits to do. For
 * a fence 0x2000 bytes or more away it plants a software method in the ring
 * and sleeps on the event its interrupt handler sets, which nothing here
 * raises; for a nearer one it polls the fence. 0x00191A10 (its only caller is
 * that wait) returns the distance: always near.
 *
 * VEXX_AHEAD=0: as before.
 */
extern void xbox_Nv2aKicked(void);            /* wakes the drawing thread; toolkit */
extern int  xbox_HostPaused(void);
static int vexx_ahead(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("VEXX_AHEAD"); on = !e || *e != '0'; }
    return on;
}

extern void sub_00191A10_gen(void);
#ifdef _WIN32
#include <stdlib.h>
#include <windows.h>
#endif
#ifndef _WIN32
/* The game polls the fence in a loop while it waits for the GPU thread. On a
 * four-core handheld a core spent on that is heat and nothing else, so the
 * wait is done here, asleep, and the loop finds the fence reached. Called from
 * inside BlockOnTime after it has sent the commands: esi is the device and edi
 * the fence. The limit only hands a stuck fence back to the game's own loop. */
static void vexx_fence_wait(void)
{
    uint32_t seq = vexx_guest_rd32(g_esi + 0x2C), sema = vexx_guest_rd32(g_esi + VEXX_D3D_DEV_SEMA);
    int i;
    for (i = 0; i < 4000 && seq - g_edi < seq - vexx_guest_rd32(sema); i++) {
        struct timespec ts = { 0, 60000 };
        if (i < 4) continue;
        nanosleep(&ts, NULL);
    }
}
#else
/* Windows: the same, for the same reason (a core of a laptop, and its fan).
 * A short spin covers the fences that are about to be reached; after that the
 * thread sleeps about half a millisecond at a time. A plain Sleep(1) can be
 * 2 ms, so use a high resolution timer where Windows has one (10 1803 on).
 * VEXX_FENCE_SPIN=1: leave the waiting to the game's own loop, as before. */
static void vexx_fence_wait(void)
{
    static HANDLE timer;
    static int spin = -1;
    static LARGE_INTEGER hz;
    LARGE_INTEGER start, now;
    uint32_t seq, dev = g_esi;

    if (spin < 0) {
        const char *e = getenv("VEXX_FENCE_SPIN");
        spin = e && *e && *e != '0';
        QueryPerformanceFrequency(&hz);
        timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* high resolution */,
                                       TIMER_ALL_ACCESS);
    }
    if (spin) return;
    seq = vexx_guest_rd32(dev + 0x2C);
    QueryPerformanceCounter(&start);
    while (seq - g_edi < seq - vexx_guest_rd32(vexx_guest_rd32(dev + VEXX_D3D_DEV_SEMA))) {
        QueryPerformanceCounter(&now);
        if (now.QuadPart - start.QuadPart < hz.QuadPart / 10000) {          /* 0.1 ms */
            YieldProcessor();
            continue;
        }
        if (xbox_HostPaused()) {                                            /* held in the background */
            Sleep(5);
            QueryPerformanceCounter(&start);
            continue;
        }
        if (now.QuadPart - start.QuadPart > hz.QuadPart / 4) return;       /* stuck */
        {
            LARGE_INTEGER due;
            due.QuadPart = -3000;                                           /* 0.3 ms */
            if (timer && SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE))
                WaitForSingleObject(timer, 5);
            else
                Sleep(1);
        }
    }
}
#endif

void sub_00191A10(void)
{
    if (!vexx_ahead()) { sub_00191A10_gen(); return; }
    vexx_fence_wait();
    g_eax = 0;
    g_esp += 4;
}

extern void sub_00191BD0_gen(void);
extern void sub_0018DE40(void);
void sub_00191BD0(void)
{
    uint32_t dev = g_ecx, flags = vexx_guest_rd32(dev + 8), put;
    if (!vexx_ahead() || (flags & 0x2000)) { sub_00191BD0_gen(); return; }
    put = vexx_guest_rd32(flags & 4 ? dev + 0x358 : dev) & 0x0FFFFFFFu;
#ifndef _MSC_VER                                  /* the commands, then PUT; x86 keeps that order */
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
    vexx_guest_wr32(vexx_guest_rd32(dev + 0x17BC) + 0x40, put);
    xbox_Nv2aKicked();
    if (vexx_guest_rd32(0x0019C0A0)) {
        do { g_esp -= 4; vexx_guest_wr32(g_esp, 0x00191C3Du); sub_0018DE40(); } while (g_eax);
        vexx_guest_wr32(dev + 8, vexx_guest_rd32(dev + 8) | 0x2000);
    }
    g_eax = dev; g_edx = put; g_ecx = dev;
    g_esp += 4;
}

/* ── Vexx: a texture that is no longer one ─────────────────────
 *
 * A sprite's texture number (0x000E8370) led to rubbish in the game's texture
 * table ([0x0024F1A8]; 48 bytes a record, the D3D texture at +0x14) and D3D's
 * SetTexture (0x0018DC90; args: stage, texture) wrote through it. The number
 * came from a record our renderer had written a picture over (fixed: see
 * owner_gone in the renderers). This stays as a net under anything else that
 * spoils a record: draw without the texture and log what there is to know. */
void sub_0018DC90_enter(void)
{
    static int said;
    uint32_t tex = vexx_guest_rd32(g_esp + 8), pool, i;

    if (!tex) return;
    i = vexx_guest_rd32(g_esp);         /* D3D itself binds surfaces this way */
    if (i >= 0x0018C000u && i < 0x0019EB00u) return;
    if (!(tex & 3) && ((tex >= 0x10000u && tex < 0x08000000u) || (tex >= 0x80000000u && tex < 0x84000000u))
        && (vexx_guest_rd32(tex) & 0x70000u) == 0x40000u)      /* D3DCOMMON_TYPE_TEXTURE */
        return;
    *(volatile uint32_t *)((uintptr_t)(g_esp + 8) + g_xbox_mem_offset) = 0;
    if (said++ >= 8) return;
    pool = vexx_guest_rd32(0x24F1A8);
    fprintf(stderr, "[TEX] stage %u: %08X is not a texture, drawn without; from %08X, number %d (%08X), table %08X of %u\n",
            vexx_guest_rd32(g_esp + 4), tex, vexx_guest_rd32(g_esp), (int)g_edi, g_edi,
            vexx_is_ptr(pool) ? vexx_guest_rd32(pool) : 0, vexx_is_ptr(pool) ? vexx_guest_rd32(pool + 4) : 0);
    fprintf(stderr, "[TEX]  sprite %08X:", g_esi);
    for (i = 0; i < 0x40 && vexx_is_ptr(g_esi); i += 4) fprintf(stderr, " %08X", vexx_guest_rd32(g_esi + i));
    /* its frames: +0x0C how many (10 bits), +0x1C the first, 32 bytes each,
     * the texture number at +0x18 */
    pool = vexx_is_ptr(g_esi) ? vexx_guest_rd32(g_esi + 0x1C) : 0;
    fprintf(stderr, "\n[TEX]  frames at %08X:", pool);
    for (i = 0; i < 0x80 && vexx_is_ptr(pool); i += 4) fprintf(stderr, " %08X", vexx_guest_rd32(pool + i));
    fprintf(stderr, "\n[TEX]  stack:");
    for (i = 0; i < 0x80; i += 4) fprintf(stderr, " %08X", vexx_guest_rd32(g_esp + i));
    fprintf(stderr, "\n");
    fflush(stderr);
}

/* ── Vexx: an arena without its referee ────────────────────────
 *
 * w6_minigame_fighthar, started directly, never creates the object its world
 * keeps at +0x350 (set up by 0x0017F160), and 0x00164F30 calls a method on it
 * when bit 0x10 of the world's +0x48 is set: a call to address 0 that left the
 * stack askew and crashed. Skip that call by clearing the bit. The arena then
 * stays up, but with nothing to play: how the game would set up a match there
 * is not known. */
void sub_00164F30_enter(void)
{
    uint32_t world = vexx_guest_rd32(g_ecx + 0x5C), bits;
    static int said;

    if (!world || vexx_guest_rd32(world + 0x350)) return;
    bits = vexx_guest_rd32(world + 0x48);
    if (!(bits & 0x10u)) return;
    *(volatile uint32_t *)((uintptr_t)(world + 0x48) + g_xbox_mem_offset) = bits & ~0x10u;
    if (!said++) {
        fprintf(stderr, "[MG] no referee in this arena: call skipped\n");
        fflush(stderr);
    }
}

/* ── Vexx: level select (the F10 menu) ─────────────────────────
 *
 * The menu asks from the window's thread; the game's own per-frame update
 * (0x00120850, ecx = the game object) picks it up and changes level the way
 * the game does it itself: 0x0011FCD0 (ecx = game; args: level file, start
 * point) closes every open level and queues the new one. Everything set up
 * when the save was loaded stays, which is what the pause menu needs.
 *
 * Game object: +0x10/+0x14 the open levels (a level's name is at +0x2C),
 * +0x2C the queued level's name, +0x184 the front end's variables, whose
 * pause state is at [[+0x184]+4]+0x28 (0 = playing).
 */
#include <stdlib.h>
#include <string.h>
extern void sub_0011FCD0(void);
static char s_level_path[160];
static volatile long s_level_wanted;          /* 1 = s_level_path is ready */
static volatile int s_level_state = 1;        /* 0 ready, 1 no game running, 2 paused, 3 changing */

static char s_level_queued[96];               /* what the game has in line, for the log */

int vexx_level_state(void) { return s_level_state; }

int vexx_level_request(const char *path)
{
    if (s_level_state != 0 || s_level_wanted) {
        fprintf(stderr, "[LEVEL] not now (state %d, pending %d, queued \"%s\")\n",
                s_level_state, (int)s_level_wanted, s_level_queued);
        return 0;
    }
    snprintf(s_level_path, sizeof s_level_path, "$\\%s", path);
    s_level_wanted = 1;
    return 1;
}

static int guest_str_has(uint32_t str, const char *what)
{
    char b[128];
    int i;
    if (!vexx_is_ptr(str)) return 0;
    for (i = 0; i < (int)sizeof b - 1; i++) {
        char ch = *(volatile char *)((uintptr_t)str + i + g_xbox_mem_offset);
        if (!ch) break;
        b[i] = (char)(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
    }
    b[i] = 0;
    return strstr(b, what) != NULL;
}

static int level_state_now(uint32_t game)
{
    uint32_t first = vexx_guest_rd32(game + 0x10), end = vexx_guest_rd32(game + 0x14), p, v;
    int world = 0;
    p = vexx_guest_rd32(game + 0x2C);
    if (vexx_is_ptr(p) && vexx_guest_rd32(p - 8)) {
        if (s_level_state != 3) {
            int i;
            for (i = 0; i < (int)sizeof s_level_queued - 1; i++)
                if (!(s_level_queued[i] = *(volatile char *)((uintptr_t)p + i + g_xbox_mem_offset))) break;
            fprintf(stderr, "[LEVEL] the game queued \"%s\"\n", s_level_queued);
        }
        return 3;
    }
    if (!vexx_is_ptr(first) || end <= first || end - first > 0x400) return 1;
    for (p = first; p < end; p += 4) {
        uint32_t lv = vexx_guest_rd32(p);
        if (vexx_is_ptr(lv) && guest_str_has(vexx_guest_rd32(lv + 0x2C), "\\world")
            && !guest_str_has(vexx_guest_rd32(lv + 0x2C), "gate_beta")) world = 1;
    }
    if (!world) return 1;
    v = vexx_guest_rd32(game + 0x184);
    if (!vexx_is_ptr(v) || !vexx_is_ptr(v = vexx_guest_rd32(v + 4))) return 1;
    {
        /* The main menu clears the pause state when a game starts. A test
         * started in a level (VEXX_BOOT_LEVEL) skips that: it stays at 1. */
        static int booted = -1;
        if (booted < 0) booted = getenv("VEXX_BOOT_LEVEL") != NULL;
        if (booted) return 0;
    }
    return vexx_guest_rd32(v + 0x28) ? 2 : 0;
}

/* VEXX_TOUR=<file>: a test run through many levels. The file lists level
 * paths, one per line, as in the disc's Game.txt ("data\levels\..."). Each is
 * played for VEXX_TOUR_SECS (default 12) once it is running, then the next is
 * asked for as the F10 menu would. One "[TOUR]" line per level says how long
 * the load took and the frame rate; tools/level_tour.py reads them. Start in a
 * level (VEXX_BOOT_LEVEL, Windows) or start a game by hand: the front end is
 * not one. */
#ifdef _WIN32
#include <windows.h>
extern volatile LONG vexx_flip_count;
static double tour_ms(void)
{
    static LARGE_INTEGER hz;
    LARGE_INTEGER c;
    if (!hz.QuadPart) QueryPerformanceFrequency(&hz);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)hz.QuadPart;
}
#else
#include <time.h>
extern volatile long vexx_flip_count;
static double tour_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}
#endif

static void tour_step(void)
{
    static FILE *list;
    static int off;
    static unsigned secs;
    static char now[160] = "(boot)";
    static double asked, running, last, worst;
    static long flips;
    static int slow;
    double t = tour_ms();
    char line[160];

    if (off) return;
    if (!list) {
        const char *f = getenv("VEXX_TOUR"), *n = getenv("VEXX_TOUR_SECS");
        if (!f || !*f || !(list = fopen(f, "r"))) { off = 1; return; }
        secs = n && atoi(n) > 0 ? (unsigned)atoi(n) : 12;
        asked = t;
    }
    if (s_level_state != 0 || s_level_wanted) { running = 0; return; }
    if (!running) {
        running = t;
        flips = vexx_flip_count;
        last = t;
        worst = 0;
        slow = 0;
        fprintf(stderr, "[TOUR] running %s after %.1f s\n", now, (t - asked) / 1000.0);
        fflush(stderr);
    }
    {   /* time between two game updates */
        double ms = t - last;
        last = t;
        if (ms > worst) worst = ms;
        if (ms > 25.0) slow++;
        if (ms > 50.0) fprintf(stderr, "[TOUR] frame of %.0f ms, %.1f s in\n", ms, (t - running) / 1000.0);
    }
    if (t - running < secs * 1000.0) return;
    fprintf(stderr, "[TOUR] done %s: %.1f fps over %.1f s, worst %.0f ms, %d over 25 ms\n", now,
            (vexx_flip_count - flips) * 1000.0 / (t - running), (t - running) / 1000.0, worst, slow);
    do {
        if (!fgets(line, sizeof line, list)) {
            fprintf(stderr, "[TOUR] finished\n");
            fflush(stderr);
            off = 1;
            return;
        }
        line[strcspn(line, "\r\n")] = 0;
    } while (!line[0] || line[0] == '#');
    snprintf(now, sizeof now, "%s", line);
    asked = t;
    running = 0;
    vexx_level_request(line);
    fflush(stderr);
}

void sub_00120850_enter(void)
{
    uint32_t game = g_ecx, sv[8], name, i;
    s_level_state = level_state_now(game);
    tour_step();
    if (!s_level_wanted) return;
    if (s_level_state != 0) {
        if (s_level_state == 1) s_level_wanted = 0;
        return;
    }
    fprintf(stderr, "[LEVEL] changing to %s\n", s_level_path);
    fflush(stderr);
    sv[0] = g_eax; sv[1] = g_ecx; sv[2] = g_edx; sv[3] = g_ebx; sv[4] = g_esi; sv[5] = g_edi; sv[6] = g_esp;
    g_esp -= 256;                             /* the strings, below the caller's frame */
    name = g_esp + 32;
    for (i = 0; ; i++) {
        *(volatile char *)((uintptr_t)name + i + g_xbox_mem_offset) = s_level_path[i];
        if (!s_level_path[i]) break;
    }
    vexx_guest_wr32(g_esp + 16, 0);
    i = g_esp + 16;
    g_esp -= 4; vexx_guest_wr32(g_esp, i);    /* start point: "", the level's default */
    g_esp -= 4; vexx_guest_wr32(g_esp, name);
    g_esp -= 4; vexx_guest_wr32(g_esp, 0);    /* return address */
    g_ecx = game;
    sub_0011FCD0();
    g_eax = sv[0]; g_ecx = sv[1]; g_edx = sv[2]; g_ebx = sv[3]; g_esi = sv[4]; g_edi = sv[5]; g_esp = sv[6];
    s_level_state = 3;
    s_level_wanted = 0;
}

/* ── Vexx: language ────────────────────────────────────────────
 *
 * The North American game never asks the console for its language: a start-up
 * routine copies the "American" entry of its language table (0x002434A8) into
 * the current language. Put another entry there before it runs, and the game
 * loads its text from that language's folder on the disc. VEXX_LANGUAGE is set
 * from [game] language= in the ini. Called before the entry point.
 *
 * The European game does the same for its text, and also asks the console:
 * its scripts choose each cutscene's language by the answer. So the console
 * says the same language. */
extern void xbox_SetLanguage(unsigned language);
void vexx_language_apply(void)
{
    static const struct { const char *name; uint32_t entry; unsigned id; } k[] = {
        { "french", 0x002434B0u, 4 }, { "german", 0x002434B4u, 3 },
        { "spanish", 0x002434BCu, 5 }, { "italian", 0x002434C0u, 6 },
    };
    static const uint32_t american[] = { 0x002434A8u, 0x0021D8D0u, 0x0021D8D4u };
    const char *e = getenv("VEXX_LANGUAGE");
    char lang[16];
    size_t i, j;

    if (!e || !*e) return;
    for (i = 0; e[i] && i < sizeof lang - 1; i++) lang[i] = (char)(e[i] >= 'A' && e[i] <= 'Z' ? e[i] + 32 : e[i]);
    lang[i] = 0;
    for (i = 0; i < sizeof k / sizeof *k; i++) {
        uint32_t name;
        if (strcmp(lang, k[i].name)) continue;
        name = vexx_guest_rd32(k[i].entry);
        for (j = 0; j < 3; j++) vexx_guest_wr32(american[j], name);
        xbox_SetLanguage(k[i].id);
        printf("Language: %s\n", lang);
    }
}

/* Called where the game loads an x87 control word asking for single precision.
 * The optimised generated code (tools/optimize_gen.py) leaves out the rounding
 * that would take, because the game has not been seen to ask. */
void recomp_fp_single_precision(void)
{
    static int said;
    if (said) return;
    said = 1;
    fprintf(stderr, "[X87] the game set single precision; this build does not round for it\n");
    fflush(stderr);
}
