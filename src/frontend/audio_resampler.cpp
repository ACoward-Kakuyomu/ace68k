// Adapted from ace88. Copyright (c) 2026 ace88 contributors. See third_party/ace88/LICENSE.
#include "audio_resampler.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <stdexcept>

namespace ace68k {
namespace {

constexpr int inputRate = X68000Audio::sampleRate;
constexpr float playbackGain = 0.5f / X68000AudioSample::fullScale;

} // namespace

AudioResampler::AudioResampler(int outputRate) : outputRate_(outputRate)
{
    if (outputRate_ <= 0) {
        throw std::invalid_argument("Invalid playback sample rate");
    }
    if (outputRate_ == inputRate) {
        return;
    }
    const double scale = std::min(1.0, double(outputRate_) / inputRate);
    const double cutoff = 0.9 * scale; // Relative to the input Nyquist frequency.
    radius_ = static_cast<std::size_t>(std::ceil(32 / scale));
    const auto taps = 2 * radius_ + 1;
    kernels_.resize(phaseCount * taps);
    for (unsigned phase = 0; phase < phaseCount; ++phase) {
        auto kernel = std::span(kernels_).subspan(phase * taps, taps);
        double sum = 0;
        for (std::size_t i = 0; i < taps; ++i) {
            const double distance = double(i) - double(radius_) - double(phase) / phaseCount;
            const double angle = std::numbers::pi * distance * cutoff;
            const double sinc = angle == 0 ? 1 : std::sin(angle) / angle;
            const double windowAngle = std::numbers::pi * distance / double(radius_);
            const double window = std::abs(distance) <= double(radius_) ?
                0.42 + 0.5 * std::cos(windowAngle) + 0.08 * std::cos(2 * windowAngle) : 0;
            kernel[i] = static_cast<float>(sinc * window);
            sum += kernel[i];
        }
        // Give every phase unity DC gain, including on constant input.
        for (auto& weight : kernel) {
            weight = static_cast<float>(weight / sum);
        }
    }
    reset();
}

void AudioResampler::convert(std::span<const X68000AudioSample> input, std::vector<X68000AudioSample>& output,
                             std::size_t frameLimit)
{
    const auto playbackSample = [](X68000AudioSample frame) {
        return X68000AudioSample{frame.left * playbackGain, frame.right * playbackGain};
    };
    if (outputRate_ == inputRate) {
        input = input.first(std::min(input.size(), frameLimit));
        output.resize(input.size());
        std::ranges::transform(input, output.begin(), playbackSample);
        return;
    }
    output.clear();
    const auto previousSize = pending_.size();
    pending_.resize(previousSize + input.size());
    std::ranges::transform(input, pending_.begin() + previousSize, playbackSample);
    const auto rate = static_cast<std::uint64_t>(outputRate_);
    const auto taps = 2 * radius_ + 1;
    auto center = static_cast<std::size_t>(position_ / rate);
    while (center + radius_ < pending_.size() && output.size() < frameLimit) {
        const auto phase = (position_ % rate) * phaseCount / rate;
        const auto* weights = kernels_.data() + phase * taps;
        const auto* frames = pending_.data() + center - radius_;
        float left = 0, right = 0;
        for (std::size_t i = 0; i < taps; ++i) {
            left += weights[i] * frames[i].left;
            right += weights[i] * frames[i].right;
        }
        output.push_back({left, right});
        position_ += inputRate;
        center = static_cast<std::size_t>(position_ / rate);
    }
    if (center + radius_ < pending_.size()) {
        // Advance past all discarded output positions, preserving the exact phase.
        const auto end = (pending_.size() - radius_) * rate;
        const auto remaining = 1 + (end - position_ - 1) / inputRate;
        position_ += remaining * inputRate;
        center = static_cast<std::size_t>(position_ / rate);
    }
    // Keep the overlap needed to filter the next chunk.
    const auto consumed = center - radius_;
    pending_.erase(pending_.begin(), pending_.begin() + consumed);
    position_ -= consumed * rate;
}

void AudioResampler::reset()
{
    pending_.assign(radius_, X68000AudioSample{});
    position_ = std::uint64_t(radius_) * outputRate_;
}

} // namespace ace68k
