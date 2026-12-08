// Adapted from ace88. Copyright (c) 2026 ace88 contributors. See third_party/ace88/LICENSE.
#pragma once

#include "machine/x68000_audio.h"

#include <limits>
#include <span>
#include <vector>

namespace ace68k {

class AudioResampler {
public:
    explicit AudioResampler(int outputRate);
    // Convert native mix units to attenuated, normalized playback samples without clamping.
    void convert(std::span<const X68000AudioSample> input, std::vector<X68000AudioSample>& output,
                 std::size_t frameLimit = std::numeric_limits<std::size_t>::max());
    void reset();
    int outputRate() const { return outputRate_; }

private:
    static constexpr unsigned phaseCount = 256;
    int outputRate_;
    std::size_t radius_ = 0;
    std::uint64_t position_ = 0; // In units of 1 / outputRate_ input frames.
    std::vector<float> kernels_;
    std::vector<X68000AudioSample> pending_;
};

} // namespace ace68k
