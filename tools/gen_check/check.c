/* Runs every generated function by itself on made-up registers and memory and
 * prints a hash of everything it did: each address it touched, what was there
 * afterwards, and the registers and live x87 stack at every call and at the
 * end. Built once against gen and once against gen_opt (check.py does both);
 * the two lists must be the same. Calls are not followed: they are recorded
 * and answered with made-up registers. */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#define RECOMP_GENERATED_CODE   /* the MMX and SSE register types */
#include "recomp_types.h"

RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi, g_ebp, g_seh_ebp;
RECOMP_TLS double g_fp_stack[8];
RECOMP_TLS int g_fp_top, g_fp_cmp, g_df;
RECOMP_TLS uint32_t g_fs_base, g_eflags, g_mxcsr = 0x1F80u;
RECOMP_TLS uint16_t g_fp_control_word, g_fp_cc;
RECOMP_TLS RecompMmx g_mm0, g_mm1, g_mm2, g_mm3, g_mm4, g_mm5, g_mm6, g_mm7;
RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3, g_xmm4, g_xmm5, g_xmm6, g_xmm7;
ptrdiff_t g_xbox_mem_offset;
uint32_t g_xbox_code_lo, g_xbox_code_hi;
int g_force_return;
int32_t g_xbox_guest_cpu_preempt;
volatile uint32_t g_icall_trace[16], g_icall_trace_idx;
volatile uint64_t g_icall_count;

typedef struct { uint32_t xbox_va; void (*func)(void); } Entry;
extern const Entry g_recomp_table[];
extern const size_t g_recomp_table_size;

#define ARENA (1u << 20)
static uint8_t s_mem[ARENA + 64];
static uint64_t s_hash;
static uint32_t s_last;
static int s_have_last;
static unsigned s_ops;
static uint32_t s_rng;
static int s_depth0;
static int s_live, s_bad;
static jmp_buf s_out;
static volatile LONG s_index;
static volatile LONG64 s_tick;

static uint32_t rnd(void)
{
    s_rng ^= s_rng << 13; s_rng ^= s_rng >> 17; s_rng ^= s_rng << 5;
    return s_rng;
}
static void mix(uint64_t v) { s_hash = (s_hash ^ v) * 0x100000001B3ull; s_hash ^= s_hash >> 29; }

static void settle(void)
{
    if (s_have_last) { uint32_t v; memcpy(&v, s_mem + s_last, 4);
        /* Which NaN comes out of an operation depends on the operand order the
         * compiler picked, on any build: all of them count as one. */
        if ((v & 0x7FFFFFFFu) > 0x7F800000u) v = 0x7FC00000u;
        mix(v); }
    s_have_last = 0;
}

/* The unoptimised build reports its stack use here. A run that starts with too
 * few or too many values on the x87 stack reads or loses values the real
 * function never would, and counts for nothing. */
void test_push(void) { if (++s_live > 8) s_bad = 1; }
void test_pop(void) { if (--s_live < 0) s_bad = 1; }
int test_slot(int i) { if (i >= s_live) s_bad = 1; return i; }

uintptr_t test_ptr(uint32_t addr)
{
    settle();
    mix(addr);
    s_last = addr & (ARENA - 1);
    s_have_last = 1;
    if (++s_ops > 4000) longjmp(s_out, 1);
    return (uintptr_t)(s_mem + s_last);
}

static void state(void)
{
    int i, live;
    settle();
    /* Not eax: the status word a compare leaves in ax is dropped on purpose. */
    mix(g_ecx); mix(g_edx); mix(g_ebx); mix(g_esi); mix(g_edi); mix(g_esp);
    mix((uint32_t)g_fp_top & 7u); mix(g_fp_control_word);
    live = (s_depth0 - g_fp_top) & 7;
    for (i = 0; i < live; i++) {
        uint64_t b;
        memcpy(&b, &g_fp_stack[(g_fp_top + i) & 7], 8);
        if ((b & 0x7FFFFFFFFFFFFFFFull) > 0x7FF0000000000000ull) b = 0x7FF8000000000000ull;
        mix(b);
    }
}

void test_call(uint32_t va)
{
    mix(va);
    state();
    g_esp += 4;
    g_eax = rnd(); g_ecx = rnd(); g_edx = rnd();
    if (++s_ops > 4000) longjmp(s_out, 1);
}

static float some_float(void)
{
    static const float k[] = { 0.0f, 1.0f, -1.0f, 0.5f, 2.0f, 255.0f, 0.001f, -0.0f };
    uint32_t r = rnd();
    if ((r & 7) == 0) return k[(r >> 3) & 7];
    if ((r & 255) == 9) return (float)(1e39 * 1e10);         /* inf */
    if ((r & 255) == 10) { uint32_t n = 0x7FC00000u; float f; memcpy(&f, &n, 4); return f; }
    return (float)((int32_t)rnd()) / (float)(1u << (r >> 28)) / 65536.0f;
}

static void run(const Entry *e, uint32_t seed)
{
    uint32_t i;
    s_rng = seed * 2654435761u ^ e->xbox_va; if (!s_rng) s_rng = 1;
    for (i = 0; i < 16; i++) rnd();
    for (i = 0; i + 4 <= ARENA + 64; i += 4) {
        uint32_t r = rnd();
        if (r & 3) { float f = some_float(); memcpy(s_mem + i, &f, 4); }
        else { r = (r & 4) ? rnd() & 0xFF : (r & 8) ? 0 : rnd(); memcpy(s_mem + i, &r, 4); }
    }
    g_eax = rnd(); g_ecx = rnd(); g_edx = rnd(); g_ebx = rnd(); g_esi = rnd(); g_edi = rnd();
    g_esp = 0x80000u; g_ebp = g_seh_ebp = 0x80100u;
    g_fp_top = (int)(rnd() & 7u); s_live = (int)(seed % 7u); s_depth0 = g_fp_top + s_live; s_bad = 0;
    for (i = 0; i < 8; i++) g_fp_stack[i] = some_float();
    g_fp_control_word = 0x027F; g_fp_cc = 0x4000; g_df = 1; g_eflags = 0x202; g_fs_base = 0;
    s_hash = 1469598103934665603ull; s_have_last = 0; s_ops = 0;
    __try {
        if (!setjmp(s_out)) { e->func(); mix(1); state(); }
        else mix(2);
    } __except (EXCEPTION_EXECUTE_HANDLER) { mix(3); }
}

static DWORD WINAPI watchdog(void *arg)
{
    LONG was = -1;
    (void)arg;
    for (;;) {
        Sleep(3000);
        if (s_index == was) { printf("%08X hangs\n", g_recomp_table[was].xbox_va); fflush(stdout); _exit(77); }
        was = s_index;
    }
}

int main(int argc, char **argv)
{
    int from = argc > 1 ? atoi(argv[1]) : 0, step = argc > 2 ? atoi(argv[2]) : 1;
    int seeds = argc > 3 ? atoi(argv[3]) : 6, k;
    size_t i;
    CreateThread(NULL, 0, watchdog, NULL, 0, NULL);
    for (i = (size_t)from; i < g_recomp_table_size; i += (size_t)step) {
        s_index = (LONG)i;
        printf("%zu %08X", i, g_recomp_table[i].xbox_va);
        for (k = 1; k <= seeds; k++) {
            run(&g_recomp_table[i], (uint32_t)k);
            printf(" %016llx%s", (unsigned long long)s_hash, s_bad ? "!" : "");
        }
        printf("\n");
        if ((i / (size_t)step & 63) == 0) fflush(stdout);
    }
    return 0;
}

/* What the generated code asks of the runtime. */
void recomp_icall_fail_log(uint32_t va) { (void)va; }
void recomp_icall_not_code_log(uint32_t va) { (void)va; }
uint64_t xbox_ReadTimeStampCounter(void) { return 12345; }
uint32_t xbox_PortIn(uint32_t p, int w) { (void)p; (void)w; return 0; }
void xbox_PortOut(uint32_t p, uint32_t v, int w) { (void)p; (void)v; (void)w; }
void xbox_Cpuid(uint32_t l, uint32_t s, uint32_t o[4]) { (void)l; (void)s; memset(o, 0, 16); }
void xbox_GuestCpuPreempt(uint32_t va) { (void)va; }
void recomp_unimpl(const char *t, uint32_t va) { (void)t; mix(va); }
jmp_buf *recomp_setjmp_slot(uint32_t b) { static jmp_buf j; (void)b; return &j; }
int recomp_guest_longjmp(uint32_t b, uint32_t v) { (void)b; (void)v; return 0; }
void recomp_debug_service(uint32_t service, uint32_t arg_va) { mix(5); }
void recomp_fp_single_precision(void) { }
uint32_t xbox_MmioRead32(uint32_t va) { (void)va; return 0; }
void xbox_MmioWrite32(uint32_t va, uint32_t v) { (void)va; (void)v; }
