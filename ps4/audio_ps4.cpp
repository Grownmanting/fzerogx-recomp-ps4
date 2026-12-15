#include <orbis/AudioOut.h>
#include <orbis/libkernel.h>
#include <pthread.h>
#include <atomic>
#include <cstdio>
#include <vector>

void audio_render(int16_t* out, int frames);
void audio_open_wav();

namespace {
constexpr int kAudioFrames = 512;
int32_t g_port = -1;
std::atomic<bool> g_running{false};
pthread_t g_thread{};

void* audio_thread_fn(void*) {
    OrbisPthread self = scePthreadSelf();
    reinterpret_cast<int(*)(OrbisPthread, uint64_t)>(scePthreadSetaffinity)(self, 0x06);
    scePthreadSetprio(self, 200);
    std::vector<int16_t> buf(kAudioFrames * 2, 0);
    while (g_running.load(std::memory_order_relaxed)) {
        audio_render(buf.data(), kAudioFrames);
        sceAudioOutOutput(g_port, buf.data());
    }
    sceAudioOutOutput(g_port, nullptr);
    return nullptr;
}
}  // namespace

bool audio_open() {
    if (g_port >= 0) return true;
    int32_t rc = sceAudioOutInit();
    if (rc < 0 && rc != (int32_t)0x80260001) return false;
    g_port = sceAudioOutOpen(ORBIS_USER_SERVICE_USER_ID_SYSTEM, ORBIS_AUDIO_OUT_PORT_TYPE_MAIN,
                             0, kAudioFrames, 48000, ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
    if (g_port < 0) return false;
    int32_t vols[2] = {32768, 32768};
    sceAudioOutSetVolume(g_port, (1 << 0) | (1 << 1), vols);
    audio_open_wav();
    g_running.store(true, std::memory_order_release);
    if (pthread_create(&g_thread, nullptr, audio_thread_fn, nullptr) != 0) {
        g_running.store(false);
        sceAudioOutClose(g_port);
        g_port = -1;
        return false;
    }
    return true;
}

void audio_close() {
    if (g_port < 0) return;
    g_running.store(false, std::memory_order_release);
    pthread_join(g_thread, nullptr);
    sceAudioOutClose(g_port);
    g_port = -1;
}
