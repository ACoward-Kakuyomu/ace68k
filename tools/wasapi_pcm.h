#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <ostream>

namespace ace68k {

class WasapiPcm {
public:
    static constexpr unsigned sampleRate = 44100;
    static constexpr unsigned frameBytes = 4;

    explicit WasapiPcm(std::ostream& output) : output_(output) {}

    std::uint64_t frames() const { return frames_; }

    std::uint64_t append(const char* data, unsigned count, std::optional<std::uint64_t> qpc100ns)
    {
        constexpr std::uint64_t ticksPerSecond = 10'000'000;
        std::uint64_t padding = 0;
        if (qpc100ns && (!lastTime_ || *qpc100ns > *lastTime_)) {
            if (lastTime_) {
                const auto elapsed = *qpc100ns - *lastTime_;
                const auto expected = (elapsed * sampleRate + ticksPerSecond / 2) / ticksPerSecond;
                const auto written = frames_ - lastPosition_;
                if (expected > written) {
                    padding = expected - written;
                    writeSilence(padding);
                    frames_ += padding;
                }
            }
            lastTime_ = qpc100ns;
            lastPosition_ = frames_;
        }
        if (data)
            output_.write(data, static_cast<std::streamsize>(count) * frameBytes);
        else
            writeSilence(count);
        frames_ += count;
        return padding;
    }

private:
    void writeSilence(std::uint64_t count)
    {
        constexpr std::array<char, 4096 * frameBytes> zeros{};
        while (count != 0) {
            const auto block = std::min<std::uint64_t>(count, zeros.size() / frameBytes);
            output_.write(zeros.data(), static_cast<std::streamsize>(block * frameBytes));
            count -= block;
        }
    }

    std::ostream& output_;
    std::uint64_t frames_{};
    std::optional<std::uint64_t> lastTime_;
    std::uint64_t lastPosition_{};
};

} // namespace ace68k
