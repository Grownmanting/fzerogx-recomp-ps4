#include <sys/mman.h>
#include "runtime.h"
#include "platform.h"
#include "hw/pad.h"
#include <orbis/libkernel.h>
#include <orbis/Sysmodule.h>
#include <orbis/SystemService.h>
#include <orbis/UserService.h>
#include <orbis/Pad.h>
#include "gx/render_gl.h"
#include "gx/gx.h"
#include "gx/texture.h"
#include "gx/gl.h"
#include <EGL/egl.h>
struct OrbisPglConfig {
    uint32_t size;
    uint32_t flags;
    uint8_t processOrder;
    uint8_t pad_09[3];
    uint32_t unk_0x0C;
    uint32_t unk_0x10;
    uint32_t unk_0x14;
    uint64_t systemSharedMemorySize;
    uint32_t unk_0x20;
    uint32_t unk_0x24;
    uint64_t videoSharedMemorySize;
    uint64_t maxMappedFlexibleMemory;
    uint64_t minFlexibleMemoryChunkSize;
    uint32_t dbgPosCmd_0x40;
    uint32_t dbgPosCmd_0x44;
    uint32_t dbgPosCmd_0x48;
    uint32_t dbgPosCmd_0x4C;
    uint8_t dbgPosCmd_0x50;
    uint8_t pad_51[3];
    uint32_t drawCommandBufferSize;
    uint32_t lcueResourceBufferSize;
    uint32_t unk_0x5C;
    uint64_t unk_0x60;
    uint64_t unk_0x68;
    uint64_t unk_0x70;
    uint64_t unk_0x78;
    uint64_t unk_0x80;
};
static_assert(sizeof(OrbisPglConfig) == 0x88, "OrbisPglConfig must be 0x88 bytes");
struct OrbisPglWindow {
    uint32_t uID;
    uint32_t uWidth;
    uint32_t uHeight;
};
constexpr uint32_t ORBIS_PGL_FLAGS_USE_COMPOSITE_EXT = 0x8;
constexpr uint32_t ORBIS_PGL_FLAGS_USE_FLEXIBLE_MEMORY = 0x80;
#include <algorithm>
#include <chrono>
#include <time.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

uint32_t boot_load(const char* iso_path);
bool audio_open();
void audio_close();
void debug_dump_threads();
extern "C" int32_t sceKernelDebugOutText(int32_t channel, const char* fmt, ...);
extern "C" const char* sceKernelGetFsSandboxRandomWord(void);
extern "C" __attribute__((weak)) void ps4_boot_trace(const char* stage);

void fifo_set_skim_batch_kb(int kb);   // gx/fifo.cpp (tuning skim_batch_kb)
void fifo_set_drain_batch_kb(int kb);  // gx/fifo.cpp (tuning drain_batch_kb)
void fifo_set_skim_async(int on);      // gx/fifo.cpp (tuning skim_async)
// The render resolution, as a multiple of the GameCube's 640x528 (tuning internal_scale):
// 2 is 1280x1056; 3 (1920x1584, the default) is the first above the 1080p output.
static int g_internal_scale = 3;
// Compiles between swaps of the shader compiler for a fresh copy (tuning compiler_reset; 0 off).
static int g_compiler_reset_every = 0;   // swapping freed nothing (the memory is the C library's heap)
// Piglet's own memory, in MB (tuning piglet_system_mb / piglet_video_mb, read before the
// driver starts). Sony's shader compiler works in the system pool: at 64 MB it ran out
// ("BUILD FAILED ... OUT OF MEMORY!") once ~208 programs were built, and sometimes crashed
// instead of failing (a null read at 0x10 in the driver) while a track loaded.
static int g_pgl_system_mb = 128, g_pgl_video_mb = 128;
namespace gx { void shadergen_set_pixel_mediump(bool on); }
extern "C" void gcn_race_set_catchup(int max_extra);   // src/race.cpp (tuning catchup)
void ax_set_async(bool on);   // gcn-recomp/runtime/hw/ax.cpp (tuning dsp_async)
void ax_reverb_set_native(bool on);   // src/ax_reverb.cpp (tuning native_reverb)
extern "C" void gcn_race_set_task_profile(bool on);   // src/race.cpp (tuning task_profile)   // gx/shadergen.cpp (tuning shader_precision)

namespace {
constexpr int kWidth = 1920, kHeight = 1080;
EGLDisplay g_display = EGL_NO_DISPLAY;
EGLSurface g_surface = EGL_NO_SURFACE;
EGLContext g_context = EGL_NO_CONTEXT;
EGLBoolean (*g_eglSwapBuffers)(EGLDisplay, EGLSurface) = nullptr;
int32_t g_user_id = -1, g_pad_handle = -1;

void ps4_log(const char* msg) {
    sceKernelDebugOutText(0, "%s\n", msg);
    if (ps4_boot_trace) ps4_boot_trace(msg);
    fprintf(stderr, "%s\n", msg);
}
void on_interrupt() { plat_watchdog(2, 2); debug_dump_threads(); plat_exit_now(1); }
void on_fault(const void* addr, int code) {
    fprintf(stderr, "\nFAULT: host %p (code %d)\n", addr, code);
    plat_watchdog(2, 2); plat_backtrace_print(); debug_dump_threads(); plat_exit_now(1); }

int64_t goldhen_cmd(uint64_t cmd, void* data) {
    int64_t res;
    __asm__ volatile("syscall" : "=a"(res) : "a"(uint64_t{500}), "D"(cmd), "S"(data)
                     : "rcx", "r11", "rdx", "r8", "r9", "r10", "memory", "cc");
    return res;
}

// Every loaded module's code range, in the boot trace: a crash's "rip ... (not eboot
// code)" then says which Sony module it was in.
void log_module_map() {
    OrbisKernelModule handles[256];
    size_t count = 0;
    if (sceKernelGetModuleList(handles, 256, &count) != 0) return;
    for (size_t i = 0; i < count; i++) {
        OrbisKernelModuleInfo info{};
        info.size = sizeof(info);
        if (sceKernelGetModuleInfo(handles[i], &info) != 0) continue;
        const uintptr_t a = (uintptr_t)info.segmentInfo[0].address;
        char msg[160];
        snprintf(msg, sizeof(msg), "[modules] %#llx-%#llx %s", (unsigned long long)a,
                 (unsigned long long)(a + info.segmentInfo[0].size), info.name);
        if (ps4_boot_trace) ps4_boot_trace(msg);
    }
}

// Sony's shader compiler (libSceShaccVSH) leaks a private pool with every compile and
// fails -- "OUT OF MEMORY!", or a crash inside it -- after ~210 in one session. Piglet
// reaches it through the module handle patch_piglet writes at +0xB2E24, so it can be
// swapped for a freshly loaded copy with an empty pool (tuning compiler_reset).
uint8_t* g_piglet_base = nullptr;
int32_t g_shacc_handle = -1;
std::string g_shacc_path;
bool g_shacc_goldhen = false;


// This thread's CPU time in ms (-1 if the system won't say): with the wall time, how busy it is.
#ifndef CLOCK_THREAD_CPUTIME_ID
#define CLOCK_THREAD_CPUTIME_ID 14
#endif
double thread_cpu_ms() {
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return -1.0;
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

bool patch_piglet(int32_t shacc_mod) {
    OrbisKernelModule handles[256];
    size_t count = 0;
    if (sceKernelGetModuleList(handles, 256, &count) != 0) return false;
    for (size_t i = 0; i < count; i++) {
        OrbisKernelModuleInfo info{};
        info.size = sizeof(info);
        if (sceKernelGetModuleInfo(handles[i], &info) != 0 || std::strcmp(info.name, "libScePigletv2VSH.sprx") != 0)
            continue;
        auto* base = static_cast<uint8_t*>(info.segmentInfo[0].address);
        if (sceKernelMprotect(base, info.segmentInfo[0].size, PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
            return false;
        const uint8_t set_eax_1[] = {0x31, 0xC0, 0xFF, 0xC0, 0x90};
        std::memcpy(base + 0x5451F, set_eax_1, sizeof(set_eax_1));
        base[0xB2DEC] = 0;
        base[0xB2DED] = 0;
        base[0xB2DEE] = 1;
        base[0xB2E21] = 1;
        std::memcpy(base + 0xB2E24, &shacc_mod, sizeof(shacc_mod));
        g_piglet_base = base;
        g_shacc_handle = shacc_mod;
        return true;
    }
    return false;
}

// Swaps the shader compiler for a fresh copy. Called on the render thread between
// compiles, with the GPU idle. Returns false if it could not, and the old one stays.
// The system C library's heap -- where Piglet and its compiler keep their objects --
// as libSceLibcInternal reports it (malloc_stats_fast), into the boot trace.
struct LibcManagedSize { uint16_t size, version; uint32_t reserved; size_t max_system, cur_system, max_inuse, cur_inuse; };
void log_libc_heap(const char* when) {
    static int (*stats)(LibcManagedSize*) = nullptr;
    static bool looked = false;
    if (!looked) {
        looked = true;
        OrbisKernelModule handles[256];
        size_t count = 0;
        if (sceKernelGetModuleList(handles, 256, &count) == 0) {
            for (size_t i = 0; i < count && !stats; i++) {
                OrbisKernelModuleInfo info{};
                info.size = sizeof(info);
                if (sceKernelGetModuleInfo(handles[i], &info) != 0 || std::strcmp(info.name, "libSceLibcInternal.sprx") != 0) continue;
                void* f = nullptr;
                if (sceKernelDlsym(handles[i], "malloc_stats_fast", &f) == 0) stats = (int (*)(LibcManagedSize*))f;
            }
        }
        if (!stats) ps4_log("[heap] malloc_stats_fast not found");
    }
    // Also free flexible memory (the ~255 MiB pool Piglet, our heap and the guest RAM share)
    // and free system-internal memory, from libkernel.
    static int32_t (*flex_free)(size_t*) = nullptr;
    static int32_t (*internal_free)(size_t*) = nullptr;
    static bool looked_k = false;
    if (!looked_k) {
        looked_k = true;
        OrbisKernelModule handles[256];
        size_t count = 0;
        if (sceKernelGetModuleList(handles, 256, &count) == 0) {
            for (size_t i = 0; i < count; i++) {
                OrbisKernelModuleInfo info{};
                info.size = sizeof(info);
                if (sceKernelGetModuleInfo(handles[i], &info) != 0 || std::strncmp(info.name, "libkernel", 9) != 0) continue;
                void* f = nullptr;
                if (!flex_free && sceKernelDlsym(handles[i], "sceKernelAvailableFlexibleMemorySize", &f) == 0) flex_free = (int32_t (*)(size_t*))f;
                f = nullptr;
                if (!internal_free && sceKernelDlsym(handles[i], "sceKernelInternalMemoryGetAvailableSize", &f) == 0) internal_free = (int32_t (*)(size_t*))f;
            }
        }
    }
    char extra[96] = "";
    {
        size_t ff = 0, inf = 0;
        const bool have_f = flex_free && flex_free(&ff) == 0;
        const bool have_i = internal_free && internal_free(&inf) == 0;
        snprintf(extra, sizeof(extra), " | flexible free %s%.1f MB, internal free %s%.1f MB", have_f ? "" : "?", ff / 1048576.0,
                 have_i ? "" : "?", inf / 1048576.0);
    }
    if (!stats) {
        char msg2[160];
        snprintf(msg2, sizeof(msg2), "[heap] %s:%s", when, extra);
        if (ps4_boot_trace) ps4_boot_trace(msg2);
        return;
    }
    LibcManagedSize m{};
    m.size = sizeof(m);
    m.version = 1;
    char msg[300];
    const int rc = stats(&m);
    snprintf(msg, sizeof(msg), "[heap] %s: in use %.1f MB (peak %.1f), heap %.1f MB (peak %.1f)%s%s", when,
             m.cur_inuse / 1048576.0, m.max_inuse / 1048576.0, m.cur_system / 1048576.0, m.max_system / 1048576.0,
             rc ? " (stats call failed)" : "", extra);
    if (ps4_boot_trace) ps4_boot_trace(msg);
}

bool reset_shader_compiler() {
    static int resets = 0;
    char msg[160];
    if (!g_piglet_base || g_shacc_handle < 0 || g_shacc_path.empty()) return false;
    const int32_t old = g_shacc_handle;
    int32_t rc = sceKernelStopUnloadModule(old, 0, nullptr, 0, nullptr, nullptr);
    if (rc < 0) {
        snprintf(msg, sizeof(msg), "[shaders] compiler reset: unload failed (0x%x), keeping the old one", rc);
        ps4_log(msg);
        return false;
    }
    int32_t mstart = 0;
    int32_t nh = -1;
    if (g_shacc_goldhen) {
        uint8_t bk[128] = {};
        goldhen_cmd(2, bk);
        nh = sceKernelLoadStartModule(g_shacc_path.c_str(), 0, nullptr, 0, nullptr, &mstart);
        goldhen_cmd(3, bk);
    } else {
        nh = sceKernelLoadStartModule(g_shacc_path.c_str(), 0, nullptr, 0, nullptr, &mstart);
    }
    if (nh < 0) {
        snprintf(msg, sizeof(msg), "[shaders] compiler reset: reload FAILED (0x%x) -- no compiler now", nh);
        ps4_log(msg);
        return false;
    }
    std::memcpy(g_piglet_base + 0xB2E24, &nh, sizeof(nh));
    g_shacc_handle = nh;
    snprintf(msg, sizeof(msg), "[shaders] compiler reset #%d: handle 0x%x -> 0x%x", ++resets, old, nh);
    ps4_log(msg);
    log_module_map();
    return true;
}

bool init_piglet() {
    int32_t mstart = 0;
    std::string pfx = std::string("/") + sceKernelGetFsSandboxRandomWord() + "/common/lib";
    const char* dirs[] = { "/app0/sce_module", "/data/self/system/common/lib", "/data/DolphinPS4/modules", "/data/fzerogx/modules", pfx.c_str() };
    int32_t piglet = -1, shacc = -1;
    for (const char* d : dirs) {
        std::string pp = std::string(d) + "/libScePigletv2VSH.sprx";
        std::string sp = std::string(d) + "/libSceShaccVSH.sprx";
        piglet = sceKernelLoadStartModule(pp.c_str(), 0, nullptr, 0, nullptr, &mstart);
        if (piglet < 0) {
            uint8_t bk[128] = {};
            goldhen_cmd(2, bk);
            piglet = sceKernelLoadStartModule(pp.c_str(), 0, nullptr, 0, nullptr, &mstart);
            if (piglet >= 0) shacc = sceKernelLoadStartModule(sp.c_str(), 0, nullptr, 0, nullptr, &mstart);
            goldhen_cmd(3, bk);
            g_shacc_goldhen = true;
        } else {
            shacc = sceKernelLoadStartModule(sp.c_str(), 0, nullptr, 0, nullptr, &mstart);
            g_shacc_goldhen = false;
        }
        if (piglet >= 0 && shacc >= 0) {
            g_shacc_path = sp;
            char msg[128]; snprintf(msg, sizeof(msg), "Piglet+Shacc loaded from %s", d); ps4_log(msg);
            break;
        }
        if (piglet >= 0) { sceKernelStopUnloadModule(piglet, 0, nullptr, 0, nullptr, nullptr); piglet = -1; }
    }
    if (piglet < 0 || shacc < 0) {
        char msg[96]; snprintf(msg, sizeof(msg), "Failed to load Piglet/Shacc (piglet=0x%x shacc=0x%x)", piglet, shacc);
        ps4_log(msg);
        return false;
    }
    if (!patch_piglet(shacc)) ps4_log("Warning: patch_piglet failed");

    OrbisPglConfig pgl{};
    pgl.size = sizeof(pgl);
    pgl.flags = ORBIS_PGL_FLAGS_USE_COMPOSITE_EXT | ORBIS_PGL_FLAGS_USE_FLEXIBLE_MEMORY | 0x60;
    pgl.processOrder = 1;
    pgl.systemSharedMemorySize = (uint64_t)g_pgl_system_mb * 1024 * 1024;
    pgl.videoSharedMemorySize = (uint64_t)g_pgl_video_mb * 1024 * 1024;
    {
        char pm[96];
        snprintf(pm, sizeof(pm), "Piglet: system memory %d MB, video memory %d MB", g_pgl_system_mb, g_pgl_video_mb);
        ps4_log(pm);
    }
    pgl.maxMappedFlexibleMemory = 0xFFFFFFFF;
    pgl.drawCommandBufferSize = 16 * 1024 * 1024;
    pgl.lcueResourceBufferSize = 32 * 1024 * 1024;
    pgl.dbgPosCmd_0x40 = kWidth;
    pgl.dbgPosCmd_0x44 = kHeight;
    pgl.unk_0x5C = 2;
    auto dlsym_fn = [&](const char* sym) -> void* {
        void* p = nullptr;
        sceKernelDlsym(piglet, sym, &p);
        return p;
    };
    auto pSetCfg = reinterpret_cast<int(*)(const OrbisPglConfig*)>(dlsym_fn("scePigletSetConfigurationVSH"));
    auto pGetDisplay = reinterpret_cast<EGLDisplay(*)(EGLNativeDisplayType)>(dlsym_fn("eglGetDisplay"));
    auto pInit = reinterpret_cast<EGLBoolean(*)(EGLDisplay, EGLint*, EGLint*)>(dlsym_fn("eglInitialize"));
    auto pBindAPI = reinterpret_cast<EGLBoolean(*)(EGLenum)>(dlsym_fn("eglBindAPI"));
    auto pChooseCfg = reinterpret_cast<EGLBoolean(*)(EGLDisplay, const EGLint*, EGLConfig*, EGLint, EGLint*)>(dlsym_fn("eglChooseConfig"));
    auto pCreateSurf = reinterpret_cast<EGLSurface(*)(EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint*)>(dlsym_fn("eglCreateWindowSurface"));
    auto pCreateCtx = reinterpret_cast<EGLContext(*)(EGLDisplay, EGLConfig, EGLContext, const EGLint*)>(dlsym_fn("eglCreateContext"));
    auto pMakeCur = reinterpret_cast<EGLBoolean(*)(EGLDisplay, EGLSurface, EGLSurface, EGLContext)>(dlsym_fn("eglMakeCurrent"));
    auto pSwapInt = reinterpret_cast<EGLBoolean(*)(EGLDisplay, EGLint)>(dlsym_fn("eglSwapInterval"));
    g_eglSwapBuffers = reinterpret_cast<EGLBoolean(*)(EGLDisplay, EGLSurface)>(dlsym_fn("eglSwapBuffers"));
    auto pGetErr = reinterpret_cast<EGLint(*)()>(dlsym_fn("eglGetError"));
    auto pGetProc = reinterpret_cast<void*(*)(const char*)>(dlsym_fn("eglGetProcAddress"));

    if (!pSetCfg || !pSetCfg(&pgl)) { ps4_log("scePigletSetConfigurationVSH failed"); return false; }
    ps4_log("Piglet: SetConfiguration ok");

    g_display = pGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj = 0, min = 0;
    if (g_display == EGL_NO_DISPLAY || !pInit(g_display, &maj, &min)) {
        char buf[64]; snprintf(buf, sizeof(buf), "EGL init failed: 0x%x", pGetErr()); ps4_log(buf); return false;
    }
    ps4_log("Piglet: eglInitialize ok");
    pBindAPI(EGL_OPENGL_ES_API);

    const EGLint cfg_a[] = { EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                             EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8,
                             EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_NONE };
    EGLConfig cfg{}; EGLint ncfg = 0;
    if (!pChooseCfg(g_display, cfg_a, &cfg, 1, &ncfg) || ncfg < 1) {
        char buf[64]; snprintf(buf, sizeof(buf), "eglChooseConfig failed: 0x%x", pGetErr()); ps4_log(buf); return false;
    }

    static OrbisPglWindow win{0, kWidth, kHeight};
    g_surface = pCreateSurf(g_display, cfg, reinterpret_cast<EGLNativeWindowType>(&win), nullptr);
    const EGLint ctx_a3[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    const EGLint ctx_a2[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    g_context = pCreateCtx(g_display, cfg, EGL_NO_CONTEXT, ctx_a3);
    if (g_context == EGL_NO_CONTEXT) {
        ps4_log("eglCreateContext(3) returned 0, trying version 2...");
        g_context = pCreateCtx(g_display, cfg, EGL_NO_CONTEXT, ctx_a2);
    }
    if (g_surface == EGL_NO_SURFACE || g_context == EGL_NO_CONTEXT || !pMakeCur(g_display, g_surface, g_surface, g_context)) {
        char buf[96]; snprintf(buf, sizeof(buf), "EGL surf/ctx failed: surf=%p ctx=%p err=0x%x", g_surface, g_context, pGetErr()); ps4_log(buf); return false;
    }

    ps4_log("Piglet: eglMakeCurrent ok");
    pSwapInt(g_display, 0);

    // A second context sharing this one's objects, for building shaders on a thread of
    // their own (render_set_compile_context; used when tuning async_compile=1). It needs a
    // surface to be current with: a 1x1 pbuffer, or none if the driver allows that.
    {
        static EGLContext s_cctx = pCreateCtx(g_display, cfg, g_context, ctx_a3);
        static EGLSurface s_cpbuf = EGL_NO_SURFACE;
        static auto s_make_cur = pMakeCur;
        static auto s_get_err = pGetErr;
        auto pCreatePbuf = reinterpret_cast<EGLSurface(*)(EGLDisplay, EGLConfig, const EGLint*)>(dlsym_fn("eglCreatePbufferSurface"));
        if (s_cctx != EGL_NO_CONTEXT && pCreatePbuf) {
            const EGLint pa[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
            s_cpbuf = pCreatePbuf(g_display, cfg, pa);
        }
        char msg[128];
        snprintf(msg, sizeof(msg), "Piglet: shader-build context %s, pbuffer %s", s_cctx != EGL_NO_CONTEXT ? "made" : "NOT made",
                 s_cpbuf != EGL_NO_SURFACE ? "made" : "not made");
        ps4_log(msg);
        if (s_cctx != EGL_NO_CONTEXT) {
            gx::render_set_compile_context([]() -> bool {
                if (s_cpbuf != EGL_NO_SURFACE && s_make_cur(g_display, s_cpbuf, s_cpbuf, s_cctx)) return true;
                if (s_make_cur(g_display, EGL_NO_SURFACE, EGL_NO_SURFACE, s_cctx)) return true;
                char m2[96];
                snprintf(m2, sizeof(m2), "Piglet: shader-build context could not be made current: 0x%x", s_get_err());
                ps4_log(m2);
                return false;
            });
        }
    }
    static int32_t s_piglet_handle = piglet;
    static auto s_get_proc = pGetProc;
    gl_load_with([](const char* name) -> void* {
        void* p = nullptr;
        if (sceKernelDlsym(s_piglet_handle, name, &p) == 0 && p) return p;
        return s_get_proc ? s_get_proc(name) : nullptr;
    });
    // Sony's extension that hands back a compiled shader (see render_set_piglet_shader_binary).
    {
        void* gb = nullptr;
        if (sceKernelDlsym(piglet, "glPigletGetShaderBinarySCE", &gb) != 0 || !gb) gb = pGetProc ? pGetProc("glPigletGetShaderBinarySCE") : nullptr;
        gx::render_set_piglet_shader_binary(gb);
        ps4_log(gb ? "Piglet: glPigletGetShaderBinarySCE found" : "Piglet: glPigletGetShaderBinarySCE NOT found");
    }
    return true;
}

uint8_t stick_gc(uint8_t v, bool inv) {
    float n = (static_cast<int>(v) - 128) / 127.0f;
    if (inv) n = -n;
    if (std::abs(n) < 0.08f) return 128;
    return static_cast<uint8_t>(std::clamp(128 + static_cast<int>(n * 100.0f), 0, 255));
}

void update_pad() {
    PadState p{}; p.connected = true;
    OrbisPadData d{};
    if (g_pad_handle >= 0 && scePadReadState(g_pad_handle, &d) == 0 && d.connected) {
        uint32_t b = d.buttons;
        if (b & ORBIS_PAD_BUTTON_CROSS) p.buttons |= PAD_A;
        if (b & ORBIS_PAD_BUTTON_SQUARE) p.buttons |= PAD_B;
        if (b & ORBIS_PAD_BUTTON_CIRCLE) p.buttons |= PAD_X;
        if (b & ORBIS_PAD_BUTTON_TRIANGLE) p.buttons |= PAD_Y;
        if (b & ORBIS_PAD_BUTTON_R1) p.buttons |= PAD_Z;
        if (b & ORBIS_PAD_BUTTON_OPTIONS) p.buttons |= PAD_START;
        if (b & ORBIS_PAD_BUTTON_UP) p.buttons |= PAD_UP;
        if (b & ORBIS_PAD_BUTTON_DOWN) p.buttons |= PAD_DOWN;
        if (b & ORBIS_PAD_BUTTON_LEFT) p.buttons |= PAD_LEFT;
        if (b & ORBIS_PAD_BUTTON_RIGHT) p.buttons |= PAD_RIGHT;
        // L3+R3 (both sticks pressed in): snapshot of the next frame, for diagnosing.
        static bool snap_held = false;
        const bool snap = (b & ORBIS_PAD_BUTTON_L3) && (b & ORBIS_PAD_BUTTON_R3);
        if (snap && !snap_held) gx::render_request_snap();
        snap_held = snap;
        p.stick_x = stick_gc(d.leftStick.x, false); p.stick_y = stick_gc(d.leftStick.y, true);
        p.cstick_x = stick_gc(d.rightStick.x, false); p.cstick_y = stick_gc(d.rightStick.y, true);
        p.trig_l = d.analogButtons.l2; p.trig_r = d.analogButtons.r2;
        if (p.trig_l > 220 || (b & ORBIS_PAD_BUTTON_L1)) { p.buttons |= PAD_L; if (b & ORBIS_PAD_BUTTON_L1) p.trig_l = 255; }
        if (p.trig_r > 220) p.buttons |= PAD_R;
        static bool vibe_on = false;
        bool m = pad_motor(0);
        if (m || vibe_on) { OrbisPadVibeParam vp{uint8_t(m ? 180 : 0), uint8_t(m ? 220 : 0)}; scePadSetVibration(g_pad_handle, &vp); }
        vibe_on = m;
    }
    pad_set_state(0, p);
}
}  // namespace

int main(int, char**) {
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SYSTEM_SERVICE);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_USER_SERVICE);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_PAD);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_AUDIOOUT);
    sceSystemServiceHideSplashScreen();
    ps4_log("stage: main start");
    reinterpret_cast<int(*)(OrbisPthread, uint64_t)>(scePthreadSetaffinity)(scePthreadSelf(), 0x01);
    reinterpret_cast<int(*)(OrbisPthread, int)>(scePthreadSetprio)(scePthreadSelf(), 256);

    std::string iso;
    for (const char* dir : {"/app0/rom", "/data/fzerogx", "/mnt/usb0/fzerogx"}) {
        if (!(iso = plat_find_file(dir, ".iso")).empty() || !(iso = plat_find_file(dir, ".ciso")).empty()) break;
    }
    if (iso.empty() || !plat_readable(iso.c_str())) { ps4_log("No ISO/CISO found"); return 1; }

    ps4_log(("stage: iso=" + iso).c_str());
    OrbisUserServiceInitializeParams up{256}; sceUserServiceInitialize(&up);
    if (sceUserServiceGetInitialUser(&g_user_id) < 0) g_user_id = ORBIS_USER_SERVICE_USER_ID_SYSTEM;
    // The two Piglet sizes have to be known before the driver starts, ahead of the rest of
    // tuning.txt (read further down, where these lines are skipped).
    if (FILE* tf = fopen("/data/fzerogx/tuning.txt", "r")) {
        char line[128];
        int v;
        while (fgets(line, sizeof(line), tf)) {
            if (sscanf(line, " piglet_system_mb = %d", &v) == 1 && v >= 32 && v <= 512) g_pgl_system_mb = v;
            if (sscanf(line, " piglet_video_mb = %d", &v) == 1 && v >= 64 && v <= 1024) g_pgl_video_mb = v;
        }
        fclose(tf);
    }
    if (!init_piglet()) return 1;
    ps4_log("stage: piglet ok");
    log_module_map();
    log_libc_heap("after Piglet start");
    mem_init(); timing_init();
    ps4_log("stage: mem+timing ok");
    scePadInit(); g_pad_handle = scePadOpen(g_user_id, 0, 0, nullptr);

    plat_make_dirs("/data/fzerogx");
    g_memcard_path = "/data/fzerogx/memcard_a.raw";
    gx::render_set_shader_cache("/data/fzerogx/shaders.bin");
    // The game reads a draw-sync token once a frame, and each read waited for the graphics
    // front end to reach it: 5-30 ms a race frame. With the lag on, a read sees the token
    // as of the last frame boundary (a GPU a frame behind, as on real hardware), which the
    // front end has nearly always passed already. See "draw-sync lag" in gx/fifo.cpp.
    gx::set_draw_sync_lag(true);

    // Test switches, read from /data/fzerogx/tuning.txt if it is there, one "name=value"
    // a line, so a build can be tried several ways without rebuilding:
    //   async_drawdone=0   the game waits for the GPU at each draw-done again (exact)
    //   shader_cap=400     compiles a session may make before reusing the nearest shader
    //   release_compiler=0 do not call glReleaseShaderCompiler after each compile
    //   coalesce=0         do not merge runs of same-state draws into one GL draw
    //   fe_frames=1        frames the game may run ahead of the graphics front end (2)
    //   tex_cache=350      decoded textures kept before the oldest are dropped
    //   efb_copies=512     GPU-made textures (EFB copies) kept before the oldest are dropped
    //                      (a dropped copy is lost: 192 lost menu textures after a long attract loop)
    //                      (650/512 filled flexible memory to 2 MB in an hour at internal scale 3;
    //                      menus then lost their car models)
    //   pace_slack_ms=20   how far game time may run ahead of real time before sleeping (0: as upstream)
    //   ticks_per_edge=6   guest time per loop iteration (upstream: 2)
    //   ring_fence=0       do not wait for the GPU before refilling a vertex buffer
    //   sync_lag=0         token reads wait for the GPU again (upstream's default)
    //   tex_reuse=0        a re-uploaded texture gets a new GL texture (upstream) instead of
    //                      being rewritten in place
    {
        int shader_cap = 400, release_compiler = 1, async_drawdone = 1, coalesce = 1;
        int fe_frames = 2, tex_cache = 350, efb_copies = 512, pace_slack_ms = 20, ticks_per_edge = 6, ring_fence = 1, tex_reuse = 1, sync_lag = 1;
        if (FILE* tf = fopen("/data/fzerogx/tuning.txt", "r")) {
            char line[128];
            while (fgets(line, sizeof(line), tf)) {
                int v;
                // "env NAME=VALUE" sets an environment variable, for the runtime's own
                // diagnostic switches (GCN_NO_COMP, GCN_XF_THREADS, ...), which read it.
                unsigned watch_addr;
                if (sscanf(line, " watch = %x", &watch_addr) == 1) {
                    gcn_watch_set(watch_addr, 0x10000);
                    char wm[80];
                    snprintf(wm, sizeof(wm), "[tuning] watch %08X (+64 KB)", watch_addr);
                    if (ps4_boot_trace) ps4_boot_trace(wm);
                    continue;
                }
                unsigned hide_addr;
                if (sscanf(line, " tex_hide = %x", &hide_addr) == 1) {
                    gx::texture_hide(hide_addr);
                    char hm[80];
                    snprintf(hm, sizeof(hm), "[tuning] tex_hide %08X", hide_addr);
                    if (ps4_boot_trace) ps4_boot_trace(hm);
                    continue;
                }
                int prebuild;
                if (sscanf(line, " shader_prebuild = %d", &prebuild) == 1) {
                    gx::render_set_shader_prebuild(prebuild);
                    char pm[64];
                    snprintf(pm, sizeof(pm), "[tuning] shader_prebuild %d", prebuild);
                    if (ps4_boot_trace) ps4_boot_trace(pm);
                    continue;
                }
                char prec[16];
                if (sscanf(line, " shader_precision = %15s", prec) == 1) {
                    const bool medium = strcmp(prec, "medium") == 0;
                    gx::shadergen_set_pixel_mediump(medium);
                    if (ps4_boot_trace) ps4_boot_trace(medium ? "[tuning] shader_precision medium (pixel shaders)" : "[tuning] shader_precision high");
                    continue;
                }
                int dasync;
                if (sscanf(line, " dsp_async = %d", &dasync) == 1) {
                    ax_set_async(dasync != 0);
                    if (ps4_boot_trace) ps4_boot_trace(dasync ? "[tuning] dsp_async on (audio mixed on its own thread)" : "[tuning] dsp_async off");
                    continue;
                }
                int nrev;
                if (sscanf(line, " native_reverb = %d", &nrev) == 1) {
                    ax_reverb_set_native(nrev != 0);
                    if (ps4_boot_trace) ps4_boot_trace(nrev ? "[tuning] native_reverb on" : "[tuning] native_reverb off (recompiled reverb)");
                    continue;
                }
                int tprof;
                if (sscanf(line, " task_profile = %d", &tprof) == 1) {
                    gcn_race_set_task_profile(tprof != 0);
                    if (ps4_boot_trace) ps4_boot_trace(tprof ? "[tuning] task_profile on" : "[tuning] task_profile off");
                    continue;
                }
                int cmax;
                if (sscanf(line, " catchup = %d", &cmax) == 1) {
                    gcn_race_set_catchup(cmax);
                    char cm[64];
                    snprintf(cm, sizeof(cm), "[tuning] catchup %d", cmax);
                    if (ps4_boot_trace) ps4_boot_trace(cm);
                    continue;
                }
                int ssample;
                if (sscanf(line, " stack_sample = %d", &ssample) == 1) {
                    extern bool g_stack_sample;
                    g_stack_sample = ssample != 0;
                    if (ps4_boot_trace) ps4_boot_trace(g_stack_sample ? "[tuning] stack_sample on" : "[tuning] stack_sample off");
                    continue;
                }
                int slive;
                if (sscanf(line, " shader_live = %d", &slive) == 1) {
                    gx::render_set_shader_live(slive);
                    char cm[64];
                    snprintf(cm, sizeof(cm), "[tuning] shader_live %d", slive);
                    if (ps4_boot_trace) ps4_boot_trace(cm);
                    continue;
                }
                int creset;
                if (sscanf(line, " compiler_reset = %d", &creset) == 1) {
                    g_compiler_reset_every = creset < 0 ? 0 : creset;
                    char cm[64];
                    snprintf(cm, sizeof(cm), "[tuning] compiler_reset every %d compiles", g_compiler_reset_every);
                    if (ps4_boot_trace) ps4_boot_trace(cm);
                    continue;
                }
                int iscale;
                if (sscanf(line, " internal_scale = %d", &iscale) == 1) {
                    if (iscale >= 1 && iscale <= 4) g_internal_scale = iscale;
                    char im[64];
                    snprintf(im, sizeof(im), "[tuning] internal_scale %d (%dx%d)", g_internal_scale, 640 * g_internal_scale, 528 * g_internal_scale);
                    if (ps4_boot_trace) ps4_boot_trace(im);
                    continue;
                }
                int skim_async;
                if (sscanf(line, " skim_async = %d", &skim_async) == 1) {
                    fifo_set_skim_async(skim_async);
                    char sa[64];
                    snprintf(sa, sizeof(sa), "[tuning] skim_async %d", skim_async);
                    if (ps4_boot_trace) ps4_boot_trace(sa);
                    continue;
                }
                int drain_kb;
                if (sscanf(line, " drain_batch_kb = %d", &drain_kb) == 1) {
                    fifo_set_drain_batch_kb(drain_kb);
                    char dm2[64];
                    snprintf(dm2, sizeof(dm2), "[tuning] drain_batch_kb %d", drain_kb);
                    if (ps4_boot_trace) ps4_boot_trace(dm2);
                    continue;
                }
                int skim_kb;
                if (sscanf(line, " skim_batch_kb = %d", &skim_kb) == 1) {
                    fifo_set_skim_batch_kb(skim_kb);
                    char sm[64];
                    snprintf(sm, sizeof(sm), "[tuning] skim_batch_kb %d", skim_kb);
                    if (ps4_boot_trace) ps4_boot_trace(sm);
                    continue;
                }
                int vbo_floor;
                if (sscanf(line, " vbo_floor_mb = %d", &vbo_floor) == 1) {
                    gx::render_set_vbo_floor_mb(vbo_floor);
                    char vm[64];
                    snprintf(vm, sizeof(vm), "[tuning] vbo_floor_mb %d", vbo_floor);
                    if (ps4_boot_trace) ps4_boot_trace(vm);
                    continue;
                }
                int async_compile;
                if (sscanf(line, " async_compile = %d", &async_compile) == 1) {
                    gx::render_set_async_compile(async_compile != 0);
                    if (ps4_boot_trace) ps4_boot_trace(async_compile ? "[tuning] async_compile on" : "[tuning] async_compile off");
                    continue;
                }
                int tex_storage;
                if (sscanf(line, " tex_storage = %d", &tex_storage) == 1) {
                    gx::render_set_tex_storage(tex_storage != 0);
                    if (ps4_boot_trace) ps4_boot_trace(tex_storage ? "[tuning] tex_storage on" : "[tuning] tex_storage off");
                    continue;
                }
                int rslow;
                if (sscanf(line, " rslow_ms = %d", &rslow) == 1) {
                    gx::render_set_rslow_ms(rslow);
                    char rm[64];
                    snprintf(rm, sizeof(rm), "[tuning] rslow_ms %d", rslow);
                    if (ps4_boot_trace) ps4_boot_trace(rm);
                    continue;
                }
                int pack_check;
                if (sscanf(line, " pack_check = %d", &pack_check) == 1) {
                    gx::render_set_pack_check(pack_check != 0);
                    if (ps4_boot_trace) ps4_boot_trace(pack_check ? "[tuning] pack_check on" : "[tuning] pack_check off");
                    continue;
                }
                int compile_restore;
                if (sscanf(line, " compile_restore = %d", &compile_restore) == 1) {
                    gx::render_set_compile_restore(compile_restore != 0);
                    if (ps4_boot_trace) ps4_boot_trace(compile_restore ? "[tuning] compile_restore on" : "[tuning] compile_restore off");
                    continue;
                }
                int small_idx;
                if (sscanf(line, " small_idx = %d", &small_idx) == 1) {
                    gx::render_set_small_idx(small_idx != 0);
                    if (ps4_boot_trace) ps4_boot_trace(small_idx ? "[tuning] small_idx on" : "[tuning] small_idx off");
                    continue;
                }
                int vbo_mode;
                if (sscanf(line, " vbo_upload = %d", &vbo_mode) == 1) {
                    gx::render_set_vbo_upload(vbo_mode);
                    char vm[48];
                    snprintf(vm, sizeof(vm), "[tuning] vbo_upload %d", vbo_mode);
                    if (ps4_boot_trace) ps4_boot_trace(vm);
                    continue;
                }
                unsigned del_delay;
                if (sscanf(line, " tex_del_delay = %u", &del_delay) == 1) {
                    gx::render_set_tex_del_delay(del_delay);
                    char dm[64];
                    snprintf(dm, sizeof(dm), "[tuning] tex_del_delay %u frames", del_delay);
                    if (ps4_boot_trace) ps4_boot_trace(dm);
                    continue;
                }
                unsigned hide_fmt;
                if (sscanf(line, " hide_efbfmt = %x", &hide_fmt) == 1) {
                    gx::render_set_hide_efbfmt((int)hide_fmt);
                    char hm[64];
                    snprintf(hm, sizeof(hm), "[tuning] hide_efbfmt %02X", hide_fmt);
                    if (ps4_boot_trace) ps4_boot_trace(hm);
                    continue;
                }
                int trace_efb;
                if (sscanf(line, " trace_efb = %d", &trace_efb) == 1) {
                    gx::render_set_trace_efb(trace_efb != 0);
                    if (ps4_boot_trace) ps4_boot_trace(trace_efb ? "[tuning] trace_efb on" : "[tuning] trace_efb off");
                    continue;
                }
                unsigned trace_addr;
                if (sscanf(line, " tex_trace = %x", &trace_addr) == 1) {
                    gx::texture_trace(trace_addr);
                    char tm[80];
                    snprintf(tm, sizeof(tm), "[tuning] tex_trace %08X -> /data/fzerogx/drawtrace.txt", trace_addr);
                    if (ps4_boot_trace) ps4_boot_trace(tm);
                    continue;
                }
                if (!strncmp(line, "env ", 4)) {
                    char* nv = line + 4;
                    nv[strcspn(nv, "\r\n")] = 0;
                    if (char* eq = strchr(nv, '=')) {
                        *eq = 0;
                        setenv(nv, eq + 1, 1);
                        char em[160];
                        snprintf(em, sizeof(em), "[tuning] env %s=%s", nv, eq + 1);
                        if (ps4_boot_trace) ps4_boot_trace(em);
                    }
                    continue;
                }
                if (sscanf(line, " shader_cap = %d", &v) == 1) shader_cap = v;
                else if (sscanf(line, " release_compiler = %d", &v) == 1) release_compiler = v;
                else if (sscanf(line, " async_drawdone = %d", &v) == 1) async_drawdone = v;
                else if (sscanf(line, " coalesce = %d", &v) == 1) coalesce = v;
                else if (sscanf(line, " fe_frames = %d", &v) == 1) fe_frames = v;
                else if (sscanf(line, " tex_cache = %d", &v) == 1) tex_cache = v;
                else if (sscanf(line, " efb_copies = %d", &v) == 1) efb_copies = v;
                else if (sscanf(line, " pace_slack_ms = %d", &v) == 1) pace_slack_ms = v;
                else if (sscanf(line, " ticks_per_edge = %d", &v) == 1) ticks_per_edge = v;
                else if (sscanf(line, " ring_fence = %d", &v) == 1) ring_fence = v;
                else if (sscanf(line, " tex_reuse = %d", &v) == 1) tex_reuse = v;
                else if (sscanf(line, " sync_lag = %d", &v) == 1) sync_lag = v;
            }
            fclose(tf);
        }
        gx::render_set_shader_limits(shader_cap, release_compiler != 0);
        gx::set_async_drawdone(async_drawdone != 0);
        gx::render_set_coalesce(coalesce != 0);
        gx::set_fe_max_frames(fe_frames);
        gx::texture_set_limits(tex_cache, efb_copies);
        clock_set_pace_slack_ms(pace_slack_ms);
        clock_set_ticks_per_edge(ticks_per_edge);
        gx::render_set_ring_fence(ring_fence != 0);
        gx::render_set_tex_reuse(tex_reuse != 0);
        gx::set_draw_sync_lag(sync_lag != 0);
        char msg[384];
        snprintf(msg, sizeof(msg), "[tuning] shader_cap=%d release_compiler=%d async_drawdone=%d coalesce=%d fe_frames=%d tex_cache=%d efb_copies=%d pace_slack_ms=%d ticks_per_edge=%d ring_fence=%d tex_reuse=%d sync_lag=%d",
                 shader_cap, release_compiler, async_drawdone, coalesce, fe_frames, tex_cache, efb_copies, pace_slack_ms, ticks_per_edge, ring_fence, tex_reuse, sync_lag);
        if (ps4_boot_trace) ps4_boot_trace(msg);
    }
    ps4_log("stage: render_init");
    gx::render_set_heap_log(log_libc_heap);
    gx::render_set_compiler_reset(g_compiler_reset_every ? reset_shader_compiler : nullptr, g_compiler_reset_every);
    gx::render_init(g_internal_scale);
    ps4_log("stage: render_init ok");

    ps4_log("stage: boot_load");
    uint32_t entry = boot_load(iso.c_str());
    ps4_log("stage: boot_load ok");
    reinterpret_cast<int(*)(OrbisPthread, uint64_t)>(scePthreadSetaffinity)(scePthreadSelf(), 0x3C);
    threads_start_boot(entry);
    reinterpret_cast<int(*)(OrbisPthread, uint64_t)>(scePthreadSetaffinity)(scePthreadSelf(), 0x01);
    reinterpret_cast<int(*)(OrbisPthread, int)>(scePthreadSetprio)(scePthreadSelf(), 256);
    ps4_log("stage: threads started");
    ps4_log(audio_open() ? "stage: audio ok" : "stage: audio failed");

    uint32_t frames = 0;
    double sum_wait = 0.0, sum_exec = 0.0, sum_swap = 0.0, sum_sh_ms = 0.0;
    int sum_sh = 0, sum_tex = 0, stutters = 0;
    auto t0 = std::chrono::steady_clock::now();
    auto last_present = t0;
    for (;;) {
        update_pad();
        gx::render_set_window_size(kWidth, kHeight);
        auto tw0 = std::chrono::steady_clock::now();
        auto b = gx::take_batch(4);
        if (!b) continue;
        double wait_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tw0).count();
        int n_tex = (int)b->new_textures.size();
        int n_draws = (int)b->cmds.size();
        auto te0 = std::chrono::steady_clock::now();
        bool drew = gx::render_execute(*b);
        double exec_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - te0).count();
        int sh_c = 0, ns_c = 0;
        double sh_ms = 0.0, ns_ms = 0.0;
        gx::render_get_stall_stats(&sh_c, &sh_ms, &ns_c, &ns_ms);
        if (drew) {
            auto ts0 = std::chrono::steady_clock::now();
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            g_eglSwapBuffers(g_display, g_surface);
            auto now = std::chrono::steady_clock::now();
            double swap_ms = std::chrono::duration<double, std::milli>(now - ts0).count();
            double frame_ms = std::chrono::duration<double, std::milli>(now - last_present).count();
            last_present = now;
            frames++;
            sum_wait += wait_ms; sum_exec += exec_ms; sum_swap += swap_ms;
            sum_sh += sh_c; sum_sh_ms += sh_ms; sum_tex += n_tex;
            if (frame_ms > 85.0 && stutters < 40) {
                stutters++;
                char smsg[192];
                snprintf(smsg, sizeof(smsg), "STUTTER %.0fms (wait=%.1f exec=%.1f swap=%.1f | sh=%d(%.0fms) state=%d(%.0fms) tex=%d cmds=%d)",
                         frame_ms, wait_ms, exec_ms, swap_ms, sh_c, sh_ms, ns_c, ns_ms, n_tex, n_draws);
                ps4_log(smsg);
            }
            double secs = std::chrono::duration<double>(now - t0).count();
            if (secs >= 5.0) {
                static double last_rcpu = -1.0;
                const double rcpu = thread_cpu_ms();
                const double rbusy = (rcpu >= 0 && last_rcpu >= 0) ? (rcpu - last_rcpu) / (secs * 10.0) : -1.0;
                last_rcpu = rcpu;
                char msg[224];
                snprintf(msg, sizeof(msg), "FPS: %.1f | avg_ms: wait=%.1f exec=%.1f swap=%.1f | sh=%d(%.0fms) tex=%d | render thread busy %.0f%%",
                         frames / secs, sum_wait / frames, sum_exec / frames, sum_swap / frames, sum_sh, sum_sh_ms, sum_tex, rbusy);
                ps4_log(msg);
                frames = 0; sum_wait = sum_exec = sum_swap = sum_sh_ms = 0.0; sum_sh = sum_tex = 0;
                t0 = now;
            }
        }
    }
}

extern "C" { extern char __text_start[]; }
__attribute__((used, section(".data.rel.ro"))) const void* const g_fself_relro_pad[65536] = { __text_start, (void*)1, (void*)2, (void*)3 };

__attribute__((used)) uint8_t g_fself_data_pad[0x8000] = {1, 2, 3, 4};
