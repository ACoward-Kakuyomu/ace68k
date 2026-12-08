#include "machine/x68000_audio.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace ace68k {
namespace {

constexpr std::array<unsigned, 4> adpcmDividers{1024, 768, 512, 768};
// floor(16 * (11/10)^index), precalculated to keep the decoder integer-only.
constexpr std::array<int, 49> adpcmSteps{
    16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66,
    73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552,
};
constexpr std::array<int, 8> adpcmStepChanges{-1, -1, -1, -1, 2, 4, 6, 8};
constexpr int adpcmDcTimeConstantSamples = 512;
constexpr int adpcmDcScale = 4096;

// Sharp CZ-134 pp.85-86. A capacitor's series resistance in the trapezoidal equivalent circuit.
constexpr double bilinearRate = 2.0 * X68000Audio::sampleRate;
constexpr double couplingResistance = 1.0 / (bilinearRate * 0.47e-6); // C232, C231, C236
constexpr double panResistance = 1'500; // R237, R242
constexpr double adpcmMixerInput = 2'200; // R229, R230
constexpr double adpcmBranch = panResistance + adpcmMixerInput;
constexpr double activeConductance = 1.0 / (adpcmBranch + couplingResistance);
constexpr double mutedConductance = 1.0 / panResistance;
constexpr double commonConductance = 1.0 / couplingResistance;
constexpr double commonBiasConductance = 1.0 / 33'000; // R261
constexpr double fmMixerInput = 3'900; // R243, R245
constexpr double fmCouplingResistance = 1.0 / (bilinearRate * 4.7e-6); // C226, C230
constexpr double fmHighPassGain = fmMixerInput / (fmMixerInput + fmCouplingResistance);
constexpr double mixerCapResistance = 1.0 / (bilinearRate * 1'800e-12); // C228, C229
constexpr double mixerLowPassGain = mixerCapResistance / (4'700 + mixerCapResistance); // R246, R247
// YM3012 tracks for eight DAC clocks at half the OPM rate. The hold capacitor charges through R244.
constexpr double fmTrackSeconds = 16.0 / X68000Audio::clockHz;
const double fmTrackGain = 1.0 - std::exp(-fmTrackSeconds / (560 * 10e-9)); // R244, C239, C240

// ADPCM voltage follower network. Express its denominator in x = s * R and
// use x = (2 * Fs * R) * (1 - z^-1) / (1 + z^-1) to get the digital coefficients.
constexpr double adpcmLowPassScale = bilinearRate * 68'000; // R232, R233, R234
constexpr double c254 = 180e-12, c255 = 1'200e-12, c256 = 560e-12, c260 = 4.7e-6;
constexpr double feedbackTerm = c254 * (c255 + 2 * c256);
constexpr double cubicTerm = c254 * c255 * c256;
constexpr double d0 = 1.0 + (c254 + c256) / c260;
constexpr double d1 = (3 * c254 + c256 + feedbackTerm / c260) * adpcmLowPassScale;
constexpr double d2 = (2 * c254 * (c255 + c256) + cubicTerm / c260)
    * adpcmLowPassScale * adpcmLowPassScale;
constexpr double d3 = cubicTerm * adpcmLowPassScale * adpcmLowPassScale * adpcmLowPassScale;
constexpr double denominator = d0 + d1 + d2 + d3;
constexpr double zp1 = 3 * d0 + d1 - d2 - 3 * d3;
constexpr double zp2 = 3 * d0 - d1 - d2 + 3 * d3;
constexpr double zp3 = d0 - d1 + d2 - d3;

}

std::array<double, 2> X68000AudioFilter::process(std::array<double, 2> fm, double adpcm, std::uint8_t mute)
{
    auto output = coupleAdpcm(lowPassAdpcm(adpcm), mute);
    for (unsigned channel = 0; channel < output.size(); ++channel) {
        fmHold_[channel] += fmTrackGain * (fm[channel] - fmHold_[channel]);
        const double fmInput = fmHold_[channel] - fmCouplingCaps_[channel];
        const double fmAc = fmHighPassGain * fmInput;
        fmCouplingCaps_[channel] += 2 * (fmInput - fmAc);
        const double mixed = fmAc + output[channel];
        const double filtered = mixerCaps_[channel] + mixerLowPassGain * (mixed - mixerCaps_[channel]);
        mixerCaps_[channel] = 2 * filtered - mixerCaps_[channel];
        output[channel] = filtered;
    }
    return output;
}

double X68000AudioFilter::lowPassAdpcm(double input)
{
    const double output = (input + 3 * (adpcmInputs_[0] + adpcmInputs_[1]) + adpcmInputs_[2]
        - zp1 * adpcmLowPass_[0] - zp2 * adpcmLowPass_[1] - zp3 * adpcmLowPass_[2]) / denominator;
    adpcmInputs_ = {input, adpcmInputs_[0], adpcmInputs_[1]};
    adpcmLowPass_ = {output, adpcmLowPass_[0], adpcmLowPass_[1]};
    return output;
}

std::array<double, 2> X68000AudioFilter::coupleAdpcm(double input, std::uint8_t mute)
{
    const std::array muted{bool(mute & 2), bool(mute & 1)};
    // Solve the node after C232. A muted channel shunts its 1.5 kΩ branch to ground.
    const double source = input - adpcmCommonCap_;
    double current = source * commonConductance;
    double conductance = commonConductance + commonBiasConductance;
    for (unsigned channel = 0; channel < muted.size(); ++channel) {
        conductance += muted[channel] ? mutedConductance : activeConductance;
        if (!muted[channel]) {
            current += adpcmChannelCaps_[channel] * activeConductance;
        }
    }
    const double node = current / conductance;
    adpcmCommonCap_ += 2 * (source - node);
    std::array<double, 2> output{};
    for (unsigned channel = 0; channel < muted.size(); ++channel) {
        const double branchCurrent = muted[channel]
            ? -adpcmChannelCaps_[channel] / (adpcmMixerInput + couplingResistance)
            : (node - adpcmChannelCaps_[channel]) * activeConductance;
        adpcmChannelCaps_[channel] += 2 * couplingResistance * branchCurrent;
        output[channel] = adpcmBranch * branchCurrent; // Normalize the passband gain.
    }
    return output;
}

X68000Audio::X68000Audio()
{
    reset();
}

void X68000Audio::reset()
{
    // Start the chip clocks from reset while keeping the machine's PCM timeline continuous.
    opm_.emplace(static_cast<ymfm::ymfm_interface&>(*this));
    opm_->reset();
    busyUntil_ = now_;
    timers_.fill(noEvent);
    irq_ = false;
    ct_ = 0;
    ppi_ = 0xff;
    writeAdpcm(0, 1);
    adpcmOutput_ = 0;
    adpcmDc_ = 0;
    analogFilter_ = {};
}

std::uint8_t X68000Audio::readOpm(unsigned reg) const
{
    return opm_->read(reg);
}

void X68000Audio::writeOpm(unsigned reg, std::uint8_t data)
{
    opm_->write(reg, data);
}

void X68000Audio::ymfm_set_timer(std::uint32_t timer, std::int32_t clocks)
{
    timers_[timer] = clocks < 0 ? noEvent : now_ + static_cast<Time>(clocks) * nsPerOpmClock;
}

void X68000Audio::ymfm_set_busy_end(std::uint32_t clocks)
{
    busyUntil_ = now_ + static_cast<Time>(clocks) * nsPerOpmClock;
}

void X68000Audio::ymfm_external_write(ymfm::access_class type, std::uint32_t, std::uint8_t data)
{
    if (type == ymfm::ACCESS_IO) {
        const auto previousPeriod = nibblePeriod();
        ct_ = data;
        const auto period = nibblePeriod();
        if (playing_ && period != previousPeriod) {
            nextNibble_ = now_ + period;
        }
    }
}

unsigned X68000Audio::nibblePeriod() const
{
    const unsigned clockNs = (ct_ & 2) ? 250 : 125;
    return adpcmDividers[(ppi_ >> 2) & 3] * clockNs;
}

void X68000Audio::setPpi(std::uint8_t pins)
{
    const auto previousPeriod = nibblePeriod();
    ppi_ = pins;
    const auto period = nibblePeriod();
    if (playing_ && period != previousPeriod) {
        nextNibble_ = now_ + period;
    }
}

std::uint8_t X68000Audio::readAdpcm(unsigned reg) const
{
    return reg ? 0xff : (playing_ ? 0xc0 : 0x40);
}

void X68000Audio::writeAdpcm(unsigned reg, std::uint8_t data)
{
    if (reg) {
        if (playing_) {
            adpcmByte_ = data;
        }
    } else if (data & 1) {
        playing_ = false;
        nextNibble_ = noEvent;
        adpcmByte_.reset();
        // MPU STOP leaves DAOUT at its last level.
    } else if ((data & 2) && !playing_) {
        playing_ = true;
        highNibble_ = false;
        prediction_ = -2;
        stepIndex_ = 0;
        nextNibble_ = now_ + nibblePeriod();
    }
}

void X68000Audio::decodeNibble()
{
    if (!adpcmByte_) {
        return; // Hold decoder and DAC state until the next byte arrives.
    }
    const unsigned nibble = (*adpcmByte_ >> (highNibble_ ? 4 : 0)) & 15;
    const int step = adpcmSteps[stepIndex_];
    const int delta = step / 8 + ((nibble & 1) ? step / 4 : 0)
        + ((nibble & 2) ? step / 2 : 0) + ((nibble & 4) ? step : 0);
    prediction_ = std::clamp(prediction_ + ((nibble & 8) ? -delta : delta), -2048, 2047);
    stepIndex_ = std::clamp(stepIndex_ + adpcmStepChanges[nibble & 7], 0, 48);
    adpcmOutput_ = prediction_ * 16;
    if (highNibble_) {
        adpcmByte_.reset();
    }
    highNibble_ = !highNibble_;
}

std::optional<std::uint32_t> X68000Audio::nextEvent() const
{
    const auto next = std::min(std::min(timers_[0], timers_[1]), nextNibble_);
    return next == noEvent ? std::nullopt : std::optional{static_cast<std::uint32_t>(next - now_)};
}

void X68000Audio::advance(std::uint32_t ns)
{
    const auto end = now_ + ns;
    while (true) {
        const auto event = std::min(std::min(timers_[0], timers_[1]), std::min(nextNibble_, nextSample_));
        if (event > end) {
            break;
        }
        now_ = event;
        for (unsigned timer = 0; timer < timers_.size(); ++timer) {
            if (timers_[timer] == now_) {
                m_engine->engine_timer_expired(timer);
            }
        }
        if (nextNibble_ == now_) {
            decodeNibble();
            nextNibble_ += nibblePeriod();
        }
        if (nextSample_ == now_) {
            ymfm::ym2151::output_data out;
            opm_->generate(&out);
            // Approximate AC coupling before panning and mixing with the FM channels.
            const int dc = (adpcmDc_ + (adpcmDc_ >= 0 ? adpcmDcScale / 2 : -adpcmDcScale / 2)) / adpcmDcScale;
            const int adpcm = adpcmOutput_ - dc;
            adpcmDc_ += (adpcmOutput_ * adpcmDcScale - adpcmDc_) / adpcmDcTimeConstantSamples;
            std::array<double, 2> analog{};
            if (capture_ || audioFiltering_) {
                analog = analogFilter_.process(
                    {static_cast<double>(out.data[0]), static_cast<double>(out.data[1])}, adpcmOutput_, ppi_);
            }
            if (capture_) {
                if (audioFiltering_) {
                    samples_.push_back({
                        static_cast<float>(analog[0]), static_cast<float>(analog[1]),
                    });
                } else {
                    const auto mix = [this, adpcm](int fm, std::uint8_t mute) {
                        return static_cast<float>(fm) + ((ppi_ & mute) ? 0.0f : static_cast<float>(adpcm));
                    };
                    samples_.push_back({mix(out.data[0], 2), mix(out.data[1], 1)});
                }
            }
            nextSample_ += samplePeriod;
        }
    }
    now_ = end;
}

std::vector<X68000AudioSample> X68000Audio::takeSamples()
{
    return std::exchange(samples_, {});
}

}
