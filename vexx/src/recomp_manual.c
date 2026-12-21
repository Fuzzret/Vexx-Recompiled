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
extern VEXX_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern VEXX_TLS uint32_t g_ebx, g_esi, g_edi;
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
    return (p >= 0x00010000u && p < 0x04000000u)       /* RAM */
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
