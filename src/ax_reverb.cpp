// Native reverb: the game's AX reverb effect, one output channel over one 160-sample block
// (fn_80023D00, named AXFXReverbChannel in recomp/names.txt; called ~3 times per AX frame
// from the audio interrupt).
//
// The effect is a pre-delay, three comb filters summed, three all-pass filters with a
// one-pole low-pass between the second and third, and a dry/wet mix written back over the
// int32 sample block. Its state is a struct in guest RAM (S, register r4) and the channel
// index k (r5):
//   S+60k          three all-pass delay lines, 20 bytes each: write index, read index,
//                  length (all byte offsets), buffer, last sample read (float)
//   S+180+60k      three comb delay lines, laid out the same way
//   S+12k+364      the three comb feedback gains; S+360 the all-pass gain
//   S+4k+400       the low-pass state; S+412 the mix, S+416 the low-pass coefficient
//   S+420          pre-delay length in samples; S+4k+428 its buffer, S+4k+440 its pointer
// The pre-delay reads its pointer from S+4k+440 every sample but stores the advanced
// pointer at buffer+440 (the original does this); that is kept exactly, one sample at a time.
//
// The arithmetic is the recompiled code's, operation for operation (single-precision
// results, the products and multiply-adds formed in double as the recompiler's fma macro
// does on PS4), with the loads and stores in the same order, so the output is bit-identical.
// What is gone is the recompiler's cost per access: every load and store of the original
// checks which memory region its address is in, and the loop polls the interrupt clock each
// sample. Here every address is checked once before the block (all in main RAM, none of the
// delay lines overlapping the state struct), and anything unexpected runs the original.
// Tuning: native_reverb = 0 runs the original always.

#include "recomp.h"
#include <cstring>
#include <atomic>

extern "C" void orig_AXFXReverbChannel(CPU* c);

std::atomic<bool> g_native_reverb{true};
void ax_reverb_set_native(bool on) { g_native_reverb.store(on, std::memory_order_relaxed); }

namespace {

constexpr uint32_t RAM_LO = 0x80000000u, RAM_HI = 0x81800000u;

inline bool in_ram(uint32_t a, uint32_t len) {
    return a >= RAM_LO && a <= RAM_HI && len <= RAM_HI - a;
}
inline bool overlaps(uint32_t a, uint32_t alen, uint32_t b, uint32_t blen) {
    return a < b + blen && b < a + alen;
}
inline uint8_t* P(uint32_t a) { return GCN_FAST_PTR(a); }
inline uint32_t rd32(uint32_t a) { uint32_t v; memcpy(&v, P(a), 4); return GCN_BSWAP32(v); }
inline void wr32(uint32_t a, uint32_t v) { v = GCN_BSWAP32(v); memcpy(P(a), &v, 4); }
inline double rdf(uint32_t a) { uint32_t v = rd32(a); float f; memcpy(&f, &v, 4); return (double)f; }
inline void wrf(uint32_t a, double d) { float f = (float)d; uint32_t v; memcpy(&v, &f, 4); wr32(a, v); }
inline double rdd(uint32_t a) {
    uint64_t v; memcpy(&v, P(a), 8); v = GCN_BSWAP64(v); double d; memcpy(&d, &v, 8); return d;
}
inline double fl(double d) { return (double)(float)d; }

struct Line {          // one delay line: indices and length in bytes
    uint32_t addr;     // its 20-byte record
    uint32_t w, r, len, buf;
    double last;
    bool load(uint32_t at) {
        addr = at;
        w = rd32(at); r = rd32(at + 4); len = rd32(at + 8); buf = rd32(at + 12); last = rdf(at + 16);
        return (int32_t)len > 0 && !(len & 3) && !(w & 3) && !(r & 3) &&
               (int32_t)w >= 0 && (int32_t)r >= 0 && w < len && r < len && in_ram(buf, len);
    }
    void store() const {
        wr32(addr, w); wr32(addr + 4, r); wrf(addr + 16, last);
    }
};

inline void step(uint32_t& i, uint32_t len) { i += 4; if (i == len) i = 0; }

} // namespace

extern "C" void hle_AXFXReverbChannel(CPU* c) {
    const uint32_t buf = c->r[3], S = c->r[4], k = c->r[5];
    if (!g_native_reverb.load(std::memory_order_relaxed) || k > 2 ||
        !in_ram(S, 448) || !in_ram(buf, 160 * 4) || !in_ram(0x801A6FA8u, 0x14)) {
        orig_AXFXReverbChannel(c);
        return;
    }
    Line ap[3], cb[3];
    const uint32_t B = S + 60 * k, A = S + 180 + 60 * k;
    bool ok = true;
    for (int i = 0; i < 3; i++) {
        ok = ok && ap[i].load(B + 20 * i) && cb[i].load(A + 20 * i);
    }
    const uint32_t npre = rd32(S + 420);
    const uint32_t pre = S + 4 * k;
    uint32_t pbase = 0, pptr = 0;
    if (ok && npre != 0) {
        pbase = rd32(pre + 428);
        pptr = rd32(pre + 440);
        // The pointer is re-read each sample from S+4k+440, which nothing in the block
        // writes (checked here), so every sample reads and writes the slot at pptr, and
        // stores the advanced pointer at pbase+440.
        ok = in_ram(pptr, 4) && in_ram(pbase + 440, 4) &&
             !overlaps(pptr, 4, S, 448) && !overlaps(pbase + 440, 4, S, 448) &&
             !overlaps(pptr, 4, buf, 160 * 4) && !overlaps(pbase + 440, 4, buf, 160 * 4);
    }
    for (int i = 0; ok && i < 3; i++) {
        // nothing the block stores may land in the state struct (its fields are read once)
        // or in the sample block (the original reads each sample a little earlier than here)
        ok = !overlaps(ap[i].buf, ap[i].len, S, 448) && !overlaps(cb[i].buf, cb[i].len, S, 448) &&
             !overlaps(ap[i].buf, ap[i].len, buf, 160 * 4) && !overlaps(cb[i].buf, cb[i].len, buf, 160 * 4);
    }
    ok = ok && !overlaps(buf, 160 * 4, S, 448);
    if (!ok) {
        orig_AXFXReverbChannel(c);
        return;
    }

    const double K6 = rdf(0x801A6FB4u), K9 = rdf(0x801A6FB8u), MAGIC = rdd(0x801A6FA8u);
    const double g = rdf(S + 360), damp = rdf(S + 416), mix = rdf(S + 412);
    const double wet = fl(mix * K9), dry = fl(K9 - wet);
    const double cg0 = rdf(S + 12 * k + 364), cg1 = rdf(S + 12 * k + 368), cg2 = rdf(S + 12 * k + 372);
    const double lp0 = rdf(S + 4 * k + 400);
    double lp = lp0;
    const double cb0_first = cb[0].last;   // the original leaves ps1 of f16 at this

    auto to_float = [&](uint32_t s) {
        const uint64_t bits = (uint64_t)0x43300000u << 32 | (uint32_t)(s ^ 0x80000000u);
        double d; memcpy(&d, &bits, 8);
        return fl(d - MAGIC);
    };

    double out = 0;
    for (uint32_t n = 0; n < 160; n++) {
        const double x = to_float(rd32(buf + 4 * n));
        // pre-delay
        double in = x;
        if (npre != 0) {
            const uint32_t base = rd32(pre + 428);
            uint32_t p = rd32(pre + 440);
            const uint32_t end = (npre - 1) * 4 + base;
            p += 4;
            in = rdf(p - 4);
            wrf(p - 4, x);
            if (p == end) p = base;
            wr32(base + 440, p);
        }
        // combs, in the original's order of stores and loads
        const double y0 = fl(cg0 * cb[0].last + in);
        const double y1 = fl(cg1 * cb[1].last + in);
        wrf(cb[0].buf + cb[0].w, y0); step(cb[0].w, cb[0].len);
        wrf(cb[1].buf + cb[1].w, y1); step(cb[1].w, cb[1].len);
        const double t0 = rdf(cb[0].buf + cb[0].r); step(cb[0].r, cb[0].len);
        const double t1 = rdf(cb[1].buf + cb[1].r); step(cb[1].r, cb[1].len);
        cb[0].last = t0; cb[1].last = t1;
        double sum = fl(t0 + t1);
        const double y2 = fl(cg2 * cb[2].last + in);
        wrf(cb[2].buf + cb[2].w, y2); step(cb[2].w, cb[2].len);
        const double t2 = rdf(cb[2].buf + cb[2].r); step(cb[2].r, cb[2].len);
        cb[2].last = t2;
        sum = fl(sum + t2);
        // all-pass 0 and 1
        double v = fl(g * ap[0].last + sum);
        wrf(ap[0].buf + ap[0].w, v); step(ap[0].w, ap[0].len);
        double a = fl(-(g * v - ap[0].last));
        ap[0].last = rdf(ap[0].buf + ap[0].r); step(ap[0].r, ap[0].len);
        v = fl(g * ap[1].last + a);
        wrf(ap[1].buf + ap[1].w, v); step(ap[1].w, ap[1].len);
        a = fl(-(g * v - ap[1].last));
        ap[1].last = rdf(ap[1].buf + ap[1].r); step(ap[1].r, ap[1].len);
        // low-pass
        a = fl(a * K6);
        a = fl(damp * lp + a);
        lp = a;
        // all-pass 2
        v = fl(g * ap[2].last + a);
        wrf(ap[2].buf + ap[2].w, v);
        a = fl(-(g * v - ap[2].last));
        ap[2].last = rdf(ap[2].buf + ap[2].r);
        step(ap[2].w, ap[2].len); step(ap[2].r, ap[2].len);
        // mix and write back
        out = fl(wet * a + fl(dry * x));
        wr32(buf + 4 * n, (uint32_t)FCTIWZ(out));
    }

    for (int i = 0; i < 3; i++) { cb[i].store(); ap[i].store(); }
    wrf(S + 4 * k + 400, lp);

    // What the original leaves behind besides memory: the interrupt clock advanced once per
    // loop back-edge (158), CTR spent, r3 on the last sample, and ps1 of the saved float registers
    // (restored with lfd, which leaves ps1 as the loop last set it).
    g_vcount = g_vcount + 158;
    c->ctr = 0;
    c->r[3] = buf + 4 * 159;
    c->ps1[14] = out; c->ps1[15] = damp; c->ps1[16] = cb0_first;
    c->ps1[17] = cb[1].last; c->ps1[18] = cb[2].last;
    c->ps1[19] = ap[0].last; c->ps1[20] = ap[1].last; c->ps1[21] = ap[2].last;
    c->ps1[22] = cg0; c->ps1[23] = cg1; c->ps1[24] = cg2; c->ps1[25] = lp0;
}
