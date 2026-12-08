#pragma once

#include <ymfm_opm.h>

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

namespace ace68k {

struct X68000AudioSample {
    static constexpr float fullScale = 32768.0f;
    float left{};
    float right{};
    bool operator==(const X68000AudioSample&) const = default;
};

class X68000AudioFilter {
public:
    std::array<double, 2> process(std::array<double, 2> fm, double adpcm, std::uint8_t mute);

private:
    double lowPassAdpcm(double input);
    std::array<double, 2> coupleAdpcm(double input, std::uint8_t mute);

    std::array<double, 3> adpcmInputs_{};
    std::array<double, 3> adpcmLowPass_{};
    double adpcmCommonCap_{};
    std::array<double, 2> adpcmChannelCaps_{};
    std::array<double, 2> fmHold_{};
    std::array<double, 2> fmCouplingCaps_{};
    std::array<double, 2> mixerCaps_{};
};

class X68000Audio final : private ymfm::ymfm_interface {
public:
    static constexpr unsigned clockHz = 4'000'000;
    static constexpr unsigned sampleRate = clockHz / 64;

    X68000Audio();
    X68000Audio(const X68000Audio&) = delete;
    X68000Audio& operator=(const X68000Audio&) = delete;
    void reset();
    std::uint8_t readOpm(unsigned reg) const;
    void writeOpm(unsigned reg, std::uint8_t data);
    bool opmIrq() const { return irq_; }
    bool forceFloppyReady() const { return (ct_ & 1) != 0; }
    std::uint8_t readAdpcm(unsigned reg) const;
    void writeAdpcm(unsigned reg, std::uint8_t data);
    void setPpi(std::uint8_t pins);
    bool dmaRequest() const { return playing_ && !adpcmByte_; }
    void advance(std::uint32_t ns);
    std::optional<std::uint32_t> nextEvent() const;
    void capture(bool enabled) { capture_ = enabled; }
    void setAudioFiltering(bool enabled) { audioFiltering_ = enabled; }
    std::vector<X68000AudioSample> takeSamples();

private:
    using Time = std::uint64_t;
    static constexpr Time noEvent = std::numeric_limits<Time>::max();
    static constexpr unsigned nsPerOpmClock = 1'000'000'000 / clockHz;
    static constexpr unsigned samplePeriod = 1'000'000'000 / sampleRate;

    void ymfm_set_timer(std::uint32_t timer, std::int32_t clocks) override;
    void ymfm_set_busy_end(std::uint32_t clocks) override;
    bool ymfm_is_busy() override { return now_ < busyUntil_; }
    void ymfm_update_irq(bool asserted) override { irq_ = asserted; }
    void ymfm_external_write(ymfm::access_class type, std::uint32_t address, std::uint8_t data) override;
    unsigned nibblePeriod() const;
    void decodeNibble();

    mutable std::optional<ymfm::ym2151> opm_; // ymfm's status read is observationally const.
    Time now_{};
    Time busyUntil_{};
    std::array<Time, 2> timers_{noEvent, noEvent};
    Time nextSample_{samplePeriod};
    Time nextNibble_{noEvent};
    std::optional<std::uint8_t> adpcmByte_;
    int prediction_{};
    int stepIndex_{};
    int adpcmOutput_{};
    int adpcmDc_{};
    X68000AudioFilter analogFilter_;
    std::uint8_t ct_{};
    std::uint8_t ppi_{0xff};
    bool irq_{};
    bool playing_{};
    bool highNibble_{};
    bool capture_{};
    bool audioFiltering_{};
    std::vector<X68000AudioSample> samples_;
};

}
