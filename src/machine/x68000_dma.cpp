#include "machine/x68000_dma.h"

#include <algorithm>

namespace ace68k {
namespace {

constexpr unsigned csr = 0, cer = 1, dcr = 4, ocr = 5, scr = 6, ccr = 7;
constexpr unsigned mtc = 0x0a, mar = 0x0c, dar = 0x14, btc = 0x1a, bar = 0x1c;
constexpr unsigned niv = 0x25, eiv = 0x27, mfc = 0x29, cpr = 0x2d, dfc = 0x31, bfc = 0x39;
constexpr unsigned completeBit = 0x80, blockCompleteBit = 0x40, errorBit = 0x10, activeBit = 0x08;
constexpr unsigned startBit = 0x80, continueBit = 0x40;
constexpr unsigned interruptEnable = 8;
constexpr unsigned chainMask = 0x0c, arrayChain = 8, linkedChain = 12;
constexpr unsigned configurationError = 1, timingError = 2;
constexpr unsigned baseAddressError = 7, memoryBusError = 9, deviceBusError = 10;
constexpr unsigned baseBusError = 11, memoryCountError = 13, baseCountError = 15, softwareAbort = 17;

FunctionCode dataFunction(std::uint8_t fc)
{
    return fc & 4 ? FunctionCode::supervisorData : FunctionCode::userData;
}

}

std::uint16_t X68000Dma::Channel::word(unsigned reg) const
{
    return static_cast<std::uint16_t>((regs[reg] << 8) | regs[reg + 1]);
}

std::uint32_t X68000Dma::Channel::address(unsigned reg) const
{
    return (std::uint32_t{word(reg)} << 16) | word(reg + 2);
}

void X68000Dma::Channel::setWord(unsigned reg, std::uint16_t value)
{
    regs[reg] = static_cast<std::uint8_t>(value >> 8);
    regs[reg + 1] = static_cast<std::uint8_t>(value);
}

void X68000Dma::Channel::setAddress(unsigned reg, std::uint32_t value)
{
    setWord(reg, static_cast<std::uint16_t>(value >> 16));
    setWord(reg + 2, static_cast<std::uint16_t>(value));
}

void X68000Dma::Channel::complete(std::uint8_t error)
{
    active = false;
    loadDescriptor = false;
    regs[ccr] &= ~continueBit;
    regs[csr] = (regs[csr] & blockCompleteBit) | (error ? errorBit : completeBit);
    regs[cer] = error;
    pending = (regs[ccr] & interruptEnable) != 0;
}

void X68000Dma::Channel::load(CpuBus& bus)
{
    const auto chain = regs[ocr] & chainMask;
    const auto base = address(bar);
    if (base & 1) {
        complete(baseAddressError);
        return;
    }
    if (chain == arrayChain && !word(btc)) {
        complete(baseCountError);
        return;
    }
    const auto fc = dataFunction(regs[bfc]);
    std::array<std::uint16_t, 5> descriptor{};
    const unsigned words = chain == arrayChain ? 3 : 5;
    for (unsigned i = 0; i < words; ++i) {
        const auto wordValue = bus.read(base + i * 2, AccessWidth::word, fc);
        if (!wordValue) {
            complete(baseBusError);
            return;
        }
        descriptor[i] = *wordValue;
    }
    setWord(mar, descriptor[0]);
    setWord(mar + 2, descriptor[1]);
    setWord(mtc, descriptor[2]);
    if (!word(mtc)) {
        complete(memoryCountError);
        return;
    }
    if (chain == arrayChain) {
        setAddress(bar, base + 6);
        setWord(btc, word(btc) - 1);
    } else {
        setWord(bar, descriptor[3]);
        setWord(bar + 2, descriptor[4]);
    }
    loadDescriptor = false;
}

std::uint8_t X68000Dma::read(unsigned offset) const
{
    const auto& channel = channels_[offset / 64];
    const auto reg = offset & 63;
    return static_cast<std::uint8_t>(channel.regs[reg] | ((reg == csr && channel.active) ? activeBit : 0));
}

void X68000Dma::write(unsigned offset, std::uint8_t value)
{
    const auto index = offset / 64;
    auto& channel = channels_[index];
    auto& regs = channel.regs;
    const auto reg = offset & 63;
    if (reg == csr) {
        regs[csr] &= ~(value & 0xf6);
        if (!(regs[csr] & (completeBit | blockCompleteBit | errorBit))) {
            channel.pending = false;
        }
    } else if (reg == ccr) {
        regs[ccr] = (regs[ccr] & continueBit) | (value & 0x28);
        const bool start = (value & startBit) != 0;
        const auto chain = regs[ocr] & chainMask;
        if ((value & 0x10) && (channel.active || start)) {
            channel.complete(softwareAbort);
            return;
        }
        if (value & continueBit) {
            if (index != adpcmChannel || chain) {
                channel.complete(configurationError);
                return;
            }
            if ((!channel.active && !start) || (regs[csr] & blockCompleteBit)) {
                channel.complete(timingError);
                return;
            }
            regs[ccr] |= continueBit;
        }
        if (start) {
            const auto size = regs[ocr] & 0x30;
            const auto request = regs[ocr] & 3;
            if (channel.active) {
                channel.complete(timingError);
            } else if ((index != floppyChannel && index != adpcmChannel && index != hardDiskChannel)
                || (index == adpcmChannel && (regs[ocr] & 0x80))
                || (regs[dcr] & 0x38) || (request != 2 && (index != hardDiskChannel || request == 3))
                || chain == 4 || (size != 0 && size != 0x30)
                || ((regs[scr] & 0x0c) == 0x0c) || (regs[scr] & 3) == 3) {
                channel.complete(configurationError);
            } else if (!chain && !channel.word(mtc)) {
                channel.complete(memoryCountError);
            } else {
                regs[csr] = regs[cer] = 0;
                channel.pending = false;
                channel.active = true;
                channel.loadDescriptor = chain != 0;
            }
        }
    } else if (channel.active && ((reg >= dcr && reg <= scr) || (reg >= mtc && reg < mar + 4)
        || (reg >= dar && reg < dar + 4) || reg == mfc || reg == dfc)) {
        channel.complete(timingError);
    } else if (reg != cer) {
        regs[reg] = value;
    }
}

bool X68000Dma::acceptsRequest(unsigned index) const
{
    const auto& channel = channels_[index];
    return channel.active && !(channel.regs[ccr] & 0x20);
}

bool X68000Dma::service(CpuBus& bus, unsigned index, bool drq)
{
    auto& channel = channels_[index];
    auto& regs = channel.regs;
    if (!acceptsRequest(index)) {
        return false;
    }
    if (channel.loadDescriptor) {
        channel.load(bus);
    }
    if (!channel.active || !drq) {
        return false;
    }
    const auto memory = channel.address(mar);
    const auto device = channel.address(dar);
    const auto memoryFC = dataFunction(regs[mfc]);
    const auto deviceFC = dataFunction(regs[dfc]);
    const bool input = (regs[ocr] & 0x80) != 0;
    const auto data = input ? bus.read(device, AccessWidth::byte, deviceFC)
                            : bus.read(memory, AccessWidth::byte, memoryFC);
    if (!data) {
        channel.complete(input ? deviceBusError : memoryBusError);
        return false;
    }
    const bool wrote = input ? bus.write(memory, AccessWidth::byte, memoryFC, *data)
                             : bus.write(device, AccessWidth::byte, deviceFC, *data);
    if (!wrote) {
        channel.complete(input ? memoryBusError : deviceBusError);
        return false;
    }

    constexpr std::array<int, 3> direction{0, 1, -1};
    channel.setAddress(mar, memory + direction[(regs[scr] >> 2) & 3]);
    channel.setAddress(dar, device + direction[regs[scr] & 3] * 2);
    channel.setWord(mtc, channel.word(mtc) - 1);
    if (channel.word(mtc)) {
        return false;
    }
    const auto chain = regs[ocr] & chainMask;
    if ((chain == arrayChain && channel.word(btc)) || (chain == linkedChain && channel.address(bar))) {
        channel.loadDescriptor = true;
        channel.load(bus);
        return false;
    }
    if (regs[ccr] & continueBit) {
        channel.setAddress(mar, channel.address(bar));
        channel.setWord(mtc, channel.word(btc));
        regs[mfc] = regs[bfc];
        if (!channel.word(mtc)) {
            channel.complete(memoryCountError);
            return false;
        }
        regs[ccr] &= ~continueBit;
        regs[csr] |= blockCompleteBit;
        channel.pending |= (regs[ccr] & interruptEnable) != 0;
        return false;
    }
    channel.complete(0);
    return true;
}

bool X68000Dma::requesting() const
{
    return std::ranges::any_of(channels_, [](const Channel& channel) {
        return channel.pending && (channel.regs[ccr] & interruptEnable);
    });
}

std::optional<std::uint8_t> X68000Dma::acknowledge()
{
    Channel* selected = nullptr;
    for (auto& channel : channels_) {
        if (channel.pending && (channel.regs[ccr] & interruptEnable)
            && (!selected || (channel.regs[cpr] & 3) < (selected->regs[cpr] & 3))) {
            selected = &channel;
        }
    }
    if (!selected) {
        return std::nullopt;
    }
    selected->pending = false;
    return selected->regs[(selected->regs[csr] & errorBit) ? eiv : niv];
}

}
