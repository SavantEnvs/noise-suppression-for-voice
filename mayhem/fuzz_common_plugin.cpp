// Fuzz harness: the exported RnNoiseCommonPlugin C++ API (src/common/include/common/RnNoiseCommonPlugin.h)
// that every plugin format (LADSPA, and the JUCE VST/VST3/LV2/AU wrapper) drives. Unlike the
// LADSPA wrapper, this path has no clamps on the grace/retroactive parameters, so it covers
// 1..4 channels, retroactive grace values above the 99-block maximum and changing between calls,
// reset() mid-stream, and in == out buffer aliasing (documented as allowed in process()).
//
// Input layout:
//   byte 0         channel count (1 + b % 4)
//   then ops:      1 op byte; op % 8:
//                    0..5  process(): u16 frames (mod 4097), u8 vadThreshold (/255), u16 vad grace
//                          blocks, u8 retroactive grace blocks, u8 dryMix (/255, 0 and 1 exact),
//                          u8 flags (bit0: in == out aliasing), then
//                          frames * channels samples (int16 LE scaled to [-1, 1))
//                    6     reset()
//                    7     resetStats() / getStats()
//
// process() asserts vadThreshold and dryMix in [0, 1] (its documented precondition), so both
// are generated in range. Samples are always finite: a NaN sample reaches a float->int conversion
// in the vendored rnnoise (vec_avx.h) that UBSan halts on for every input.
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "common/RnNoiseCommonPlugin.h"

namespace {

struct Reader {
    const uint8_t *p;
    size_t n;
    uint8_t u8() {
        if (n < 1) return 0;
        n--; return *p++;
    }
    uint16_t u16() {
        if (n < 2) { n = 0; return 0; }
        uint16_t v = static_cast<uint16_t>(p[0] | (p[1] << 8));
        p += 2; n -= 2; return v;
    }
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1) return 0;
    Reader r{data, size};
    const uint32_t channels = 1 + r.u8() % 4;

    RnNoiseCommonPlugin plugin(channels);
    plugin.init();

    volatile uint32_t sink = 0;
    for (int ops = 0; ops < 256 && r.n > 0; ops++) {
        const uint8_t op = r.u8() % 8;
        if (op == 6) {
            plugin.reset();
            continue;
        }
        if (op == 7) {
            RnNoiseStats st = plugin.getStats();
            sink = sink + st.vadGraceBlocks + st.retroactiveVADGraceBlocks + st.blocksWaitingForOutput;
            plugin.resetStats();
            continue;
        }

        const size_t frames = r.u16() % 4097;
        const float vadThreshold = r.u8() / 255.f;
        const uint32_t vadGrace = r.u16();
        const uint32_t retro = r.u8();
        const float dryMix = r.u8() / 255.f;
        const uint8_t flags = r.u8();
        const bool alias = flags & 1;

        std::vector<float *> in(channels), out(channels);
        for (uint32_t c = 0; c < channels; c++) {
            in[c] = static_cast<float *>(std::malloc(frames * sizeof(float)));
            for (size_t s = 0; s < frames; s++) {
                in[c][s] = static_cast<int16_t>(r.u16()) / 32768.f;
            }
            out[c] = alias ? in[c] : static_cast<float *>(std::malloc(frames * sizeof(float)));
        }

        plugin.process(in.data(), out.data(), frames, vadThreshold, vadGrace, retro, dryMix);

        for (uint32_t c = 0; c < channels; c++) {
            if (frames > 0) sink = sink + static_cast<uint32_t>(out[c][frames - 1] != 0.f);
            if (!alias) std::free(out[c]);
            std::free(in[c]);
        }
    }

    plugin.deinit();
    return 0;
}
