#pragma once

#include <array>
#include <cstdint>
#include <optional>

namespace ace68k {

enum class AccessWidth { byte, word };
enum class FunctionCode : std::uint8_t {
    userData = 1, userProgram = 2, supervisorData = 5, supervisorProgram = 6, cpuSpace = 7
};
enum class StepStatus { executed, exception, stopped, halted, unimplemented };
enum class OpcodeClass { instruction, illegal, lineA, lineF };

struct StepResult {
    StepStatus status;
    unsigned cycles;
    std::uint16_t opcode;
};

class CpuBus {
public:
    virtual ~CpuBus() = default;
    virtual std::optional<std::uint16_t> read(
        std::uint32_t address, AccessWidth width, FunctionCode function) = 0;
    virtual bool write(std::uint32_t address, AccessWidth width,
        FunctionCode function, std::uint16_t value) = 0;
    // The default is autovectoring. No vector signifies a spurious interrupt.
    virtual std::optional<std::uint8_t> acknowledgeInterrupt(unsigned level);
    virtual void resetDevices() {}
};

struct CpuState {
    std::array<std::uint32_t, 8> d{};
    std::array<std::uint32_t, 7> a{};
    std::uint32_t usp{};
    std::uint32_t ssp{};
    std::uint32_t pc{};
    std::uint16_t sr{};
    bool halted{};
    bool stopped{};
    bool tracePending{};
    std::array<std::uint16_t, 2> prefetch{};
    std::uint32_t prefetchAddress{};
    unsigned prefetched{};

    std::uint32_t& address(unsigned index);
    const std::uint32_t& address(unsigned index) const;
};

class M68000 {
public:
    explicit M68000(CpuBus& bus) : bus_(bus) {}
    void reset();
    StepResult step();
    void setInterruptLevel(unsigned level);
    static OpcodeClass classify(std::uint16_t opcode);
    CpuState& state() { return state_; }
    const CpuState& state() const { return state_; }

private:
    enum class Size : unsigned { byte = 1, word = 2, longWord = 4 };
    enum class Alu { add, subtract, compare, bitAnd, bitOr, bitXor };
    enum class Operand { dataRegister, addressRegister, memory, immediate };
    struct EffectiveAddress {
        Operand kind;
        unsigned reg;
        std::uint32_t value{};
        unsigned postincrement{};
        bool predecrement{};
        bool program{};
        bool read{};
    };
    struct AccessFault {
        std::uint32_t address;
        FunctionCode function;
        bool write;
        bool alignment;
    };
    struct InstructionException {
        unsigned vector;
        unsigned cycles;
        bool restart{};
    };

    std::uint16_t read(std::uint32_t address, AccessWidth width, FunctionCode function);
    std::uint32_t readLong(std::uint32_t address, FunctionCode function);
    void write(std::uint32_t address, AccessWidth width, FunctionCode function, std::uint16_t value);
    void writeLong(std::uint32_t address, FunctionCode function, std::uint32_t value, bool lowFirst);
    FunctionCode programFunction() const;
    FunctionCode dataFunction() const;
    std::uint16_t fetch(bool advancePrefetch = true);
    void fetchAhead();
    void fillPrefetch();
    std::uint32_t indexed(std::uint32_t base);
    EffectiveAddress resolve(unsigned mode, unsigned reg, Size size);
    std::uint32_t readOperand(EffectiveAddress& address, Size size);
    void writeOperand(EffectiveAddress& address, Size size, std::uint32_t value);
    void increment(EffectiveAddress& address);
    void pushLong(std::uint32_t value);
    std::uint16_t popWord();
    std::uint32_t popLong();
    void setLogicalFlags(std::uint32_t value, Size size);
    std::uint32_t calculate(Alu operation, std::uint32_t target, std::uint32_t source,
        Size size, bool withExtend = false);
    bool condition(unsigned code) const;
    StepResult execute(std::uint16_t opcode);
    StepResult executeArithmetic(std::uint16_t opcode);
    StepResult executeControl(std::uint16_t opcode);
    StepResult executeExtended(std::uint16_t opcode);
    StepResult executeSystem(std::uint16_t opcode);
    StepResult executeShift(std::uint16_t opcode);
    StepResult executeMovem(std::uint16_t opcode, Size size);
    StepResult executeMulDiv(std::uint16_t opcode, bool multiply);
    std::uint32_t decimal(std::uint32_t target, std::uint32_t source, bool subtract);
    void enterException(unsigned vector, std::uint32_t savedPc, unsigned level = 0,
        const AccessFault* access = nullptr, std::uint16_t opcode = 0, bool wasEntering = false);
    void requireSupervisor() const;
    static Size encodedSize(unsigned code);
    static unsigned eaCycles(unsigned mode, unsigned reg, Size size);
    static std::uint32_t mask(Size size);
    static std::uint32_t extend(std::uint32_t value, Size size);

    CpuBus& bus_;
    CpuState state_;
    unsigned interruptLevel_{};
    bool pendingLevelSeven_{};
};

}
