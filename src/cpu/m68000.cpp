#include "cpu/m68000.h"

#include <bit>
#include <cassert>

namespace ace68k {
namespace {

constexpr std::uint16_t supervisor = 0x2000;
constexpr std::uint16_t trace = 0x8000;
constexpr std::uint16_t interruptMask = 0x0700;
constexpr std::uint16_t statusMask = trace | supervisor | interruptMask | 0x001f;
constexpr std::uint32_t physicalAddressMask = 0x00ffffff;
constexpr std::uint16_t carry = 1;
constexpr std::uint16_t overflow = 2;
constexpr std::uint16_t zero = 4;
constexpr std::uint16_t negative = 8;
constexpr std::uint16_t extendFlag = 16;

constexpr bool dataAlterable(unsigned mode, unsigned reg)
{
    return mode == 0 || (mode >= 2 && (mode < 7 || reg <= 1));
}

constexpr bool memoryAlterable(unsigned mode, unsigned reg)
{
    return mode >= 2 && dataAlterable(mode, reg);
}

constexpr bool validAddress(unsigned mode, unsigned reg)
{
    return mode < 7 || reg <= 4;
}

constexpr bool controlAddress(unsigned mode, unsigned reg)
{
    return mode == 2 || mode == 5 || mode == 6 || (mode == 7 && reg <= 3);
}

bool legalOpcode(std::uint16_t opcode)
{
    const unsigned group = opcode >> 12;
    const unsigned mode = (opcode >> 3) & 7;
    const unsigned reg = opcode & 7;
    const unsigned target = (opcode >> 9) & 7;
    const unsigned opmode = (opcode >> 6) & 7;
    const unsigned size = opmode & 3;
    const bool data = validAddress(mode, reg) && mode != 1;
    const bool alterable = dataAlterable(mode, reg);
    switch (group) {
    case 0:
        if ((opcode & 0xf100) == 0x0100) {
            return mode == 1 || alterable || (size == 0 && data);
        }
        if ((opcode & 0xff00) == 0x0800) {
            return alterable || (size == 0 && mode == 7 && reg <= 3);
        }
        switch (opcode & 0xff00) {
        case 0x0000: case 0x0200: case 0x0a00:
            if ((opcode & 0x00bf) == 0x003c) {
                return true;
            }
            [[fallthrough]];
        case 0x0400: case 0x0600: case 0x0c00:
            return size != 3 && alterable;
        default:
            return false;
        }
    case 1: case 2: case 3: {
        const unsigned destinationMode = (opcode >> 6) & 7;
        return validAddress(mode, reg) && (group != 1 || (mode != 1 && destinationMode != 1))
            && (destinationMode == 1 || dataAlterable(destinationMode, target));
    }
    case 4:
        if ((opcode & 0xf1c0) == 0x4180) {
            return data;
        }
        if ((opcode & 0xf1c0) == 0x41c0) {
            return controlAddress(mode, reg);
        }
        if ((opcode & 0xff80) == 0x4e80) {
            return controlAddress(mode, reg);
        }
        if ((opcode & 0xffc0) == 0x4e40) {
            return opcode <= 0x4e6f || (opcode >= 0x4e70 && opcode <= 0x4e77 && opcode != 0x4e74);
        }
        if ((opcode & 0xffb8) == 0x4880) {
            return true;
        }
        if ((opcode & 0xfb80) == 0x4880 && mode >= 2) {
            return (opcode & 0x0400) ? controlAddress(mode, reg) || mode == 3
                : (controlAddress(mode, reg) && (mode != 7 || reg < 2)) || mode == 4;
        }
        switch (opcode & 0xffc0) {
        case 0x40c0: case 0x4800: case 0x4ac0: return alterable;
        case 0x44c0: case 0x46c0: return data;
        case 0x4840: return mode == 0 || controlAddress(mode, reg);
        }
        switch (opcode & 0xff00) {
        case 0x4000: case 0x4200: case 0x4400: case 0x4600: case 0x4a00:
            return size != 3 && alterable;
        default:
            return false;
        }
    case 5:
        return alterable || (mode == 1 && size != 0);
    case 6:
        return true;
    case 7:
        return (opcode & 0x0100) == 0;
    case 8: case 12:
        if (opmode < 4 || opmode == 7) {
            return data;
        }
        return memoryAlterable(mode, reg) || (opcode & 0xf1f0) == (group == 8 ? 0x8100 : 0xc100)
            || (group == 12 && ((opcode & 0xf1f8) == 0xc140 || (opcode & 0xf1f8) == 0xc148
                || (opcode & 0xf1f8) == 0xc188));
    case 9: case 11: case 13:
        return opmode <= 3 || opmode == 7 ? validAddress(mode, reg) && (size != 0 || mode != 1)
            : alterable || mode == 1;
    case 14:
        return size != 3 || ((opcode & 0x0800) == 0 && memoryAlterable(mode, reg));
    }
    return false;
}

}

std::optional<std::uint8_t> CpuBus::acknowledgeInterrupt(unsigned level)
{
    return static_cast<std::uint8_t>(24 + level);
}

std::uint32_t& CpuState::address(unsigned index)
{
    return index == 7 ? (sr & supervisor ? ssp : usp) : a[index];
}

const std::uint32_t& CpuState::address(unsigned index) const
{
    return index == 7 ? (sr & supervisor ? ssp : usp) : a[index];
}

void M68000::reset()
{
    state_.sr = 0x2700;
    state_.halted = false;
    state_.stopped = false;
    state_.tracePending = false;
    state_.prefetched = 0;
    pendingLevelSeven_ = false;
    try {
        state_.ssp = readLong(0, FunctionCode::supervisorProgram);
        state_.pc = readLong(4, FunctionCode::supervisorProgram);
        fillPrefetch();
    } catch (const AccessFault&) {
        state_.halted = true;
    }
}

StepResult M68000::step()
{
    if (state_.halted) {
        return {StepStatus::halted, 0, 0};
    }
    const auto start = state_.pc;
    std::uint16_t opcode{};
    bool entering = false;
    try {
        if (state_.tracePending) {
            entering = true;
            enterException(9, state_.pc);
            return {StepStatus::exception, 34, 0};
        }
        const unsigned level = pendingLevelSeven_ ? 7 : interruptLevel_;
        if (pendingLevelSeven_ || (level < 7 && level > ((state_.sr & interruptMask) >> 8))) {
            pendingLevelSeven_ = false;
            entering = true;
            enterException(0, state_.pc, level);
            return {StepStatus::exception, 44, 0};
        }
        if (state_.stopped) {
            return {StepStatus::stopped, 0, 0};
        }
        const bool tracing = (state_.sr & trace) != 0;
        try {
            opcode = fetch(false);
            switch (classify(opcode)) {
            case OpcodeClass::illegal: throw InstructionException{4, 34, true};
            case OpcodeClass::lineA: throw InstructionException{10, 34, true};
            case OpcodeClass::lineF: throw InstructionException{11, 34, true};
            case OpcodeClass::instruction: break;
            }
            const auto result = execute(opcode);
            if (result.status == StepStatus::unimplemented) {
                state_.pc = start;
                state_.prefetched = 0;
                return result;
            }
            if (!state_.stopped) {
                fillPrefetch();
            }
            state_.tracePending = tracing;
            return result;
        } catch (const InstructionException& exception) {
            entering = exception.vector != 5 && exception.vector != 6 && exception.vector != 7
                && exception.vector < 32;
            enterException(exception.vector, exception.restart ? start : state_.pc);
            return {StepStatus::exception, exception.cycles, opcode};
        }
    } catch (const AccessFault& fault) {
        try {
            const bool predecrementMove = fault.write && (opcode >> 12) >= 1 && (opcode >> 12) <= 3
                && ((opcode >> 6) & 7) == 4;
            const bool unlink = (opcode & 0xfff8) == 0x4e58;
            const auto savedPc = state_.pc + (predecrementMove || unlink ? 2u : 0u);
            enterException(fault.alignment ? 3 : 2, savedPc, 0, &fault, opcode, entering);
            return {StepStatus::exception, 50, opcode};
        } catch (const AccessFault&) {
            state_.halted = true;
            return {StepStatus::halted, 0, opcode};
        }
    }
}

OpcodeClass M68000::classify(std::uint16_t opcode)
{
    switch (opcode >> 12) {
    case 10: return OpcodeClass::lineA;
    case 15: return OpcodeClass::lineF;
    default: return legalOpcode(opcode) ? OpcodeClass::instruction : OpcodeClass::illegal;
    }
}

void M68000::setInterruptLevel(unsigned level)
{
    assert(level <= 7);
    if (level == 7 && interruptLevel_ != 7) {
        pendingLevelSeven_ = true;
    }
    interruptLevel_ = level;
}

void M68000::enterException(unsigned vector, std::uint32_t savedPc, unsigned level,
    const AccessFault* access, std::uint16_t opcode, bool wasEntering)
{
    const auto savedSr = state_.sr;
    state_.stopped = false;
    state_.tracePending = false;
    state_.sr = static_cast<std::uint16_t>((savedSr | supervisor) & ~trace);
    if (level) {
        state_.sr = static_cast<std::uint16_t>((state_.sr & ~interruptMask) | (level << 8));
    }

    state_.ssp -= access ? 14 : 6;
    const auto save = [this](unsigned offset, std::uint16_t value) {
        write(state_.ssp + offset, AccessWidth::word, FunctionCode::supervisorData, value);
    };
    const auto common = access ? 8u : 0u;
    save(common + 4, static_cast<std::uint16_t>(savedPc));
    if (level) {
        // The vectored interrupt cycle follows the write of the low PC word.
        const auto acknowledged = bus_.acknowledgeInterrupt(level);
        vector = acknowledged ? (*acknowledged == 0 ? 15 : *acknowledged) : 24;
    }
    save(common, savedSr);
    save(common + 2, static_cast<std::uint16_t>(savedPc >> 16));
    if (access) {
        save(6, opcode);
        save(4, static_cast<std::uint16_t>(access->address));
        const auto accessStatus = static_cast<std::uint16_t>(static_cast<unsigned>(access->function)
            | (wasEntering ? 8 : 0) | (access->write ? 0 : 16) | (opcode & 0xffe0));
        save(0, accessStatus);
        save(2, static_cast<std::uint16_t>(access->address >> 16));
    }
    state_.pc = vector * 4;
    state_.pc = readLong(state_.pc, FunctionCode::supervisorData);
    state_.prefetched = 0;
    fillPrefetch();
}

std::uint16_t M68000::read(std::uint32_t address, AccessWidth width, FunctionCode function)
{
    if (width == AccessWidth::word && (address & 1)) {
        throw AccessFault{address, function, false, true};
    }

    const auto value = bus_.read(address & physicalAddressMask, width, function);
    if (!value) {
        throw AccessFault{address, function, false, false};
    }
    return *value;
}

std::uint32_t M68000::readLong(std::uint32_t address, FunctionCode function)
{
    const auto high = read(address, AccessWidth::word, function);
    const auto low = read(address + 2, AccessWidth::word, function);
    return (std::uint32_t{high} << 16) | low;
}

void M68000::write(std::uint32_t address, AccessWidth width, FunctionCode function, std::uint16_t value)
{
    if (width == AccessWidth::word && (address & 1)) {
        throw AccessFault{address, function, true, true};
    }
    if (!bus_.write(address & physicalAddressMask, width, function, value)) {
        throw AccessFault{address, function, true, false};
    }
}

void M68000::writeLong(std::uint32_t address, FunctionCode function, std::uint32_t value, bool lowFirst)
{
    const auto low = static_cast<std::uint16_t>(value);
    const auto high = static_cast<std::uint16_t>(value >> 16);
    if (lowFirst) {
        write(address + 2, AccessWidth::word, function, low);
        write(address, AccessWidth::word, function, high);
    } else {
        write(address, AccessWidth::word, function, high);
        write(address + 2, AccessWidth::word, function, low);
    }
}

FunctionCode M68000::programFunction() const
{
    return state_.sr & supervisor ? FunctionCode::supervisorProgram : FunctionCode::userProgram;
}

FunctionCode M68000::dataFunction() const
{
    return state_.sr & supervisor ? FunctionCode::supervisorData : FunctionCode::userData;
}

void M68000::fetchAhead()
{
    if (state_.prefetchAddress != state_.pc) {
        state_.prefetchAddress = state_.pc;
        state_.prefetched = 0;
    }
    if (state_.prefetched < state_.prefetch.size()) {
        const auto address = state_.pc + state_.prefetched * 2;
        state_.prefetch[state_.prefetched] = read(address, AccessWidth::word, programFunction());
        ++state_.prefetched;
    }
}

void M68000::fillPrefetch()
{
    fetchAhead();
    if (state_.prefetched < state_.prefetch.size()) {
        fetchAhead();
    }
}

std::uint16_t M68000::fetch(bool advancePrefetch)
{
    if (state_.prefetchAddress != state_.pc || state_.prefetched == 0) {
        fetchAhead();
    }
    const auto value = state_.prefetch[0];
    state_.prefetch[0] = state_.prefetch[1];
    --state_.prefetched;
    state_.pc += 2;
    state_.prefetchAddress = state_.pc;
    if (advancePrefetch) {
        fetchAhead();
    }
    return value;
}

std::uint32_t M68000::mask(Size size)
{
    switch (size) {
    case Size::byte: return 0xff;
    case Size::word: return 0xffff;
    case Size::longWord: return 0xffffffff;
    }
    assert(false);
    return 0;
}

std::uint32_t M68000::extend(std::uint32_t value, Size size)
{
    const auto bits = mask(size);
    const auto sign = (bits >> 1) + 1;
    return ((value & bits) ^ sign) - sign;
}

std::uint32_t M68000::indexed(std::uint32_t base)
{
    const auto extension = fetch();
    const auto reg = (extension >> 12) & 7;
    const auto rawIndex = extension & 0x8000 ? state_.address(reg) : state_.d[reg];
    const auto index = extension & 0x0800 ? rawIndex : extend(rawIndex, Size::word);
    return base + index + extend(extension, Size::byte);
}

M68000::EffectiveAddress M68000::resolve(unsigned mode, unsigned reg, Size size)
{
    const auto amount = reg == 7 && size == Size::byte ? 2u : static_cast<unsigned>(size);
    switch (mode) {
    case 0: return {Operand::dataRegister, reg};
    case 1: return {Operand::addressRegister, reg};
    case 2: return {Operand::memory, reg, state_.address(reg)};
    case 3: return {Operand::memory, reg, state_.address(reg), amount};
    case 4:
        state_.address(reg) -= amount;
        return {Operand::memory, reg, state_.address(reg), 0, true};
    case 5: return {Operand::memory, reg, state_.address(reg) + extend(fetch(), Size::word)};
    case 6: return {Operand::memory, reg, indexed(state_.address(reg))};
    case 7:
        switch (reg) {
        case 0: return {Operand::memory, reg, extend(fetch(), Size::word)};
        case 1: {
            const auto high = fetch();
            return {Operand::memory, reg, (std::uint32_t{high} << 16) | fetch()};
        }
        case 2: {
            const auto base = state_.pc;
            return {Operand::memory, reg, base + extend(fetch(), Size::word), 0, false, true};
        }
        case 3: return {Operand::memory, reg, indexed(state_.pc), 0, false, true};
        case 4:
            if (size == Size::longWord) {
                const auto high = fetch();
                return {Operand::immediate, reg, (std::uint32_t{high} << 16) | fetch()};
            }
            return {Operand::immediate, reg, fetch() & mask(size)};
        }
    }
    assert(false);
    return {};
}

void M68000::increment(EffectiveAddress& address)
{
    if (address.postincrement) {
        state_.address(address.reg) += address.postincrement;
        address.postincrement = 0;
    }
}

std::uint32_t M68000::readOperand(EffectiveAddress& address, Size size)
{
    switch (address.kind) {
    case Operand::dataRegister: return state_.d[address.reg] & mask(size);
    case Operand::addressRegister: return state_.address(address.reg) & mask(size);
    case Operand::immediate: return address.value;
    case Operand::memory: {
        const auto function = address.program ? programFunction() : dataFunction();
        if (size == Size::word && (address.value & 1)) {
            increment(address);
        }
        const auto value = size == Size::longWord ? readLong(address.value, function)
            : read(address.value, size == Size::byte ? AccessWidth::byte : AccessWidth::word, function);
        address.read = true;
        increment(address);
        return value;
    }
    }
    assert(false);
    return 0;
}

void M68000::writeOperand(EffectiveAddress& address, Size size, std::uint32_t value)
{
    value &= mask(size);
    switch (address.kind) {
    case Operand::dataRegister:
        state_.d[address.reg] = (state_.d[address.reg] & ~mask(size)) | value;
        break;
    case Operand::addressRegister:
        state_.address(address.reg) = extend(value, size);
        break;
    case Operand::memory:
        if (address.read || address.predecrement) {
            fetchAhead();
        }
        if (size == Size::longWord) {
            writeLong(address.value, dataFunction(), value, address.predecrement || address.read);
        } else {
            write(address.value, size == Size::byte ? AccessWidth::byte : AccessWidth::word,
                dataFunction(), static_cast<std::uint16_t>(value));
        }
        increment(address);
        break;
    case Operand::immediate:
        assert(false);
        break;
    }
}

void M68000::pushLong(std::uint32_t value)
{
    auto& sp = state_.address(7);
    sp -= 4;
    writeLong(sp, dataFunction(), value, false);
}

std::uint16_t M68000::popWord()
{
    auto& sp = state_.address(7);
    const auto value = read(sp, AccessWidth::word, dataFunction());
    sp += 2;
    return value;
}

std::uint32_t M68000::popLong()
{
    auto& sp = state_.address(7);
    const auto value = readLong(sp, dataFunction());
    sp += 4;
    return value;
}

void M68000::setLogicalFlags(std::uint32_t value, Size size)
{
    const auto bits = mask(size);
    value &= bits;
    state_.sr &= static_cast<std::uint16_t>(~(negative | zero | overflow | carry));
    if (value == 0) {
        state_.sr |= zero;
    }
    if (value & ((bits >> 1) + 1)) {
        state_.sr |= negative;
    }
}

M68000::Size M68000::encodedSize(unsigned code)
{
    assert(code < 3);
    return static_cast<Size>(1u << code);
}

unsigned M68000::eaCycles(unsigned mode, unsigned reg, Size size)
{
    constexpr unsigned base[] = {0, 0, 4, 4, 6, 8, 10};
    constexpr unsigned special[] = {8, 12, 8, 10, 4};
    const auto cycles = mode == 7 ? special[reg] : base[mode];
    return cycles + (mode >= 2 && size == Size::longWord ? 4 : 0);
}

std::uint32_t M68000::calculate(Alu operation, std::uint32_t target, std::uint32_t source,
    Size size, bool withExtend)
{
    if (operation == Alu::bitAnd || operation == Alu::bitOr || operation == Alu::bitXor) {
        const auto result = operation == Alu::bitAnd ? target & source
            : operation == Alu::bitOr ? target | source : target ^ source;
        setLogicalFlags(result, size);
        return result;
    }

    const auto bits = mask(size);
    const auto sign = (bits >> 1) + 1;
    target &= bits;
    source &= bits;
    const auto extra = withExtend && (state_.sr & extendFlag) ? 1u : 0u;
    const auto oldZero = (state_.sr & zero) != 0;
    const auto subtract = operation != Alu::add;
    const auto sum = std::uint64_t{target} + source + extra;
    const auto result = (subtract ? target - source - extra : static_cast<std::uint32_t>(sum)) & bits;
    const auto hasCarry = subtract ? std::uint64_t{source} + extra > target : sum > bits;
    const auto hasOverflow = ((subtract ? target ^ source : ~(target ^ source)) & (target ^ result) & sign) != 0;

    setLogicalFlags(result, size);
    if (withExtend && !oldZero) {
        state_.sr &= static_cast<std::uint16_t>(~zero);
    }
    if (hasOverflow) {
        state_.sr |= overflow;
    }
    if (hasCarry) {
        state_.sr |= carry;
    }
    if (operation != Alu::compare) {
        state_.sr = static_cast<std::uint16_t>((state_.sr & ~extendFlag) | (hasCarry ? extendFlag : 0));
    }
    return result;
}

bool M68000::condition(unsigned code) const
{
    const bool c = state_.sr & carry;
    const bool v = state_.sr & overflow;
    const bool z = state_.sr & zero;
    const bool n = state_.sr & negative;
    switch (code >> 1) {
    case 0: return (code & 1) == 0;
    case 1: return (code & 1) ? c || z : !c && !z;
    case 2: return (code & 1) ? c : !c;
    case 3: return (code & 1) ? z : !z;
    case 4: return (code & 1) ? v : !v;
    case 5: return (code & 1) ? n : !n;
    case 6: return (code & 1) ? n != v : n == v;
    case 7: return (code & 1) ? z || n != v : !z && n == v;
    }
    assert(false);
    return false;
}

StepResult M68000::execute(std::uint16_t opcode)
{
    const unsigned group = opcode >> 12;
    const unsigned mode = (opcode >> 3) & 7;
    const unsigned reg = opcode & 7;
    const unsigned destination = (opcode >> 9) & 7;
    if (group >= 1 && group <= 3) {
        const auto size = group == 1 ? Size::byte : group == 2 ? Size::longWord : Size::word;
        const unsigned destinationMode = (opcode >> 6) & 7;
        auto source = resolve(mode, reg, size);
        const auto value = readOperand(source, size);
        auto target = resolve(destinationMode, destination, size);
        if (destinationMode != 1) {
            setLogicalFlags(value, size);
        }
        writeOperand(target, size, value);
        const auto sourceCycles = eaCycles(mode, reg, size);
        const auto targetCycles = eaCycles(destinationMode, destination, size) - (destinationMode == 4 ? 2 : 0);
        return {StepStatus::executed, 4 + sourceCycles + targetCycles, opcode};
    }
    if ((opcode & 0xf100) == 0x7000) {
        state_.d[destination] = extend(opcode, Size::byte);
        setLogicalFlags(state_.d[destination], Size::longWord);
        return {StepStatus::executed, 4, opcode};
    }
    if (controlAddress(mode, reg)) {
        if ((opcode & 0xf1c0) == 0x41c0) {
            state_.address(destination) = resolve(mode, reg, Size::longWord).value;
            const auto cycles = eaCycles(mode, reg, Size::word) + (mode == 6 || (mode == 7 && reg == 3) ? 2 : 0);
            return {StepStatus::executed, cycles, opcode};
        }
        if ((opcode & 0xffc0) == 0x4840) {
            pushLong(resolve(mode, reg, Size::longWord).value);
            const auto cycles = 8 + eaCycles(mode, reg, Size::word)
                + (mode == 6 || (mode == 7 && reg == 3) ? 2 : 0);
            return {StepStatus::executed, cycles, opcode};
        }
    }
    if (group == 5 || group == 6 || group == 4) {
        const auto result = executeControl(opcode);
        if (result.status != StepStatus::unimplemented) {
            return result;
        }
    }
    if (group == 0 || group == 4) {
        const auto result = executeSystem(opcode);
        if (result.status != StepStatus::unimplemented) {
            return result;
        }
    }
    const auto extended = executeExtended(opcode);
    if (extended.status != StepStatus::unimplemented) {
        return extended;
    }
    return executeArithmetic(opcode);
}

void M68000::requireSupervisor() const
{
    if ((state_.sr & supervisor) == 0) {
        throw InstructionException{8, 34, true};
    }
}

StepResult M68000::executeSystem(std::uint16_t opcode)
{
    const unsigned mode = (opcode >> 3) & 7;
    const unsigned reg = opcode & 7;
    if ((opcode & 0xfff0) == 0x4e40) {
        throw InstructionException{32u + (opcode & 0x0f), 34};
    }
    if ((opcode & 0xfff0) == 0x4e60) {
        requireSupervisor();
        if (opcode & 8) {
            state_.address(reg) = state_.usp;
        } else {
            state_.usp = state_.address(reg);
        }
        return {StepStatus::executed, 4, opcode};
    }
    switch (opcode) {
    case 0x4e70:
        requireSupervisor();
        bus_.resetDevices();
        return {StepStatus::executed, 132, opcode};
    case 0x4e72:
        requireSupervisor();
        state_.sr = fetch(false) & statusMask;
        state_.stopped = true;
        return {StepStatus::executed, 4, opcode};
    case 0x4e73: {
        requireSupervisor();
        const auto sr = popWord();
        state_.pc = popLong();
        state_.sr = sr & statusMask;
        return {StepStatus::executed, 20, opcode};
    }
    case 0x4e76:
        if (state_.sr & overflow) {
            throw InstructionException{7, 34};
        }
        return {StepStatus::executed, 4, opcode};
    case 0x003c: case 0x007c:
    case 0x023c: case 0x027c:
    case 0x0a3c: case 0x0a7c: {
        const bool full = (opcode & 0x40) != 0;
        if (full) {
            requireSupervisor();
        }
        const auto mask = full ? statusMask : std::uint16_t{0x001f};
        const auto operand = fetch(false) & mask;
        const auto original = state_.sr & mask;
        const auto kind = (opcode >> 8) & 15;
        const auto value = kind == 0 ? original | operand : kind == 2 ? original & operand : original ^ operand;
        state_.sr = static_cast<std::uint16_t>((state_.sr & ~mask) | value);
        state_.prefetched = 0;
        return {StepStatus::executed, 20, opcode};
    }
    }
    if ((opcode & 0xffc0) == 0x40c0 && dataAlterable(mode, reg)) {
        auto target = resolve(mode, reg, Size::word);
        if (mode != 0) {
            readOperand(target, Size::word);
        }
        writeOperand(target, Size::word, state_.sr);
        return {StepStatus::executed, mode == 0 ? 6u : 8 + eaCycles(mode, reg, Size::word), opcode};
    }
    if (((opcode & 0xffc0) == 0x44c0 || (opcode & 0xffc0) == 0x46c0) && mode != 1 && validAddress(mode, reg)) {
        const bool full = (opcode & 0x0200) != 0;
        if (full) {
            requireSupervisor();
        }
        const auto mask = full ? statusMask : std::uint16_t{0x001f};
        auto source = resolve(mode, reg, Size::word);
        const auto value = readOperand(source, Size::word);
        state_.sr = static_cast<std::uint16_t>((state_.sr & ~mask) | (value & mask));
        state_.prefetched = 0;
        return {StepStatus::executed, 12 + eaCycles(mode, reg, Size::word), opcode};
    }
    return {StepStatus::unimplemented, 0, opcode};
}

StepResult M68000::executeArithmetic(std::uint16_t opcode)
{
    const unsigned group = opcode >> 12;
    const unsigned mode = (opcode >> 3) & 7;
    const unsigned reg = opcode & 7;
    const unsigned destination = (opcode >> 9) & 7;
    const unsigned sizeCode = (opcode >> 6) & 3;
    const auto unimplemented = StepResult{StepStatus::unimplemented, 0, opcode};

    if (group == 0 && sizeCode != 3 && dataAlterable(mode, reg)) {
        Alu operation{};
        switch (opcode & 0xff00) {
        case 0x0000: operation = Alu::bitOr; break;
        case 0x0200: operation = Alu::bitAnd; break;
        case 0x0400: operation = Alu::subtract; break;
        case 0x0600: operation = Alu::add; break;
        case 0x0a00: operation = Alu::bitXor; break;
        case 0x0c00: operation = Alu::compare; break;
        default: return unimplemented;
        }
        const auto size = encodedSize(sizeCode);
        const auto source = resolve(7, 4, size).value;
        auto target = resolve(mode, reg, size);
        const auto value = calculate(operation, readOperand(target, size), source, size);
        if (operation != Alu::compare) {
            writeOperand(target, size, value);
        }
        auto cycles = size == Size::longWord ? (operation == Alu::compare && mode == 0 ? 14u : 16u) : 8u;
        if (mode != 0) {
            cycles += eaCycles(mode, reg, size);
            if (size == Size::longWord && operation == Alu::compare) {
                cycles -= 4;
            } else if (size != Size::longWord && operation != Alu::compare) {
                cycles += 4;
            }
        }
        return {StepStatus::executed, cycles, opcode};
    }

    if (group == 4 && sizeCode != 3 && dataAlterable(mode, reg)) {
        const auto instruction = opcode & 0xff00;
        if (instruction == 0x4000 || instruction == 0x4200 || instruction == 0x4400
            || instruction == 0x4600 || instruction == 0x4a00) {
            const auto size = encodedSize(sizeCode);
            auto target = resolve(mode, reg, size);
            const auto source = readOperand(target, size);
            std::uint32_t value{};
            if (instruction == 0x4000 || instruction == 0x4400) {
                value = calculate(Alu::subtract, 0, source, size, instruction == 0x4000);
            } else {
                value = instruction == 0x4600 ? ~source : instruction == 0x4a00 ? source : 0;
                setLogicalFlags(value, size);
            }
            const bool test = instruction == 0x4a00;
            if (!test) {
                writeOperand(target, size, value);
            }
            const auto base = test ? 4u : mode == 0 ? (size == Size::longWord ? 6u : 4u)
                : size == Size::longWord ? 12u : 8u;
            return {StepStatus::executed, base + eaCycles(mode, reg, size), opcode};
        }
    }

    if (group == 5 && sizeCode != 3 && (dataAlterable(mode, reg) || (mode == 1 && sizeCode != 0))) {
        const auto size = mode == 1 ? Size::longWord : encodedSize(sizeCode);
        auto target = resolve(mode, reg, size);
        const auto source = destination == 0 ? 8u : destination;
        const bool subtract = (opcode & 0x0100) != 0;
        const auto old = readOperand(target, size);
        const auto value = mode == 1 ? (subtract ? old - source : old + source)
            : calculate(subtract ? Alu::subtract : Alu::add, old, source, size);
        writeOperand(target, size, value);
        const auto base = mode == 1 ? 8u : mode == 0 ? (size == Size::longWord ? 8u : 4u)
            : size == Size::longWord ? 12u : 8u;
        return {StepStatus::executed, base + eaCycles(mode, reg, size), opcode};
    }

    Alu operation{};
    switch (group) {
    case 8: operation = Alu::bitOr; break;
    case 9: operation = Alu::subtract; break;
    case 11: operation = Alu::compare; break;
    case 12: operation = Alu::bitAnd; break;
    case 13: operation = Alu::add; break;
    default: return unimplemented;
    }
    const unsigned opmode = (opcode >> 6) & 7;
    if (opmode == 3 || opmode == 7) {
        if (group == 8 || group == 12 || !validAddress(mode, reg)) {
            return unimplemented;
        }
        const auto size = opmode == 3 ? Size::word : Size::longWord;
        auto source = resolve(mode, reg, size);
        const auto value = extend(readOperand(source, size), size);
        auto& target = state_.address(destination);
        if (operation == Alu::compare) {
            calculate(operation, target, value, Size::longWord);
        } else {
            target = operation == Alu::add ? target + value : target - value;
        }
        const auto base = operation == Alu::compare ? 6u : (size == Size::word || mode <= 1 ? 8u : 6u);
        return {StepStatus::executed, base + eaCycles(mode, reg, size), opcode};
    }

    const auto size = encodedSize(sizeCode);
    const bool toEa = opmode >= 4;
    if (toEa) {
        if (group == 11 ? !dataAlterable(mode, reg) : !memoryAlterable(mode, reg)) {
            return unimplemented;
        }
        if (group == 11) {
            operation = Alu::bitXor;
        }
        auto target = resolve(mode, reg, size);
        const auto value = calculate(operation, readOperand(target, size), state_.d[destination], size);
        writeOperand(target, size, value);
        const auto base = mode == 0 ? (size == Size::longWord ? 8u : 4u)
            : size == Size::longWord ? 12u : 8u;
        return {StepStatus::executed, base + eaCycles(mode, reg, size), opcode};
    }
    if (!validAddress(mode, reg) || (mode == 1 && (size == Size::byte || group == 8 || group == 12))) {
        return unimplemented;
    }
    auto source = resolve(mode, reg, size);
    auto target = resolve(0, destination, size);
    const auto value = calculate(operation, readOperand(target, size), readOperand(source, size), size);
    if (operation != Alu::compare) {
        writeOperand(target, size, value);
    }
    const auto base = size != Size::longWord ? 4u
        : operation != Alu::compare && mode <= 1 ? 8u : 6u;
    return {StepStatus::executed, base + eaCycles(mode, reg, size), opcode};
}

StepResult M68000::executeControl(std::uint16_t opcode)
{
    const unsigned group = opcode >> 12;
    const unsigned mode = (opcode >> 3) & 7;
    const unsigned reg = opcode & 7;
    const unsigned code = (opcode >> 8) & 15;
    if (group == 6) {
        const auto base = state_.pc;
        const bool word = (opcode & 0xff) == 0;
        const auto displacement = word ? extend(fetch(false), Size::word) : extend(opcode, Size::byte);
        if (code == 1) {
            const auto returnAddress = state_.pc;
            pushLong(returnAddress);
            state_.pc = base + displacement;
            state_.prefetched = 0;
            return {StepStatus::executed, 18, opcode};
        }
        if (condition(code)) {
            state_.pc = base + displacement;
            state_.prefetched = 0;
            return {StepStatus::executed, 10, opcode};
        }
        return {StepStatus::executed, word ? 12u : 8u, opcode};
    }
    if (group == 5 && (opcode & 0xc0) == 0xc0) {
        if (mode == 1) {
            const auto base = state_.pc;
            const auto displacement = extend(fetch(false), Size::word);
            if (condition(code)) {
                return {StepStatus::executed, 12, opcode};
            }
            auto target = resolve(0, reg, Size::word);
            const auto counter = readOperand(target, Size::word) - 1;
            if ((counter & 0xffff) != 0xffff) {
                state_.pc = base + displacement;
                state_.prefetched = 0;
                fetchAhead();
                writeOperand(target, Size::word, counter);
                return {StepStatus::executed, 10, opcode};
            }
            writeOperand(target, Size::word, counter);
            return {StepStatus::executed, 14, opcode};
        }
        if (dataAlterable(mode, reg)) {
            auto target = resolve(mode, reg, Size::byte);
            const bool trueCondition = condition(code);
            if (mode != 0) {
                readOperand(target, Size::byte);
            }
            writeOperand(target, Size::byte, trueCondition ? 0xff : 0);
            const auto cycles = mode == 0 ? (trueCondition ? 6u : 4u) : 8 + eaCycles(mode, reg, Size::byte);
            return {StepStatus::executed, cycles, opcode};
        }
    }
    if ((opcode & 0xff80) == 0x4e80 && controlAddress(mode, reg)) {
        const auto target = resolve(mode, reg, Size::longWord).value;
        const bool jsr = (opcode & 0x40) == 0;
        const auto returnAddress = state_.pc;
        state_.pc = target;
        state_.prefetched = 0;
        if (jsr) {
            fetchAhead();
            pushLong(returnAddress);
        }
        const auto adjustment = mode == 2 ? 0u : mode == 6 || (mode == 7 && reg == 3) ? 6u
            : mode == 7 && reg == 1 ? 4u : 2u;
        return {StepStatus::executed, (jsr ? 16u : 8u) + adjustment, opcode};
    }
    if ((opcode & 0xfff8) == 0x4e50) {
        const auto displacement = extend(fetch(), Size::word);
        const auto old = state_.address(reg);
        pushLong(old);
        state_.address(reg) = state_.address(7);
        state_.address(7) += displacement;
        return {StepStatus::executed, 16, opcode};
    }
    if ((opcode & 0xfff8) == 0x4e58) {
        const auto frame = state_.address(reg);
        const auto old = readLong(frame, dataFunction());
        state_.address(7) = frame + 4;
        state_.address(reg) = old;
        return {StepStatus::executed, 12, opcode};
    }
    if (opcode == 0x4e71) {
        return {StepStatus::executed, 4, opcode};
    }
    if (opcode == 0x4e75 || opcode == 0x4e77) {
        if (opcode == 0x4e77) {
            state_.sr = static_cast<std::uint16_t>((state_.sr & ~0x1f) | (popWord() & 0x1f));
        }
        state_.pc = popLong();
        return {StepStatus::executed, opcode == 0x4e75 ? 16u : 20u, opcode};
    }
    return {StepStatus::unimplemented, 0, opcode};
}

std::uint32_t M68000::decimal(std::uint32_t target, std::uint32_t source, bool subtract)
{
    const auto x = (state_.sr & extendFlag) ? 1 : 0;
    const auto dst = static_cast<int>(target);
    const auto src = static_cast<int>(source);
    const auto binary = subtract ? dst - src - x : dst + src + x;
    const auto low = subtract ? (dst & 15) - (src & 15) - x : (dst & 15) + (src & 15) + x;
    auto corrected = binary;
    if (subtract ? low < 0 : low > 9) {
        corrected += subtract ? -6 : 6;
    }
    const bool carryOut = subtract ? corrected < 0 : corrected >= 0xa0;
    if (subtract ? binary < 0 : carryOut) {
        corrected += subtract ? -0x60 : 0x60;
    }
    const auto result = static_cast<std::uint8_t>(corrected);
    const auto oldZero = state_.sr & zero;
    state_.sr &= static_cast<std::uint16_t>(~(carry | extendFlag | zero | negative | overflow));
    if (carryOut) {
        state_.sr |= carry | extendFlag;
    }
    if (result == 0 && oldZero) {
        state_.sr |= zero;
    }
    if (result & 0x80) {
        state_.sr |= negative;
    }
    if (subtract ? (binary & 0x80) && !(result & 0x80) : !(binary & 0x80) && (result & 0x80)) {
        state_.sr |= overflow;
    }
    return result;
}

StepResult M68000::executeExtended(std::uint16_t opcode)
{
    const unsigned group = opcode >> 12;
    const unsigned mode = (opcode >> 3) & 7;
    const unsigned reg = opcode & 7;
    const unsigned destination = (opcode >> 9) & 7;
    const unsigned sizeCode = (opcode >> 6) & 3;

    if (group == 14) {
        return executeShift(opcode);
    }
    if ((opcode & 0xf138) == 0x0108) {
        const bool toMemory = (opcode & 0x80) != 0;
        const unsigned bytes = (opcode & 0x40) ? 4 : 2;
        const auto address = state_.address(reg) + extend(fetch(), Size::word);
        if (toMemory) {
            for (unsigned byte = 0; byte < bytes; ++byte) {
                const auto value = (state_.d[destination] >> ((bytes - byte - 1) * 8)) & 0xff;
                write(address + 2 * byte, AccessWidth::byte, dataFunction(), static_cast<std::uint16_t>(value));
            }
        } else {
            std::uint32_t value{};
            for (unsigned byte = 0; byte < bytes; ++byte) {
                value = (value << 8) | read(address + 2 * byte, AccessWidth::byte, dataFunction());
            }
            auto target = resolve(0, destination, Size::longWord);
            writeOperand(target, bytes == 4 ? Size::longWord : Size::word, value);
        }
        return {StepStatus::executed, bytes == 4 ? 24u : 16u, opcode};
    }
    const bool dynamicBit = (opcode & 0xf100) == 0x0100;
    const bool staticBit = (opcode & 0xff00) == 0x0800;
    if ((dynamicBit || staticBit) && (dataAlterable(mode, reg)
        || (sizeCode == 0 && mode == 7 && reg <= (dynamicBit ? 4u : 3u)))) {
        const auto size = mode == 0 ? Size::longWord : Size::byte;
        const auto bit = (dynamicBit ? state_.d[destination] : fetch()) % (mode == 0 ? 32 : 8);
        const auto maskBit = std::uint32_t{1} << bit;
        auto target = resolve(mode, reg, size);
        const auto old = readOperand(target, size);
        state_.sr = static_cast<std::uint16_t>((state_.sr & ~zero) | (old & maskBit ? 0 : zero));
        if (sizeCode != 0) {
            const auto value = sizeCode == 1 ? old ^ maskBit : sizeCode == 2 ? old & ~maskBit : old | maskBit;
            writeOperand(target, size, value);
        }
        const auto base = mode == 0 ? (sizeCode == 0 ? 6u : sizeCode == 2 ? 10u : 8u) : sizeCode == 0 ? 4u : 8u;
        return {StepStatus::executed, base + (staticBit ? 4 : 0) + eaCycles(mode, reg, size), opcode};
    }
    const bool bcd = (opcode & 0xf1f0) == 0x8100 || (opcode & 0xf1f0) == 0xc100;
    const bool xArithmetic = sizeCode != 3 && ((opcode & 0xf130) == 0x9100 || (opcode & 0xf130) == 0xd100);
    if (bcd || xArithmetic) {
        const auto size = bcd ? Size::byte : encodedSize(sizeCode);
        const bool memory = (opcode & 8) != 0;
        if (memory && size == Size::longWord) {
            const auto function = dataFunction();
            const auto readDescending = [this, function](unsigned index) {
                auto& pointer = state_.address(index);
                const auto low = read(pointer - 2, AccessWidth::word, function);
                pointer -= 2;
                const auto high = read(pointer - 2, AccessWidth::word, function);
                pointer -= 2;
                return (std::uint32_t{high} << 16) | low;
            };
            const auto right = readDescending(reg);
            const auto left = readDescending(destination);
            const auto address = state_.address(destination);
            const auto result = calculate(group == 13 ? Alu::add : Alu::subtract, left, right, size, true);
            write(address + 2, AccessWidth::word, function, static_cast<std::uint16_t>(result));
            fetchAhead();
            write(address, AccessWidth::word, function, static_cast<std::uint16_t>(result >> 16));
            return {StepStatus::executed, 30, opcode};
        }
        auto source = resolve(memory ? 4 : 0, reg, size);
        const auto right = readOperand(source, size);
        auto target = resolve(memory ? 4 : 0, destination, size);
        const auto left = readOperand(target, size);
        const auto result = bcd ? decimal(left, right, group == 8)
            : calculate(group == 13 ? Alu::add : Alu::subtract, left, right, size, true);
        writeOperand(target, size, result);
        const auto cycles = memory ? 18u : bcd ? 6u : size == Size::longWord ? 8u : 4u;
        return {StepStatus::executed, cycles, opcode};
    }
    if (sizeCode != 3 && (opcode & 0xf138) == 0xb108) {
        const auto size = encodedSize(sizeCode);
        const auto readAscending = [this, size](unsigned index, bool source) -> std::uint32_t {
            auto& pointer = state_.address(index);
            const auto address = pointer;
            if (size == Size::longWord) {
                if (source) {
                    pointer += 2;
                }
                const auto high = read(address, AccessWidth::word, dataFunction());
                if (!source) {
                    pointer += 2;
                }
                const auto low = read(address + 2, AccessWidth::word, dataFunction());
                pointer += 2;
                return (std::uint32_t{high} << 16) | low;
            }
            const auto amount = index == 7 && size == Size::byte ? 2u : static_cast<unsigned>(size);
            if (source) {
                pointer += amount;
            }
            const auto value = read(address, size == Size::byte ? AccessWidth::byte : AccessWidth::word, dataFunction());
            if (!source) {
                pointer += amount;
            }
            return value;
        };
        const auto right = readAscending(reg, true);
        calculate(Alu::compare, readAscending(destination, false), right, size);
        return {StepStatus::executed, size == Size::longWord ? 20u : 12u, opcode};
    }
    if ((opcode & 0xf1f8) == 0xc140 || (opcode & 0xf1f8) == 0xc148 || (opcode & 0xf1f8) == 0xc188) {
        auto& left = (opcode & 0x00f8) == 0x48 ? state_.address(destination) : state_.d[destination];
        auto& right = (opcode & 8) ? state_.address(reg) : state_.d[reg];
        const auto saved = left;
        left = right;
        right = saved;
        return {StepStatus::executed, 6, opcode};
    }
    if (mode != 1 && validAddress(mode, reg) && sizeCode == 3 && (group == 8 || group == 12)) {
        return executeMulDiv(opcode, group == 12);
    }
    if ((opcode & 0xfb80) == 0x4880 && mode >= 2) {
        return executeMovem(opcode, opcode & 0x40 ? Size::longWord : Size::word);
    }
    if ((opcode & 0xfff8) == 0x4840) {
        state_.d[reg] = std::rotl(state_.d[reg], 16);
        setLogicalFlags(state_.d[reg], Size::longWord);
        return {StepStatus::executed, 4, opcode};
    }
    if ((opcode & 0xffb8) == 0x4880) {
        const auto from = opcode & 0x40 ? Size::word : Size::byte;
        const auto to = opcode & 0x40 ? Size::longWord : Size::word;
        auto target = resolve(0, reg, to);
        const auto value = extend(state_.d[reg], from);
        writeOperand(target, to, value);
        setLogicalFlags(value, to);
        return {StepStatus::executed, 4, opcode};
    }
    if (dataAlterable(mode, reg) && ((opcode & 0xffc0) == 0x4800 || (opcode & 0xffc0) == 0x4ac0)) {
        auto target = resolve(mode, reg, Size::byte);
        const auto original = readOperand(target, Size::byte);
        if ((opcode & 0xffc0) == 0x4800) {
            writeOperand(target, Size::byte, decimal(0, original, true));
            return {StepStatus::executed, mode == 0 ? 6u : 8 + eaCycles(mode, reg, Size::byte), opcode};
        }
        setLogicalFlags(original, Size::byte);
        writeOperand(target, Size::byte, original | 0x80);
        return {StepStatus::executed, mode == 0 ? 4u : 10 + eaCycles(mode, reg, Size::byte), opcode};
    }
    if ((opcode & 0xf1c0) == 0x4180 && mode != 1 && validAddress(mode, reg)) {
        auto source = resolve(mode, reg, Size::word);
        const auto bound = static_cast<std::int32_t>(extend(readOperand(source, Size::word), Size::word));
        const auto value = static_cast<std::int32_t>(extend(state_.d[destination], Size::word));
        const auto cycles = eaCycles(mode, reg, Size::word);
        if (value < 0 || value > bound) {
            state_.sr = static_cast<std::uint16_t>((state_.sr & ~negative) | (value < 0 ? negative : 0));
            throw InstructionException{6, 40 + cycles};
        }
        return {StepStatus::executed, 10 + cycles, opcode};
    }
    return {StepStatus::unimplemented, 0, opcode};
}

StepResult M68000::executeMovem(std::uint16_t opcode, Size size)
{
    const unsigned mode = (opcode >> 3) & 7;
    const unsigned reg = opcode & 7;
    const bool fromMemory = (opcode & 0x0400) != 0;
    const bool predecrement = mode == 4;
    const bool postincrement = mode == 3;
    if (fromMemory ? !controlAddress(mode, reg) && !postincrement
        : (!controlAddress(mode, reg) && !predecrement) || (mode == 7 && reg >= 2)) {
        return {StepStatus::unimplemented, 0, opcode};
    }

    const auto registers = fetch();
    auto address = predecrement ? state_.address(reg) : resolve(mode, reg, size).value;
    const auto function = mode == 7 && (reg == 2 || reg == 3) ? programFunction() : dataFunction();
    const auto sizeBytes = static_cast<unsigned>(size);
    for (unsigned bit = 0; bit < 16; ++bit) {
        if ((registers & (1u << bit)) == 0) {
            continue;
        }
        const auto index = predecrement ? 15 - bit : bit;
        auto& value = index < 8 ? state_.d[index] : state_.address(index - 8);
        if (fromMemory) {
            value = size == Size::longWord ? readLong(address, function)
                : extend(read(address, AccessWidth::word, function), Size::word);
        } else {
            if (predecrement) {
                address -= sizeBytes;
            }
            if (size == Size::longWord) {
                writeLong(address, function, value, predecrement);
            } else {
                write(address, AccessWidth::word, function, static_cast<std::uint16_t>(value));
            }
        }
        if (!predecrement) {
            address += sizeBytes;
        }
    }
    if (predecrement || postincrement) {
        state_.address(reg) = address;
    }
    if (fromMemory) {
        read(address, AccessWidth::word, function);
    }
    const auto extensionCycles = mode <= 4 ? 0 : eaCycles(mode, reg, Size::word) - 4;
    const auto cycles = (fromMemory ? 12u : 8u) + extensionCycles + (2 * sizeBytes * std::popcount(registers));
    return {StepStatus::executed, cycles, opcode};
}

StepResult M68000::executeMulDiv(std::uint16_t opcode, bool multiply)
{
    const unsigned mode = (opcode >> 3) & 7;
    const unsigned reg = opcode & 7;
    const auto signedOperation = (opcode & 0x0100) != 0;
    auto& destination = state_.d[(opcode >> 9) & 7];
    auto source = resolve(mode, reg, Size::word);
    const auto operand = readOperand(source, Size::word);
    const auto access = eaCycles(mode, reg, Size::word);
    if (multiply) {
        unsigned transitions = std::popcount(operand);
        if (signedOperation) {
            destination = extend(destination, Size::word) * extend(operand, Size::word);
            transitions = std::popcount((operand ^ (operand << 1)) & 0xffff);
        } else {
            destination = (destination & 0xffff) * operand;
        }
        setLogicalFlags(destination, Size::longWord);
        return {StepStatus::executed, 38 + 2 * transitions + access, opcode};
    }
    if (operand == 0) {
        throw InstructionException{5, 38 + access};
    }

    const auto dividend = signedOperation ? std::int64_t{static_cast<std::int32_t>(destination)} : destination;
    const auto divisor = signedOperation ? std::int64_t{static_cast<std::int32_t>(extend(operand, Size::word))} : operand;
    const auto quotient = dividend / divisor;
    const auto remainder = dividend % divisor;
    const bool quotientOverflow = signedOperation ? quotient < -32768 || quotient > 32767 : quotient > 65535;
    if (quotientOverflow) {
        state_.sr = static_cast<std::uint16_t>((state_.sr & ~carry) | overflow);
    } else {
        destination = (static_cast<std::uint32_t>(remainder) << 16) | (static_cast<std::uint32_t>(quotient) & 0xffff);
        setLogicalFlags(destination, Size::word);
    }
    unsigned cycles{};
    if (signedOperation) {
        const auto magnitude = static_cast<unsigned>(quotient < 0 ? -quotient : quotient);
        if (magnitude >= 0x10000) {
            cycles = dividend < 0 ? 18 : 16;
        } else {
            cycles = 150 + (dividend < 0 ? 4 : 0);
            cycles += (dividend < 0) != (divisor < 0) ? 2 : 0;
            cycles -= 2 * std::popcount(magnitude >> 1);
        }
    } else if (quotientOverflow) {
        cycles = 10;
    } else {
        // The first fifteen restoring division decisions have variable costs.
        cycles = 76;
        auto partial = static_cast<std::uint32_t>(dividend) >> 16;
        for (unsigned bit = 15; bit != 0; --bit) {
            const bool carryOut = partial >= 0x8000;
            partial = 2 * partial + ((static_cast<std::uint32_t>(dividend) >> bit) & 1);
            const bool subtract = partial >= operand;
            if (!carryOut) {
                cycles += subtract ? 2 : 4;
            }
            if (subtract) {
                partial -= operand;
            }
        }
    }
    return {StepStatus::executed, cycles + access, opcode};
}

StepResult M68000::executeShift(std::uint16_t opcode)
{
    const unsigned mode = (opcode >> 3) & 7;
    const unsigned reg = opcode & 7;
    const unsigned sizeCode = (opcode >> 6) & 3;
    const bool memory = sizeCode == 3;
    const auto size = memory ? Size::word : encodedSize(sizeCode);
    const unsigned kind = memory ? (opcode >> 9) & 3 : (opcode >> 3) & 3;
    const bool left = (opcode & 0x0100) != 0;
    const unsigned counter = (opcode >> 9) & 7;
    const unsigned count = memory ? 1 : (opcode & 0x20) ? state_.d[counter] & 63 : counter ? counter : 8;
    const auto bits = mask(size);
    const auto sign = (bits >> 1) + 1;
    auto target = resolve(memory ? mode : 0, reg, size);
    auto value = readOperand(target, size);
    bool x = state_.sr & extendFlag;
    bool c = count == 0 && kind == 2 && x;
    bool v = false;
    for (unsigned step = 0; step < count; ++step) {
        const auto oldSign = value & sign;
        c = left ? oldSign != 0 : (value & 1) != 0;
        const bool rotateIn = kind == 2 ? x : kind == 3 && c;
        if (left) {
            value = ((value << 1) | (rotateIn ? 1u : 0u)) & bits;
            if (kind == 0 && oldSign != (value & sign)) {
                v = true;
            }
        } else {
            value = (value >> 1) | (rotateIn || (kind == 0 && oldSign) ? sign : 0);
        }
        if (kind != 3) {
            x = c;
        }
    }
    setLogicalFlags(value, size);
    state_.sr = static_cast<std::uint16_t>((state_.sr & ~extendFlag) | (x ? extendFlag : 0)
        | (c ? carry : 0) | (v ? overflow : 0));
    writeOperand(target, size, value);
    const auto cycles = memory ? 8 + eaCycles(mode, reg, size)
        : (size == Size::longWord ? 8u : 6u) + 2 * count;
    return {StepStatus::executed, cycles, opcode};
}

}
