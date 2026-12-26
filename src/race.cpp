// Reading the race out of fze.main's memory. See race.h, and docs/dev/vr.md for how each
// address was found.
#include "race.h"

#include <cmath>
#include <cstdio>
#include <cstring>

#include "recomp.h"
#include "runtime.h"

namespace fzgx {
namespace {

constexpr uint32_t kMainModule = 1;   // fze.main's REL id
constexpr uint32_t kBss = 6;  // its .bss section

// fze.main .bss
constexpr uint32_t kStateOff = 0x3C28;       // RaceState
constexpr uint32_t kPausedOff = 0x25C44;     // 1 while paused (and on the retired screen)
constexpr uint32_t kPlayerRaceOff = 0x25E88; // 1 from the grid to the end of a player's race
constexpr uint32_t kMachineOff = 0x6D838;    // the player's machine (0x2C48C is set in a Grand Prix only)
constexpr uint32_t kCameraOff = 0x83C24;     // the race camera, in the top byte

// The machine (a heap block the race allocates)
constexpr uint32_t kMachineMatrix = 0x14C;   // 3x4, rows
constexpr uint32_t kMachineNormal = 0x1BC;   // the track normal under it

bool in_ram(uint32_t a, uint32_t size) { return a >= 0x80000000u && a + size <= 0x80000000u + RAM_SIZE && !(a & 3); }

float rd_f(uint32_t a) {
    const uint32_t u = mem_r32(a);
    float f;
    memcpy(&f, &u, 4);
    return f;
}

}  // namespace

Race race_read() {
    Race r;
    const uint32_t bss = rels_section_address(kMainModule, kBss);
    if (!bss) return r;
    r.linked = true;
    r.state = (int32_t)mem_r32(bss + kStateOff);
    r.paused = mem_r32(bss + kPausedOff) != 0;
    r.player_race = mem_r32(bss + kPlayerRaceOff) == 1;
    const uint32_t m = mem_r32(bss + kMachineOff);
    r.machine = in_ram(m, 0x400) ? m : 0;
    r.camera = (int)(mem_r32(bss + kCameraOff) >> 24);
    return r;
}

bool machine_pose(uint32_t machine, MachinePose* out) {
    if (!in_ram(machine, 0x400)) return false;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 4; j++) out->m[i][j] = rd_f(machine + kMachineMatrix + (i * 4 + j) * 4);
    for (int i = 0; i < 3; i++) out->normal[i] = rd_f(machine + kMachineNormal + i * 4);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 4; j++)
            if (!std::isfinite(out->m[i][j])) return false;
    const float n = out->normal[0] * out->normal[0] + out->normal[1] * out->normal[1] + out->normal[2] * out->normal[2];
    if (!std::isfinite(n) || fabsf(n - 1.0f) > 0.1f) {   // no track under it: the world's up
        out->normal[0] = 0.0f;
        out->normal[1] = 1.0f;
        out->normal[2] = 0.0f;
    }
    return true;
}

}  // namespace fzgx

// Catch-up steps for the race (recomp/patches.txt, 81837B38). The race steps once per drawn
// frame, so below 60 fps it ran in slow motion. Here the real time that passed is counted in
// 1/60 s steps against the steps the race made; while it is a whole step behind, one more
// whole step runs before the frame is drawn -- both of the step's task lists, as the
// frame's own step runs them (at most g_catchup_max extra per frame; 0 turns it off).
#include <chrono>
#ifdef __PS4__
extern "C" __attribute__((weak)) void ps4_boot_trace(const char* stage);
#endif
extern "C" void fn_8180435C(CPU* c);   // selects the task list in r3
extern "C" void fn_8180407C(CPU* c);   // runs the selected task list
extern "C" void gcn_race_frame_tick();
namespace {
int g_catchup_max = 1;
constexpr uint32_t kStepListA = 0x3C00 + 0x1500;    // fze.main .bss: the step's first task list
constexpr uint32_t kStepListB = 0x23C00 + 0x1F88;   // and its second (skipped while paused)
uint32_t catchup_count();
}
extern "C" void gcn_race_set_catchup(int max_extra) { g_catchup_max = max_extra < 0 ? 0 : max_extra > 3 ? 3 : max_extra; }
extern "C" void gcn_race_steps(CPU* c) {
    const uint32_t extra = catchup_count();
    if (!extra) return;
    const uint32_t bss = rels_section_address(1, 6);
    if (!bss) return;
    const uint32_t a = mem_r32(bss + kStepListA), b = mem_r32(bss + kStepListB);
    if (a < 0x80000000u || a >= 0x81800000u || b < 0x80000000u || b >= 0x81800000u) return;
    const uint32_t lr = c->lr;
    for (uint32_t i = 0; i < extra; i++) {
        c->r[3] = a;
        fn_8180435C(c);
        c->lr = 0x81837B1Cu;   // as the step's own run of this list (the task profiler's phase)
        fn_8180407C(c);
        c->r[3] = b;
        fn_8180435C(c);
        c->lr = 0x81837B3Cu;
        fn_8180407C(c);
    }
    c->lr = lr;
}
namespace {
uint32_t catchup_count() {
    using clk = std::chrono::steady_clock;
    static clk::time_point last, report;
    static double owed = 0.0;
    static uint32_t frames, steps;
    const clk::time_point now = clk::now();
    gcn_race_frame_tick();
    if (last.time_since_epoch().count() == 0) {
        last = report = now;
        return 0;
    }
    double dt_ms = std::chrono::duration<double, std::milli>(now - last).count();
    last = now;
    if (dt_ms > 100.0) dt_ms = 100.0;   // a load or a pause: not something to catch up
    owed += dt_ms * 60.0 / 1000.0 - 1.0;   // the step about to run
    uint32_t extra = 0;
    while (owed >= 1.0 && (int)extra < g_catchup_max) {
        extra++;
        owed -= 1.0;
    }
    if (owed > 2.0) owed = 2.0;
    if (owed < -2.0) owed = -2.0;
    frames++;
    steps += 1 + extra;
    const double secs = std::chrono::duration<double>(now - report).count();
    if (secs >= 5.0) {
#ifdef __PS4__
        char msg[160];
        snprintf(msg, sizeof(msg), "[catchup] race: %.1f drawn frames/s, %.1f steps/s (game speed %.0f%%), extra steps up to %d (whole steps)",
                 frames / secs, steps / secs, steps / secs * 100.0 / 60.0, g_catchup_max);
        if (ps4_boot_trace) ps4_boot_trace(msg);
#endif
        frames = steps = 0;
        report = now;
    }
    return extra;
}
}  // namespace

// Task profiler (recomp/patches.txt, 8180411C): with task_profile=1, every task the
// runner calls is timed by address; every 10 s the costliest go to the boot trace in ms per
// drawn frame (the runner serves the step's lists and the draw pass alike).
#include <unordered_map>
#include <vector>
#include <algorithm>
namespace {
bool g_task_profile = false;
uint32_t g_profile_frames = 0;
}
extern "C" void gcn_race_set_task_profile(bool on) { g_task_profile = on; }
extern "C" void gcn_race_frame_tick() { g_profile_frames++; }
static void site_report(uint32_t frames);
extern "C" void gcn_task_call(CPU* c, uint32_t target) {
    if (!g_task_profile) {
        call_indirect(c, target);
        return;
    }
    struct Cost { double ms = 0; uint32_t calls = 0; };
    static std::unordered_map<uint32_t, Cost> costs;
    static double phase_ms[4];   // the step's first list, its second, the draw pass, other
    // The runner's caller, from its frame: it saved LR at [sp+0x34].
    const uint32_t from = mem_r32(c->r[1] + 0x34);
    const int phase = from == 0x81837B1Cu ? 0 : from == 0x81837B3Cu ? 1 : from == 0x81837C7Cu ? 2 : 3;
    static std::chrono::steady_clock::time_point report;
    static uint32_t frames0;
    static int depth;
    const auto t0 = std::chrono::steady_clock::now();
    depth++;
    call_indirect(c, target);
    depth--;
    const auto t1 = std::chrono::steady_clock::now();
    Cost& k = costs[rels_canon(target)];
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    k.ms += ms;
    if (depth == 0) phase_ms[phase] += ms;
    k.calls++;
    if (depth) return;
    if (report.time_since_epoch().count() == 0) { report = t1 + std::chrono::seconds(10); frames0 = g_profile_frames; }
    if (t1 < report) return;
    report = t1 + std::chrono::seconds(10);
    const uint32_t frames = g_profile_frames - frames0 ? g_profile_frames - frames0 : 1;
    frames0 = g_profile_frames;
    std::vector<std::pair<double, uint32_t>> v;
    double total = 0;
    for (auto& kv : costs) { v.push_back({kv.second.ms, kv.first}); total += kv.second.ms; }
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
#ifdef __PS4__
    char line[200];
    snprintf(line, sizeof(line), "[tasks] %u frames: all tasks %.2f ms per frame -- step list A %.2f, step list B %.2f, draw %.2f, other %.2f",
             frames, total / frames, phase_ms[0] / frames, phase_ms[1] / frames, phase_ms[2] / frames, phase_ms[3] / frames);
    if (ps4_boot_trace) ps4_boot_trace(line);
    for (size_t i = 0; i < v.size() && i < 16; i++) {
        const Cost& k2 = costs[v[i].second];
        snprintf(line, sizeof(line), "[tasks]   %08X %.2f ms/frame (%u calls/frame)", v[i].second, v[i].first / frames, k2.calls / frames);
        if (ps4_boot_trace) ps4_boot_trace(line);
    }
#endif
    costs.clear();
    for (double& p : phase_ms) p = 0;
    site_report(frames);
}

// Call-site profiler (recomp/patches.txt, gcn_site_*): with task_profile=1, the listed calls
// inside the costliest tasks are timed per site; every 10 s their ms per drawn frame go to the
// boot trace, sorted, so the sub-step that holds a task's time can be named.
namespace {
struct SiteCost { double ms = 0; uint32_t calls = 0; };
std::unordered_map<uint32_t, SiteCost> g_sites;
std::vector<std::chrono::steady_clock::time_point> g_site_stack;
const char* site_name(uint32_t a) {
    static const std::unordered_map<uint32_t, const char*> names = {
        {0x8188514Cu, "pair check"},
        {0x81885168u, "pair: lookup A"},
        {0x81885180u, "pair: lookup B"},
        {0x8188519Cu, "pair: hit A"},
        {0x818851B4u, "pair: hit B"},
        {0x818851C0u, "pair: response"},
        {0x81885214u, "loop1: matrix"},
        {0x81885234u, "loop1: per machine"},
        {0x81885260u, "loop2: per machine"},
        {0x81885294u, "loop3: per machine"},
        {0x8188532Cu, "loop4: per machine"},
        {0x81885390u, "indirect A"},
        {0x81885470u, "indirect per machine"},
        {0x8182370Cu, "phys 1"},
        {0x81823740u, "phys 2"},
        {0x81823748u, "phys 3"},
        {0x81823794u, "phys 4"},
        {0x818237A0u, "phys 5"},
        {0x818237C8u, "phys 6 (x4)"},
        {0x81823828u, "phys 7"},
        {0x81823830u, "phys 8"},
        {0x81823838u, "phys 9 matrix"},
        {0x81823840u, "phys 10"},
        {0x81823848u, "phys 11"},
        {0x81823850u, "phys 12"},
        {0x81823884u, "phys 13"},
        {0x818238B0u, "phys 14"},
        {0x81823934u, "phys 15"},
        {0x81823988u, "phys 16"},
        {0x81883C5Cu, "machine: indirect"},
        {0x81883C64u, "machine: physics"},
        {0x81883C6Cu, "machine: after"},
        {0x81854824u, "draw node callback"},
        {0x8001E578u, "audio: AX frame (irq)"},
        {0x8004E814u, "audio: sound thread"},
        {0xA0000001u, "audio: host DSP mix"},
        {0xA0000002u, "audio: host voices"},
        {0x81828A58u, "p2: pre"},
        {0x81828AE4u, "p2: corner A (x4)"},
        {0x81828B6Cu, "p2: surface"},
        {0x81828BA8u, "p2: corner B (x4)"},
        {0x81828D7Cu, "p2: after"},
        {0x818266ECu, "l1: start"},
        {0x81826A98u, "l1: vec"},
        {0x81826D38u, "l1: corner (x4)"},
        {0x81826D5Cu, "l1: extra"},
        {0x8182AD24u, "track ray (p2 corner)"},
        {0x8182A95Cu, "track ray (l1 corner)"},
        {0x8182A720u, "track ray (l1 centre)"},
        {0x81815718u, "track ray: pre-pass"},
        {0x818172B8u, "pre: segment find A"},
        {0x81817308u, "pre: segment find B"},
        {0x818172D0u, "pre: segment pos"},
        {0x81817510u, "pre: vec"},
        {0x81817598u, "pre: 81818B40"},
    };
    auto it = names.find(a);
    return it != names.end() ? it->second : "shape test (target)";
}
}
extern "C" void gcn_site_begin(CPU*, uint32_t) {
    if (g_task_profile) g_site_stack.push_back(std::chrono::steady_clock::now());
}
extern "C" void gcn_site_end(CPU*, uint32_t site) {
    if (!g_task_profile || g_site_stack.empty()) return;
    const auto now = std::chrono::steady_clock::now();
    SiteCost& s = g_sites[site];
    s.ms += std::chrono::duration<double, std::milli>(now - g_site_stack.back()).count();
    s.calls++;
    g_site_stack.pop_back();
}
// Called with the task report.
static void site_report(uint32_t frames) {
    std::vector<std::pair<double, uint32_t>> v;
    for (auto& kv : g_sites) v.push_back({kv.second.ms, kv.first});
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
#ifdef __PS4__
    char line[200];
    for (size_t i = 0; i < v.size() && i < 30; i++) {
        const SiteCost& s = g_sites[v[i].second];
        snprintf(line, sizeof(line), "[sites]   %08X %-22s %.2f ms/frame (%.1f calls/frame)", v[i].second, site_name(v[i].second),
                 v[i].first / frames, (double)s.calls / frames);
        if (ps4_boot_trace) ps4_boot_trace(line);
    }
#endif
    g_sites.clear();
}
