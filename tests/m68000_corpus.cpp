#include "cpu/m68000.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

using namespace ace68k;
namespace fs = std::filesystem;

constexpr std::uint32_t addressMask = 0xffffff;
constexpr std::uint16_t statusMask = 0xa71f;

class Reader {
public:
    explicit Reader(const fs::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file) {
            throw std::runtime_error("Cannot open corpus file");
        }
        bytes_.assign(std::istreambuf_iterator<char>(file), {});
    }

    std::uint32_t number(unsigned size = 4)
    {
        const auto raw = take(size);
        std::uint32_t result{};
        for (unsigned index = 0; index < size; ++index) {
            result |= std::uint32_t{static_cast<std::uint8_t>(raw[index])} << (index * 8);
        }
        return result;
    }

    std::string name()
    {
        block(0x89abcdef);
        const auto text = take(number());
        return {text.begin(), text.end()};
    }

    void require(std::uint32_t marker)
    {
        if (number() != marker) {
            throw std::runtime_error("Invalid corpus marker");
        }
    }

    void block(std::uint32_t marker)
    {
        number();
        require(marker);
    }

    bool atEnd() const { return offset_ == bytes_.size(); }

private:
    std::span<const char> take(std::size_t count)
    {
        if (count > bytes_.size() - offset_) {
            throw std::runtime_error("Truncated corpus record");
        }
        const auto result = std::span<const char>(bytes_).subspan(offset_, count);
        offset_ += count;
        return result;
    }

    std::vector<char> bytes_;
    std::size_t offset_{};
};

struct Transfer {
    unsigned kind;
    unsigned function;
    std::uint32_t address;
    unsigned lanes;
    std::uint16_t value;
    bool operator==(const Transfer&) const = default;
};

using Memory = std::unordered_map<std::uint32_t, std::uint8_t>;

struct Snapshot {
    CpuState state;
    std::array<std::uint16_t, 2> prefetch;
    Memory memory;
};

Snapshot snapshot(Reader& input)
{
    input.block(0x01234567);
    Snapshot result{};
    for (auto& reg : result.state.d) {
        reg = input.number();
    }
    for (auto& reg : result.state.a) {
        reg = input.number();
    }
    result.state.usp = input.number();
    result.state.ssp = input.number();
    result.state.sr = static_cast<std::uint16_t>(input.number()) & statusMask;
    result.state.pc = input.number() - 4;
    result.state.prefetchAddress = result.state.pc;
    result.state.prefetched = 2;
    for (auto& word : result.prefetch) {
        word = static_cast<std::uint16_t>(input.number());
    }
    result.state.prefetch = result.prefetch;
    const auto count = input.number();
    for (unsigned entry = 0; entry < count; ++entry) {
        const auto address = input.number();
        const auto word = input.number(2);
        if (address > addressMask || (address & 1)) {
            throw std::runtime_error("Invalid corpus RAM word address");
        }
        result.memory[address] = static_cast<std::uint8_t>(word >> 8);
        result.memory[address + 1] = static_cast<std::uint8_t>(word);
    }
    return result;
}

class CorpusBus final : public CpuBus {
public:
    Memory memory;
    std::vector<Transfer> transfers;

    std::uint8_t byte(std::uint32_t address) const
    {
        const auto found = memory.find(address);
        return found == memory.end() ? 0 : found->second;
    }

    std::optional<std::uint16_t> read(
        std::uint32_t address, AccessWidth width, FunctionCode function) override
    {
        const auto value = width == AccessWidth::word
            ? static_cast<std::uint16_t>((byte(address) << 8) | byte(address + 1)) : byte(address);
        transfer(2, address, width, function, static_cast<std::uint16_t>(value));
        return static_cast<std::uint16_t>(value);
    }

    bool write(std::uint32_t address, AccessWidth width, FunctionCode function, std::uint16_t value) override
    {
        transfer(1, address, width, function, value);
        if (width == AccessWidth::word) {
            memory[address] = static_cast<std::uint8_t>(value >> 8);
            ++address;
        }
        memory[address] = static_cast<std::uint8_t>(value);
        return true;
    }

private:
    void transfer(unsigned kind, std::uint32_t address, AccessWidth width, FunctionCode function, std::uint16_t value)
    {
        const unsigned lanes = width == AccessWidth::word ? 3u : (address & 1) ? 1u : 2u;
        const auto data = lanes == 2 ? static_cast<std::uint16_t>(value << 8) : value;
        transfers.push_back({kind, static_cast<unsigned>(function), address & ~1u, lanes, data});
    }
};

bool operandTransfer(const Transfer& event)
{
    return (event.kind == 1 || event.kind == 2) && (event.function == 1 || event.function == 5);
}

struct Totals {
    unsigned cases{};
    unsigned state{};
    unsigned memory{};
    unsigned cycles{};
    unsigned bus{};
    unsigned operandBus{};
    unsigned prefetch{};
    unsigned addressFault{};
    unsigned addressFaultState{};
    unsigned addressFaultMemory{};
    unsigned addressFaultCycles{};
};

std::uint16_t definedStatus(std::string_view family, std::uint16_t finalStatus, bool exception)
{
    auto mask = statusMask;
    if (family == "ABCD" || family == "SBCD" || family == "NBCD") {
        mask &= 0xfff5; // N and V are undefined for packed decimal.
    }
    if (family == "CHK") {
        mask &= exception ? 0xfff8 : 0xfff0;
    }
    if (family == "DIVU" || family == "DIVS") {
        if (exception) {
            mask &= 0xfff0;
        } else if (finalStatus & 2) {
            mask &= 0xfff3;
        }
    }
    return mask;
}

Totals compare(const fs::path& path)
{
    Reader input(path);
    input.require(0x1a3f5d71);
    Totals totals;
    totals.cases = input.number();
    const auto family = path.stem().stem().string();
    bool loggedState = false;
    bool loggedMemory = false;
    bool loggedCycles = false;
    for (unsigned index = 0; index < totals.cases; ++index) {
        input.block(0xabc12367);
        const auto name = input.name();
        auto initial = snapshot(input);
        const auto expected = snapshot(input);
        input.block(0x456789ab);
        const auto ticks = input.number();
        const auto count = input.number();
        std::vector<Transfer> expectedBus;
        bool addressFault = false;
        for (unsigned event = 0; event < count; ++event) {
            const auto kind = input.number(1);
            input.number(); // Duration. Total duration is compared separately.
            if (kind != 0) {
                addressFault |= kind == 4 || kind == 5;
                const auto function = input.number();
                const auto address = input.number();
                const auto data = static_cast<std::uint16_t>(input.number());
                const auto uds = input.number();
                const auto lds = input.number();
                expectedBus.push_back({kind, function, address, uds * 2 + lds, data});
            }
        }
        CorpusBus bus;
        bus.memory = std::move(initial.memory);
        M68000 cpu(bus);
        cpu.state() = initial.state;
        const auto result = cpu.step();
        const auto& final = cpu.state();
        const auto srMask = definedStatus(family, expected.state.sr, result.status == StepStatus::exception);
        const auto expectedPc = family == "STOP" && final.stopped ? expected.state.pc + 4 : expected.state.pc;
        const bool stateMatches = final.d == expected.state.d && final.a == expected.state.a
            && final.usp == expected.state.usp && final.ssp == expected.state.ssp
            && final.pc == expectedPc
            && (final.sr & srMask) == (expected.state.sr & srMask);
        const auto memoryMismatch = std::ranges::find_if(expected.memory,
            [&bus](const auto& entry) { return bus.byte(entry.first) != entry.second; });
        const bool memoryMatches = memoryMismatch == expected.memory.end();
        const bool cyclesMatch = result.cycles == ticks;

        auto actualOperands = bus.transfers | std::views::filter(operandTransfer);
        auto expectedOperands = expectedBus | std::views::filter(operandTransfer);
        totals.state += stateMatches;
        totals.memory += memoryMatches;
        totals.cycles += cyclesMatch;
        totals.bus += expectedBus == bus.transfers;
        totals.operandBus += std::ranges::equal(actualOperands, expectedOperands);
        totals.prefetch += final.prefetched == 2 && final.prefetch == expected.prefetch;
        if (addressFault) {
            ++totals.addressFault;
            totals.addressFaultState += stateMatches;
            totals.addressFaultMemory += memoryMatches;
            totals.addressFaultCycles += cyclesMatch;
        }
        if (!stateMatches && !loggedState) {
            std::cerr << family << " state " << name << std::hex << " PC " << final.pc << '/' << expectedPc
                << " SR " << final.sr << '/' << expected.state.sr << " SSP " << final.ssp
                << '/' << expected.state.ssp << " USP " << final.usp << '/' << expected.state.usp;
            for (unsigned reg = 0; reg < final.d.size(); ++reg) {
                if (final.d[reg] != expected.state.d[reg]) {
                    std::cerr << " D" << reg << ' ' << final.d[reg] << '/' << expected.state.d[reg];
                }
            }
            for (unsigned reg = 0; reg < final.a.size(); ++reg) {
                if (final.a[reg] != expected.state.a[reg]) {
                    std::cerr << " A" << reg << ' ' << final.a[reg] << '/' << expected.state.a[reg];
                }
            }
            std::cerr << std::dec << '\n';
            loggedState = true;
        }
        if (!memoryMatches && !loggedMemory) {
            std::cerr << family << " memory " << name << std::hex << " \\x" << memoryMismatch->first
                << ' ' << unsigned(bus.byte(memoryMismatch->first)) << '/' << unsigned(memoryMismatch->second)
                << std::dec << '\n';
            loggedMemory = true;
        }
        if (!cyclesMatch && !loggedCycles) {
            std::cerr << family << " cycles " << name << ' ' << result.cycles << '/' << ticks << '\n';
            loggedCycles = true;
        }
    }
    if (!input.atEnd()) {
        throw std::runtime_error("Unconsumed corpus data");
    }
    return totals;
}

}

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::cerr << "Usage: m68000_corpus <v1 directory or .json.bin file>\n";
        return 2;
    }
    try {
        std::vector<fs::path> paths;
        if (fs::is_directory(argv[1])) {
            for (const auto& entry : fs::directory_iterator(argv[1])) {
                if (entry.path().filename().string().ends_with(".json.bin")) {
                    paths.push_back(entry.path());
                }
            }
            std::ranges::sort(paths);
        } else {
            paths.emplace_back(argv[1]);
        }
        if (paths.empty()) {
            throw std::runtime_error("No corpus files");
        }
        std::cout << "family,cases,state,memory,cycles,bus,operand_bus,prefetch,"
            "address_fault,address_fault_state,address_fault_memory,address_fault_cycles\n";
        for (const auto& path : paths) {
            const auto result = compare(path);
            std::cout << path.stem().stem().string() << ',' << result.cases << ',' << result.state
                << ',' << result.memory << ',' << result.cycles << ',' << result.bus << ',' << result.operandBus
                << ',' << result.prefetch << ',' << result.addressFault << ',' << result.addressFaultState
                << ',' << result.addressFaultMemory << ',' << result.addressFaultCycles << '\n';
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 2;
    }
}
