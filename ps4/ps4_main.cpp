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
        return true;
    }
    return false;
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
        } else {
            shacc = sceKernelLoadStartModule(sp.c_str(), 0, nullptr, 0, nullptr, &mstart);
        }
        if (piglet >= 0 && shacc >= 0) {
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
    pgl.systemSharedMemorySize = 64 * 1024 * 1024;
    pgl.videoSharedMemorySize = 128 * 1024 * 1024;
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
    static int32_t s_piglet_handle = piglet;
    static auto s_get_proc = pGetProc;
    gl_load_with([](const char* name) -> void* {
        void* p = nullptr;
        if (sceKernelDlsym(s_piglet_handle, name, &p) == 0 && p) return p;
        return s_get_proc ? s_get_proc(name) : nullptr;
    });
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
    if (!init_piglet()) return 1;
    ps4_log("stage: piglet ok");
    mem_init(); timing_init();
    ps4_log("stage: mem+timing ok");
    scePadInit(); g_pad_handle = scePadOpen(g_user_id, 0, 0, nullptr);

    plat_make_dirs("/data/fzerogx");
    g_memcard_path = "/data/fzerogx/memcard_a.raw";
    gx::render_set_shader_cache("/data/fzerogx/shaders.bin");
    ps4_log("stage: render_init");
    gx::render_init(2);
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
                char msg[192];
                snprintf(msg, sizeof(msg), "FPS: %.1f | avg_ms: wait=%.1f exec=%.1f swap=%.1f | sh=%d(%.0fms) tex=%d",
                         frames / secs, sum_wait / frames, sum_exec / frames, sum_swap / frames, sum_sh, sum_sh_ms, sum_tex);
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
