/* Interface between recompiled guest code and the runtime. Must stay C. */
#pragma once
#include "compat.h"
#include <stdint.h>
#include <string.h>
#include <math.h>
/* PS4 test switch: 1 puts back upstream's versions of four PS4 speed changes, to find
   out whether one of them is behind a rendering glitch: fused multiply-add through libm
   (much slower: the Jaguar has no FMA instruction), an interrupt check at every loop
   edge, no inline TLB cache, and no inline indirect-call cache. Expect fewer FPS. */
#ifndef GCN_PS4_SAFE_CPU
#define GCN_PS4_SAFE_CPU 0
#endif
/* The PS4's versions of the macros the generated code is made of. A desktop build for
   profile-guided optimisation (pgo-ps4.sh, GCN_PGO_GENERATE) defines GCN_PS4_CODEGEN_HOST
   to compile the game exactly as the PS4 does, so the profile it records fits the PS4's
   code function for function. */
#if defined(__PS4__) || defined(GCN_PS4_CODEGEN_HOST)
#define GCN_PS4_CODEGEN 1
#else
#define GCN_PS4_CODEGEN 0
#endif
#if GCN_PS4_CODEGEN && !GCN_PS4_SAFE_CPU
#define fma(a, b, c) ((a) * (b) + (c))
#endif
#include <setjmp.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(GCN_WATCH) || defined(GCN_TRACE_CALLS)
#define GCN_CALL_TRACE 1
#endif

/* PS4 guest profiler: 1 keeps a small call stack per guest CPU and a sampler thread logs
   which guest functions the game thread spends its time in ("[prof]" lines in the boot
   trace, every 10 s). Costs two stores per guest call and return; set to 0 to remove. */
#if defined(__PS4__) && !defined(GCN_PS4_PROF)
#define GCN_PS4_PROF 0
#endif
#define GCN_PROF_DEPTH 128u

typedef union { double d; uint64_t u; } FPR;

typedef struct CPU {
    uint32_t r[32];
    FPR f[32];         /* ps0 */
    double ps1[32];
    uint8_t cr[8];     /* each field: LT=8 GT=4 EQ=2 SO=1 */
    uint8_t xer_ca, xer_so, xer_ov, xer_bc;
    uint32_t lr, ctr, msr, fpscr;
    /* FPSCR[FPRF], the class of the last arithmetic result, kept lazily: an op that sets it
       records its result here, and FPSCR_READ works out the bits when something reads the
       FPSCR. pending: 0 none, 1 a double result, 2 a single one. */
    double fprf_v;
    uint8_t fprf_pending;
    uint32_t gqr[8];
    uint32_t spr[1024];
    void* host;        /* owning HostThread */
#ifdef GCN_CALL_TRACE
    uint32_t stack[256];  /* guest call stack, innermost at depth-1 */
    uint32_t depth;
#endif
#if defined(__PS4__) && GCN_PS4_PROF
    uint32_t pstack[GCN_PROF_DEPTH];  /* profiler call stack, innermost at pdepth-1 */
    uint32_t pdepth;
#endif
} CPU;

/* Guest call stack. Every recompiled function opens with ENTER(its own address) and
   leaves through RET(), which pops.

   Nothing in the running game reads it: the only consumer is debug_dump_threads(), from
   the fault and interrupt handlers, and whatever is asking "which guest function did
   that?" at the time. So a release build leaves it out and both macros vanish, which also
   takes 1 KB off the CPU snapshot that every context switch copies.

   Not, as it turns out, because it is slow. Benchmarked on a Quest 3 at GCN_TIMESCALE=3,
   OFF/ON/OFF, the steady state was 40.60, 41.34 and 40.84 fps: the instrumented build
   measured *faster*, consistently, so a push and a pop per guest call sit below the noise
   floor and the couple of per cent between builds is code layout. It is out of release
   because it is diagnostic machinery that the running game has no use for, not to buy back
   frames -- do not go looking for them here.

   This replaces a ring of the last 256 functions *entered*. A ring cannot answer which
   function a piece of work came from: between a callee and its caller sit all the
   callee's siblings and any interrupt handler that ran, and two draws a few microseconds
   apart share almost the whole ring. A stack answers it exactly.

   The fields live in CPU, which OSSaveContext/OSLoadContext snapshot and restore beside
   the jmp_buf, so longjmping back into a parked guest thread brings the stack back with
   the C stack it belongs to. */
#ifdef GCN_CALL_TRACE
static inline void wr_push(CPU* c, uint32_t fn) {
    if (c->depth < 256) c->stack[c->depth] = fn;
    c->depth++;  /* counts past the end, so deep recursion still unwinds correctly */
}
static inline void wr_pop(CPU* c) {
    if (c->depth) c->depth--;
}
#endif

#ifdef GCN_WATCH
void debug_watch_check(CPU* c, uint32_t fn);
void debug_watch_store(CPU* c, uint32_t pc, uint32_t ea);
void debug_watch_load(uint32_t pc, uint32_t ea);
#define ENTER(addr) (wr_push(c, (addr)), debug_watch_check(c, (addr)))
#define WATCH_STORE(pc, ea) debug_watch_store(c, (pc), (ea))
#define WATCH_LOAD(pc, ea) debug_watch_load((pc), (ea))
#define EXIT() wr_pop(c)
#elif defined(GCN_TRACE_CALLS)
#define ENTER(addr) wr_push(c, (addr))
#define WATCH_STORE(pc, ea) ((void)0)
#define WATCH_LOAD(pc, ea) ((void)0)
#define EXIT() wr_pop(c)
#elif defined(__PS4__) && GCN_PS4_PROF
/* g_prof_pc is the guest function the running guest thread is in now: set on entry, and
   on return set back to the caller, so a sample lands on the function doing the work. */
extern volatile uint32_t g_prof_pc;
#define ENTER(addr) do { const uint32_t _pd = c->pdepth++; \
    if (_pd < GCN_PROF_DEPTH) c->pstack[_pd] = (addr); g_prof_pc = (addr); } while (0)
#define WATCH_STORE(pc, ea) ((void)0)
#define WATCH_LOAD(pc, ea) ((void)0)
#define EXIT() do { const uint32_t _pd = --c->pdepth; \
    g_prof_pc = (_pd - 1u < GCN_PROF_DEPTH) ? c->pstack[_pd - 1u] : 0u; } while (0)
#elif defined(__PS4__)
#define ENTER(addr) ((void)0)
#define WATCH_STORE(pc, ea) ((void)0)
#define WATCH_LOAD(pc, ea) ((void)0)
#define EXIT() ((void)0)
#else
#define ENTER(addr) ((void)0)
#define WATCH_STORE(pc, ea) ((void)0)
#define WATCH_LOAD(pc, ea) ((void)0)
#define EXIT() ((void)0)
#endif

/* Guest heap tracing (runtime/heap_trace.cpp). A game's patches.txt splices these into
   OSAllocFromHeap's entry and both of its returns and into OSFreeToHeap's entry; the entry
   hook also takes the address of the SDK's HeapArray variable. */
void heap_trace_alloc(CPU* c, uint32_t heap_array_var);
void heap_trace_alloc_result(CPU* c, int ok);
void heap_trace_free(CPU* c);

/* The step scale (runtime/step.cpp): what a per-frame step listed in the game's steps.txt
   is scaled by, raised to the power p the table gives the site. */
double gcn_step_scale(uint32_t pc, double p);
uint32_t gcn_step_int(uint32_t pc, double p);
double gcn_step_pow(uint32_t pc, double p, double k);
double gcn_step_damp(uint32_t pc, double p, double x, double k, double b);

/* How a recompiled function returns. */
#define RET() do { EXIT(); return; } while (0)
#ifdef __PS4__
#define GCN_HIDDEN __attribute__((visibility("hidden")))
#else
#define GCN_HIDDEN
#endif

#define MSR_EE 0x8000u

/* ---- memory ---- */
extern uint8_t* g_mem;             /* 1GB host reservation; guest addr & 0x3FFFFFFF */
/* The BATs cover 0x80000000 and 0xC0000000; 0x02000000-0x7FFFFFFF is reachable only
   through a page table the game set up, and goes through runtime/mmu.cpp. Below that is
   physical RAM, which the runtime's own DMA and the page table walk address directly.
   HOST_W is for a store: the page's Changed bit is what differs. */
uint32_t vm_translate(uint32_t ea, int write);
extern GCN_HIDDEN uint64_t g_tlb_fast[4096];
#define GCN_VM_LO 0x02000000u
static inline __attribute__((always_inline)) uint32_t guest_off(uint32_t a) {
#if GCN_PS4_SAFE_CPU
    if (GCN_UNLIKELY(a - GCN_VM_LO < 0x80000000u - GCN_VM_LO)) return vm_translate(a, 0);
    return a & 0x3FFFFFFFu;
#endif
    if (GCN_UNLIKELY(a - GCN_VM_LO < 0x80000000u - GCN_VM_LO)) {
        uint32_t pn = a >> 12;
        uint64_t e = g_tlb_fast[pn & 4095u];
        if (GCN_LIKELY((uint32_t)(e >> 32) == pn && (e & 1u))) return ((uint32_t)e & 0xFFFFF000u) | (a & 0xFFFu);
        return vm_translate(a, 0);
    }
    return a & 0x3FFFFFFFu;
}
static inline __attribute__((always_inline)) uint32_t guest_off_w(uint32_t a) {
#if GCN_PS4_SAFE_CPU
    if (GCN_UNLIKELY(a - GCN_VM_LO < 0x80000000u - GCN_VM_LO)) return vm_translate(a, 1);
    return a & 0x3FFFFFFFu;
#endif
    if (GCN_UNLIKELY(a - GCN_VM_LO < 0x80000000u - GCN_VM_LO)) {
        uint32_t pn = a >> 12;
        uint64_t e = g_tlb_fast[pn & 4095u];
        if (GCN_LIKELY((uint32_t)(e >> 32) == pn && (e & 2u))) return ((uint32_t)e & 0xFFFFF000u) | (a & 0xFFFu);
        return vm_translate(a, 1);
    }
    return a & 0x3FFFFFFFu;
}
/* Where guest memory is. Every guest load and store adds this to an offset, and as a
   variable it was loaded again for each of them: the generated code is compiled without
   strict aliasing, so any store might, for all the compiler knows, have changed g_mem.
   A platform that can map the reservation at a fixed address defines GCN_MEM_BASE, and
   the generated code then adds a constant instead (mem_init puts it there or stops). */
#ifdef GCN_MEM_BASE
#define GCN_MEM ((uint8_t*)(uintptr_t)GCN_MEM_BASE)
#else
#define GCN_MEM g_mem
#endif
#define HOST(a) (GCN_MEM + guest_off((uint32_t)(a)))
#define HOST_W(a) (GCN_MEM + guest_off_w((uint32_t)(a)))
#define IS_MMIO(a) ((uint32_t)((a) - 0xC8000000u) < 0x08000000u)

uint32_t mmio_read32(uint32_t a);
uint16_t mmio_read16(uint32_t a);
uint8_t mmio_read8(uint32_t a);
void mmio_write32(uint32_t a, uint32_t v);
void mmio_write16(uint32_t a, uint16_t v);
void mmio_write8(uint32_t a, uint8_t v);

#define LIKELY(x) GCN_LIKELY(x)
#define UNLIKELY(x) GCN_UNLIKELY(x)

/* Guest loads and stores. The fast path is cached main RAM (0x80000000-0x817FFFFF) and the
   locked cache (0xE0000000-0xE0003FFF), which the SDK's matrix library uses as its scratch
   and matrix stack; both are GCN_MEM + (a & 0x3FFFFFFF). Everything else -- MMIO, the
   uncached mirror, page-table addresses -- is a call. (PS4: the rare paths used to be
   inlined into every access, and a 19-instruction matrix function compiled to over 1,100
   host instructions; the locked cache missed the fast path altogether.) */
#define GCN_FAST_ADDR(a) ((((uint32_t)(a) - 0x80000000u) < 0x01800000u) || (((uint32_t)(a) - 0xE0000000u) < 0x00004000u))
#define GCN_FAST_PTR(a) (GCN_MEM + ((uint32_t)(a) & 0x3FFFFFFFu))
#define GCN_COLD __attribute__((cold, noinline))

/* PS4 diagnostics: 1 makes every guest store check whether it lands in a watched range
   (tuning.txt watch=<address>) and log which guest functions wrote there ("[watch]").
   Costs a compare on every store, so 0 in normal builds. */
#ifndef GCN_PS4_WATCH
#define GCN_PS4_WATCH 0
#endif
#if GCN_PS4_WATCH
extern GCN_HIDDEN uint32_t g_watch_lo, g_watch_len;
GCN_COLD void gcn_watch_store(uint32_t a);
#define GCN_WATCHED(a) do { if (GCN_UNLIKELY((((uint32_t)(a) & 0x03FFFFFFu) - g_watch_lo) < g_watch_len)) gcn_watch_store(a); } while (0)
#else
#define GCN_WATCHED(a) ((void)0)
#endif
GCN_COLD uint32_t gcn_ld32_slow(uint32_t a);
GCN_COLD uint32_t gcn_ld16_slow(uint32_t a);
GCN_COLD uint32_t gcn_ld8_slow(uint32_t a);
GCN_COLD uint64_t gcn_ld64_slow(uint32_t a);
GCN_COLD void gcn_st32_slow(uint32_t a, uint32_t v);
GCN_COLD void gcn_st16_slow(uint32_t a, uint32_t v);
GCN_COLD void gcn_st8_slow(uint32_t a, uint32_t v);
GCN_COLD void gcn_st64_slow(uint32_t a, uint64_t v);

static inline __attribute__((always_inline)) uint32_t LD32(uint32_t a) {
    if (LIKELY(GCN_FAST_ADDR(a))) { uint32_t v; memcpy(&v, GCN_FAST_PTR(a), 4); return GCN_BSWAP32(v); }
    return gcn_ld32_slow(a);
}
static inline __attribute__((always_inline)) uint32_t LD16(uint32_t a) {
    if (LIKELY(GCN_FAST_ADDR(a))) { uint16_t v; memcpy(&v, GCN_FAST_PTR(a), 2); return GCN_BSWAP16(v); }
    return gcn_ld16_slow(a);
}
static inline __attribute__((always_inline)) uint32_t LDS16(uint32_t a) { return (uint32_t)(int32_t)(int16_t)LD16(a); }
static inline __attribute__((always_inline)) uint32_t LD8(uint32_t a) {
    if (LIKELY(GCN_FAST_ADDR(a))) return *GCN_FAST_PTR(a);
    return gcn_ld8_slow(a);
}
static inline uint32_t LD32BR(uint32_t a) { return GCN_BSWAP32(LD32(a)); }
static inline uint32_t LD16BR(uint32_t a) { return GCN_BSWAP16((uint16_t)LD16(a)); }
static inline __attribute__((always_inline)) uint64_t LD64(uint32_t a) {
    if (LIKELY(GCN_FAST_ADDR(a))) { uint64_t v; memcpy(&v, GCN_FAST_PTR(a), 8); return GCN_BSWAP64(v); }
    return gcn_ld64_slow(a);
}
/* The write-gather pipe. A game's CPU-skinning loops can store every vertex they produce
   through it, and taking each of those stores through mmio_write32's register decode was a
   measurable part of a frame.
   A 32-bit store to the pipe's own address appends to the line buffer here, and a full
   line goes to gp_flush_line(), exactly as gp_write32 does it; mirrors of the address and
   call-tracing builds (which probe each word) keep the general path. */
extern uint8_t g_gp_buf[64];
extern uint32_t g_gp_len;
void gp_flush_line(void);
static inline int gp_store32(uint32_t a, uint32_t v) {
#ifndef GCN_CALL_TRACE
    if ((a & 0xFFFFF000u) == 0xCC008000u) {
        v = GCN_BSWAP32(v);
        memcpy(g_gp_buf + g_gp_len, &v, 4);
        g_gp_len += 4;
        if (UNLIKELY(g_gp_len >= 32)) gp_flush_line();
        return 1;
    }
#else
    (void)a; (void)v;
#endif
    return 0;
}
/* The same for the narrower stores a game makes into the pipe: a draw's opcode and count,
   and its vertices' indices, which go in as bytes and halfwords. */
static inline int gp_store16(uint32_t a, uint32_t v) {
    if ((a & 0xFFFFF000u) == 0xCC008000u) {
        g_gp_buf[g_gp_len] = (uint8_t)(v >> 8);
        g_gp_buf[g_gp_len + 1] = (uint8_t)v;
        g_gp_len += 2;
        if (UNLIKELY(g_gp_len >= 32)) gp_flush_line();
        return 1;
    }
    return 0;
}
static inline int gp_store8(uint32_t a, uint32_t v) {
    if ((a & 0xFFFFF000u) == 0xCC008000u) {
        g_gp_buf[g_gp_len++] = (uint8_t)v;
        if (UNLIKELY(g_gp_len >= 32)) gp_flush_line();
        return 1;
    }
    return 0;
}

/* Stores: RAM first, then the gather pipe inline (a game's vertex loops store through it),
   then the out-of-line general path. */
static inline __attribute__((always_inline)) void ST32(uint32_t a, uint32_t v) {
    GCN_WATCHED(a);
    if (LIKELY(GCN_FAST_ADDR(a))) { v = GCN_BSWAP32(v); memcpy(GCN_FAST_PTR(a), &v, 4); return; }
    if (gp_store32(a, v)) return;
    gcn_st32_slow(a, v);
}
static inline __attribute__((always_inline)) void ST16(uint32_t a, uint32_t v) {
    GCN_WATCHED(a);
    if (LIKELY(GCN_FAST_ADDR(a))) { uint16_t h = GCN_BSWAP16((uint16_t)v); memcpy(GCN_FAST_PTR(a), &h, 2); return; }
    if (gp_store16(a, v)) return;
    gcn_st16_slow(a, v);
}
static inline __attribute__((always_inline)) void ST8(uint32_t a, uint32_t v) {
    GCN_WATCHED(a);
    if (LIKELY(GCN_FAST_ADDR(a))) { *GCN_FAST_PTR(a) = (uint8_t)v; return; }
    if (gp_store8(a, v)) return;
    gcn_st8_slow(a, v);
}
static inline void ST32BR(uint32_t a, uint32_t v) { ST32(a, GCN_BSWAP32(v)); }
static inline void ST16BR(uint32_t a, uint32_t v) { ST16(a, GCN_BSWAP16((uint16_t)v)); }
static inline __attribute__((always_inline)) void ST64(uint32_t a, uint64_t v) {
    GCN_WATCHED(a);
    if (LIKELY(GCN_FAST_ADDR(a))) { v = GCN_BSWAP64(v); memcpy(GCN_FAST_PTR(a), &v, 8); return; }
    gcn_st64_slow(a, v);
}
static inline __attribute__((always_inline)) double LDF32(uint32_t a) {
    uint32_t v = LD32(a); float f; memcpy(&f, &v, 4); return (double)f;
}
static inline __attribute__((always_inline)) void STF32(uint32_t a, double d) {
    float f = (float)d; uint32_t v; memcpy(&v, &f, 4); ST32(a, v);
}

/* ---- condition register / xer ---- */
#define CRB(n) (((c->cr[(n) >> 2] & (1u << (3 - ((n) & 3)))) != 0))
#define SET_CRB(n, v) do { int _s = 3 - ((n) & 3); \
    c->cr[(n) >> 2] = (uint8_t)((c->cr[(n) >> 2] & ~(1 << _s)) | ((!!(v)) << _s)); } while (0)
#define CMPS(a, b) ((uint8_t)(((uint8_t)((a) < (b)) << 3) | ((uint8_t)((a) > (b)) << 2) | ((uint8_t)((a) == (b)) << 1) | c->xer_so))
#define CMPU(a, b) ((uint8_t)(((uint8_t)((uint32_t)(a) < (uint32_t)(b)) << 3) | ((uint8_t)((uint32_t)(a) > (uint32_t)(b)) << 2) | ((uint8_t)((uint32_t)(a) == (uint32_t)(b)) << 1) | c->xer_so))
#define SET_CR0(v) (c->cr[0] = CMPS((int32_t)(v), 0))
#define SET_OV(x) do { c->xer_ov = (uint8_t)(x); c->xer_so |= c->xer_ov; } while (0)
#define ROTL(x, n) __builtin_rotateleft32((uint32_t)(x), (uint32_t)(n) & 31u)

static inline uint32_t cpu_get_cr(const CPU* c) {
    uint32_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint32_t)c->cr[i] << (28 - 4 * i);
    return v;
}
static inline void cpu_set_cr(CPU* c, uint32_t v) {
    for (int i = 0; i < 8; i++) c->cr[i] = (v >> (28 - 4 * i)) & 0xF;
}
#define GET_CR() cpu_get_cr(c)
#define SET_CR(v) cpu_set_cr(c, (v))
#define GET_XER() (((uint32_t)c->xer_so << 31) | ((uint32_t)c->xer_ov << 30) | ((uint32_t)c->xer_ca << 29) | c->xer_bc)
#define SET_XER(v) do { uint32_t _v = (v); c->xer_so = _v >> 31; c->xer_ov = (_v >> 30) & 1; \
    c->xer_ca = (_v >> 29) & 1; c->xer_bc = _v & 0x7F; } while (0)

static inline uint8_t fcmp(double a, double b) {
    if (a < b) return 8;
    if (a > b) return 4;
    if (a == b) return 2;
    return 1;
}
#define FCMP(a, b) fcmp((a), (b))

static inline int32_t FCTIWZ(double d) {
    if (d != d) return INT32_MIN;
    if (d >= 2147483647.0) return INT32_MAX;
    if (d <= -2147483648.0) return INT32_MIN;
    return (int32_t)d;
}
/* fctiw rounds by FPSCR[RN] (bits 30-31): nearest even, toward zero, toward +inf, toward
   -inf. Code that wants a floor sets RN to 3 around it (mtfsb1 30; mtfsb1 31; fctiw) and
   restores the FPSCR after; rounding to nearest there is a different integer whenever the
   fraction is a half or more. */
static inline int32_t FCTIW(CPU* c, double d) {
    if (d != d) return INT32_MIN;
    if (d >= 2147483647.0) return INT32_MAX;
    if (d <= -2147483648.0) return INT32_MIN;
    switch (c->fpscr & 3) {
    case 1: return (int32_t)__builtin_trunc(d);
    case 2: return (int32_t)__builtin_ceil(d);
    case 3: return (int32_t)__builtin_floor(d);
    default: return (int32_t)__builtin_nearbyint(d);
    }
}

/* FPSCR[FPRF] (bits 15-19: C FL FG FE FU) for a result, as the 750 sets it: a code that
   tells NaN, infinities, normals, denormals and zeros of each sign apart. A single-
   precision result is denormal by the single format's range. Code that classifies a value
   by rounding it and reading the FPSCR back (frsp; mcrfs) depends on it. */
static inline uint32_t FPRF_OF(double v, int single) {
    if (v != v) return 0x11;
    const int neg = signbit(v) != 0;
    if (isinf(v)) return neg ? 0x09 : 0x05;
    if (v == 0.0) return neg ? 0x12 : 0x02;
    const double a = fabs(v);
    const int denorm = single ? a < 1.17549435e-38 : a < 2.2250738585072014e-308;
    if (denorm) return neg ? 0x18 : 0x14;
    return neg ? 0x08 : 0x04;
}
static inline uint32_t FPSCR_READ(CPU* c) {
    if (c->fprf_pending) {
        c->fpscr = (c->fpscr & ~0x1F000u) | (FPRF_OF(c->fprf_v, c->fprf_pending == 2) << 12);
        c->fprf_pending = 0;
    }
    return c->fpscr;
}

/* ---- runtime services called from generated code ---- */
typedef void (*RecompFn)(CPU*);
typedef struct { uint32_t addr; RecompFn fn; const char* name; } RecompFunc;
extern const RecompFunc g_recomp_funcs[];
extern const uint32_t g_recomp_func_count;
/* The DOL's code sections: every function the table can hold lies in [base, end). */
extern const uint32_t g_recomp_code_base, g_recomp_code_end;
/* Code the game loads from its data files at run time, recompiled at canonical addresses
   and bound to where the game put it on first call; see runtime/modules.cpp. */
typedef struct { uint32_t canon, size, entry, code_end; const uint8_t* bytes; const char* name; } RecompModule;
extern const RecompModule g_recomp_modules[];
extern const uint32_t g_recomp_module_count;
uint32_t modules_canon(uint32_t a);
/* Relocatable modules (OSLink), recompiled at canonical addresses and run wherever the
   game links them; see runtime/rels.cpp. A relocated immediate is computed from the base
   OSLink gave its target section, as the linker would have written it. */
#define REL_MAX_SECTIONS 32
#define REL_MAX_MODULES 256
typedef struct { uint32_t index, canon, size, exec; } RecompRelSection;
typedef struct { uint32_t id; const char* name; uint32_t count; RecompRelSection sections[REL_MAX_SECTIONS]; } RecompRel;
extern const RecompRel g_recomp_rels[];
extern const uint32_t g_recomp_rel_count;
extern GCN_HIDDEN uint32_t g_rel_base[];  /* [module * REL_MAX_SECTIONS + section]: where it is now;
                                  REL_MAX_MODULES modules */
#define REL_V(m, s, a) (g_rel_base[(m) * REL_MAX_SECTIONS + (s)] + (uint32_t)(a))
#define REL_LO(m, s, a) ((uint16_t)REL_V(m, s, a))
#define REL_HI(m, s, a) ((uint16_t)(REL_V(m, s, a) >> 16))
#define REL_HA(m, s, a) ((uint16_t)((REL_V(m, s, a) + 0x8000u) >> 16))
uint32_t rels_canon(uint32_t a);
/* Where a module's section is now: the address OSLink gave it, 0 while the module (by its
   REL id) is not linked. For a game's own code that reads a module's data. */
uint32_t rels_section_address(uint32_t module_id, uint32_t section);
void rels_linking(uint32_t module_info);
void rels_linked(uint32_t module_info);
void rels_unlinked(uint32_t module_info);

void call_indirect(CPU* c, uint32_t addr);
#if GCN_PS4_CODEGEN
typedef struct { uint32_t addr; uint32_t pad; RecompFn fn; } CiEntry;
extern GCN_HIDDEN CiEntry g_ci_cache[256];
static inline __attribute__((always_inline)) void call_indirect_fast(CPU* c, uint32_t addr) {
    const CiEntry* e = &g_ci_cache[((addr >> 2) ^ (addr >> 10)) & 255u];
    if (LIKELY(e->addr == addr && e->fn != NULL)) {
        e->fn(c);
        return;
    }
    call_indirect(c, addr);
}
#if !GCN_PS4_SAFE_CPU
#define call_indirect(c, addr) call_indirect_fast((c), (addr))
#endif
#endif
void unimpl(CPU* c, uint32_t pc, uint32_t inst);
void hle_sc(CPU* c, uint32_t pc);
void hle_trap(CPU* c, uint32_t pc, uint32_t inst);
void hle_rfi(CPU* c, uint32_t pc);
void hle_mtmsr(CPU* c, uint32_t v);
uint32_t hle_mfspr(CPU* c, uint32_t spr);
void hle_mtspr(CPU* c, uint32_t spr, uint32_t v);
void hle_set_fpscr(CPU* c, uint32_t v);
void hle_dcbz(CPU* c, uint32_t ea);
void hle_dcbz_l(CPU* c, uint32_t ea);
void hle_dcbi(CPU* c, uint32_t ea);
/* Segment registers and the TLB, for a game that maps memory through the Gekko's page
   tables; see runtime/mmu.cpp. */
void hle_mtsr(CPU* c, uint32_t sr, uint32_t v);
uint32_t hle_mfsr(CPU* c, uint32_t sr);
void hle_tlbie(CPU* c, uint32_t ea);
void hle_lswi(CPU* c, uint32_t ea, int rd, int n);
void hle_stswi(CPU* c, uint32_t ea, int rs, int n);
/* Paired-single quantised loads and stores. The GQR picks a format; the plain float one
   (types 0-3) needs no scaling and is by far the most common, so it is handled here,
   inline in the generated code, and only the integer formats call out. They were a tenth
   of the guest thread's time as calls, mostly spent computing a scale factor the float
   format never uses. */
extern GCN_HIDDEN float g_pow2_table[128];
void psq_load_quantised(CPU* c, uint32_t ea, int frd, int w, int gqr);
void psq_store_quantised(CPU* c, uint32_t ea, int frs, int w, int gqr);
GCN_COLD void psq_load_slow(CPU* c, uint32_t ea, int frd, int w, int gqr);
GCN_COLD void psq_store_slow(CPU* c, uint32_t ea, int frs, int w, int gqr);
static inline __attribute__((always_inline)) void psq_load(CPU* c, uint32_t ea, int frd, int w, int gqr) {
    if (LIKELY(((c->gqr[gqr] >> 16) & 7) < 4 && GCN_FAST_ADDR(ea))) {
        const uint8_t* p = GCN_FAST_PTR(ea);
        uint32_t v; float f;
        memcpy(&v, p, 4); v = GCN_BSWAP32(v); memcpy(&f, &v, 4);
        c->f[frd].d = (double)f;
        if (w) { c->ps1[frd] = 1.0; return; }
        memcpy(&v, p + 4, 4); v = GCN_BSWAP32(v); memcpy(&f, &v, 4);
        c->ps1[frd] = (double)f;
        return;
    }
    psq_load_slow(c, ea, frd, w, gqr);
}
static inline __attribute__((always_inline)) void psq_store(CPU* c, uint32_t ea, int frs, int w, int gqr) {
    GCN_WATCHED(ea);
    if (LIKELY((c->gqr[gqr] & 7) < 4)) {
        if (LIKELY(GCN_FAST_ADDR(ea))) {
            uint8_t* p = GCN_FAST_PTR(ea);
            float f = (float)c->f[frs].d; uint32_t v;
            memcpy(&v, &f, 4); v = GCN_BSWAP32(v); memcpy(p, &v, 4);
            if (w) return;
            f = (float)c->ps1[frs];
            memcpy(&v, &f, 4); v = GCN_BSWAP32(v); memcpy(p + 4, &v, 4);
            return;
        }
        if ((ea & 0xFFFFF000u) == 0xCC008000u) {  /* the gather pipe: vertex data */
            STF32(ea, c->f[frs].d);
            if (!w) STF32(ea + 4u, c->ps1[frs]);
            return;
        }
    }
    psq_store_slow(c, ea, frs, w, gqr);
}
/* psq_load/psq_store on registers held in locals (recomp.py, localize): F and P are the
   locals for register N's two halves; anything but a plain float on a fast address goes
   through the CPU struct and the usual path. */
#define PSQ_LOAD_L(c, EA, N, F, P, W, G, GV) do { const uint32_t _ea = (EA); \
    if (LIKELY((((GV) >> 16) & 7) < 4 && GCN_FAST_ADDR(_ea))) { \
        const uint8_t* _pp = GCN_FAST_PTR(_ea); uint32_t _vv; float _ff; \
        memcpy(&_vv, _pp, 4); _vv = GCN_BSWAP32(_vv); memcpy(&_ff, &_vv, 4); (F) = (double)_ff; \
        if (W) (P) = 1.0; \
        else { memcpy(&_vv, _pp + 4, 4); _vv = GCN_BSWAP32(_vv); memcpy(&_ff, &_vv, 4); (P) = (double)_ff; } \
    } else { psq_load_slow((c), _ea, (N), (W), (G)); (F) = (c)->f[N].d; (P) = (c)->ps1[N]; } } while (0)
#define PSQ_STORE_L(c, EA, N, F, P, W, G, GV) do { const uint32_t _ea = (EA); \
    if (LIKELY(((GV) & 7) < 4 && GCN_FAST_ADDR(_ea))) { \
        GCN_WATCHED(_ea); \
        uint8_t* _pp = GCN_FAST_PTR(_ea); float _ff = (float)(F); uint32_t _vv; \
        memcpy(&_vv, &_ff, 4); _vv = GCN_BSWAP32(_vv); memcpy(_pp, &_vv, 4); \
        if (!(W)) { _ff = (float)(P); memcpy(&_vv, &_ff, 4); _vv = GCN_BSWAP32(_vv); memcpy(_pp + 4, &_vv, 4); } \
    } else { (c)->f[N].d = (F); (c)->ps1[N] = (P); psq_store((c), _ea, (N), (W), (G)); } } while (0)
jmp_buf* hle_context_jmpbuf(CPU* c);

/* The guest clock. Every backward branch in recompiled code passes through IRQ_CHECK,
   which counts it; with the virtual clock (the default) guest time *is* that count, so a
   run that executes the same instructions reads the same time base, and its timed events
   -- retrace, DVD completion, decrementer -- land on the same instructions. g_vlimit is the
   count at which the next event is due (or 0 when the runtime wants attention), so the
   hot path is one increment and one compare. See clock_* in cpu.cpp. */
extern volatile uint64_t g_vcount;
extern volatile uint64_t g_vlimit;
void irq_poll(CPU* c);
#if GCN_PS4_CODEGEN && !GCN_PS4_SAFE_CPU
#define IRQ_CHECK() do {     uint64_t _vc = ++g_vcount;     if (UNLIKELY((_vc & 31u) == 0 && _vc >= g_vlimit)) irq_poll(c); } while (0)
static inline int irq_due(void) { const uint64_t _vc = g_vcount + 1; g_vcount = _vc; return (_vc & 31u) == 0 && _vc >= g_vlimit; }
#else
#define IRQ_CHECK() do { if (UNLIKELY(++g_vcount >= g_vlimit)) irq_poll(c); } while (0)
static inline int irq_due(void) { const uint64_t _vc = g_vcount + 1; g_vcount = _vc; return _vc >= g_vlimit; }
#endif
/* The OS idle spin (tables/idle.txt): nothing will change until the next event, so the
   runtime may skip guest time forward to it, and sleep the host meanwhile. */
void idle_hint(CPU* c);
#define IDLE_CHECK() idle_hint(c)

#ifdef __cplusplus
}
#endif
