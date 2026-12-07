// Fuzz harness: acts as a LADSPA host for the plugin's exported ladspa_descriptor()
// (src/ladspa_plugin/RnNoiseLadspaPlugin.cpp): instantiate -> connect_port -> activate ->
// run() over a stream of host blocks of fuzzer-chosen sizes (including 0 and < 480 frames),
// control-port values and audio samples -> deactivate -> cleanup.
//
// Input layout:
//   byte 0           descriptor index (mono = 0, stereo = 1, ... modulo the plugin count)
//   then per block:  u16 block size (mod 2049), 1 flag byte, and if flag&1 one u16 per input
//                    control port (mapped into that port's declared range), then
//                    block size * audio-input-channels samples (int16 LE scaled to [-1, 1)).
//
// Samples are always finite: a NaN sample reaches a float->int conversion in the vendored
// rnnoise (vec_avx.h) that UBSan halts on for every input, which would hide everything else.
//
// Ports are enumerated generically from PortCount/PortDescriptors/PortRangeHints, so the
// harness does not depend on the plugin's port order. Every audio buffer is an exactly-sized
// heap allocation per run() so ASan sees any over-read/over-write.
//
// Control values stay inside the bounds each port declares in its LADSPA_PortRangeHint
// (ladspa.h: "the host should respect these hints"); out-of-range control values are NOT
// generated (the plugin converts the float VAD threshold/grace ports to uint32 directly).
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "ladspa.h"

extern "C" const LADSPA_Descriptor *ladspa_descriptor(unsigned long index);

namespace {

struct Reader {
    const uint8_t *p;
    size_t n;
    bool u8(uint8_t &v) {
        if (n < 1) return false;
        v = *p++; n--; return true;
    }
    bool u16(uint16_t &v) {
        if (n < 2) return false;
        v = static_cast<uint16_t>(p[0] | (p[1] << 8));
        p += 2; n -= 2; return true;
    }
};

float control_value(const LADSPA_PortRangeHint &hint, uint16_t raw) {
    float lo = LADSPA_IS_HINT_BOUNDED_BELOW(hint.HintDescriptor) ? hint.LowerBound : 0.f;
    float hi = LADSPA_IS_HINT_BOUNDED_ABOVE(hint.HintDescriptor) ? hint.UpperBound : lo;
    float v = lo + (hi - lo) * (static_cast<float>(raw) / 65535.f);
    if (LADSPA_IS_HINT_INTEGER(hint.HintDescriptor)) {
        v = static_cast<float>(static_cast<long>(v));
    }
    return v;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    Reader r{data, size};
    uint8_t idx;
    if (!r.u8(idx)) return 0;

    unsigned long count = 0;
    while (ladspa_descriptor(count) != nullptr) count++;
    if (count == 0) return 0;
    const LADSPA_Descriptor *d = ladspa_descriptor(idx % count);

    const unsigned long ports = d->PortCount;
    std::vector<float> controls(ports, 0.f);
    std::vector<unsigned long> audio_in, audio_out, control_in;
    for (unsigned long i = 0; i < ports; i++) {
        const LADSPA_PortDescriptor pd = d->PortDescriptors[i];
        if (LADSPA_IS_PORT_AUDIO(pd)) {
            (LADSPA_IS_PORT_INPUT(pd) ? audio_in : audio_out).push_back(i);
        } else if (LADSPA_IS_PORT_INPUT(pd)) {
            control_in.push_back(i);
        }
    }

    LADSPA_Handle h = d->instantiate(d, 48000);
    if (h == nullptr) return 0;

    // Initial control values: the low end of each declared range.
    for (unsigned long i : control_in) controls[i] = control_value(d->PortRangeHints[i], 0);
    // Connect every port before activate() (LADSPA requires it).
    std::vector<float> placeholder(ports, 0.f);
    for (unsigned long i = 0; i < ports; i++) {
        if (LADSPA_IS_PORT_AUDIO(d->PortDescriptors[i])) {
            d->connect_port(h, i, &placeholder[i]);
        } else {
            d->connect_port(h, i, &controls[i]);
        }
    }
    if (d->activate) d->activate(h);

    for (int blocks = 0; blocks < 256; blocks++) {
        uint16_t frames_raw;
        uint8_t flags;
        if (!r.u16(frames_raw) || !r.u8(flags)) break;
        const size_t frames = frames_raw % 2049;

        if (flags & 1) {
            for (unsigned long i : control_in) {
                uint16_t raw;
                if (!r.u16(raw)) break;
                controls[i] = control_value(d->PortRangeHints[i], raw);
            }
        }

        std::vector<float *> bufs;
        for (unsigned long i : audio_in) {
            float *b = static_cast<float *>(std::malloc(frames * sizeof(float)));
            for (size_t s = 0; s < frames; s++) {
                uint16_t raw = 0;
                r.u16(raw);
                b[s] = static_cast<int16_t>(raw) / 32768.f;
            }
            d->connect_port(h, i, b);
            bufs.push_back(b);
        }
        for (unsigned long i : audio_out) {
            float *b = static_cast<float *>(std::malloc(frames * sizeof(float)));
            d->connect_port(h, i, b);
            bufs.push_back(b);
        }

        d->run(h, frames);

        for (float *b : bufs) std::free(b);
        for (unsigned long i : audio_in) d->connect_port(h, i, &placeholder[i]);
        for (unsigned long i : audio_out) d->connect_port(h, i, &placeholder[i]);
    }

    if (d->deactivate) d->deactivate(h);
    d->cleanup(h);
    return 0;
}
