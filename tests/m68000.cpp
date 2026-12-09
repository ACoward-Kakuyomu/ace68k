#include "cpu/m68000.h"

#include <cstdlib>
#include <iostream>
#include <map>
#include <string_view>
#include <vector>

using namespace ace68k;

namespace {

struct Transfer {
    std::uint32_t address;
    AccessWidth width;
    FunctionCode function;
    bool write;
    std::uint16_t value;
    bool operator==(const Transfer&) const = default;
};

class TestBus final : public CpuBus {
public:
    std::map<std::uint32_t, std::uint8_t> ram;
    std::vector<Transfer> transfers;
    std::optional<std::uint32_t> rejected;
    std::optional<std::uint8_t> vector;
    unsigned acknowledged{};
    std::size_t transfersAtIack{};
    bool autoVector = true;

    void word(std::uint32_t address, std::uint16_t value)
    {
        ram[address] = static_cast<std::uint8_t>(value >> 8);
        ram[address + 1] = static_cast<std::uint8_t>(value);
    }

    std::optional<std::uint16_t> read(
        std::uint32_t address, AccessWidth width, FunctionCode function) override
    {
        const auto value = width == AccessWidth::word
            ? static_cast<std::uint16_t>((ram[address] << 8) | ram[address + 1])
            : static_cast<std::uint16_t>(ram[address]);
        transfers.push_back({address, width, function, false, value});
        if (rejected == address) {
            return std::nullopt;
        }
        return value;
    }

    bool write(std::uint32_t address, AccessWidth width,
        FunctionCode function, std::uint16_t value) override
    {
        transfers.push_back({address, width, function, true, value});
        if (rejected == address) {
            return false;
        }
        if (width == AccessWidth::word) {
            word(address, value);
        } else {
            ram[address] = static_cast<std::uint8_t>(value);
        }
        return true;
    }

    std::optional<std::uint8_t> acknowledgeInterrupt(unsigned level) override
    {
        acknowledged = level;
        transfersAtIack = transfers.size();
        return autoVector ? CpuBus::acknowledgeInterrupt(level) : vector;
    }
};

void expect(bool condition, std::string_view message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

void resetReadsVectors()
{
    TestBus bus;
    bus.word(0, 0xab12);
    bus.word(2, 0x3456);
    bus.word(4, 0xcd00);
    bus.word(6, 0x1000);
    M68000 cpu(bus);
    cpu.state().sr = 0x801f;
    cpu.reset();
    const auto& state = cpu.state();
    expect(state.ssp == 0xab123456 && state.pc == 0xcd001000, "Reset loads SSP and PC in big-endian order");
    expect((state.sr & 0xa700) == 0x2700 && !state.halted, "Reset enables supervisor mode, masks IRQ and clears trace");
    const auto word = AccessWidth::word;
    const auto program = FunctionCode::supervisorProgram;
    expect(bus.transfers == std::vector<Transfer>{
        {0, word, program, false, 0xab12}, {2, word, program, false, 0x3456},
        {4, word, program, false, 0xcd00}, {6, word, program, false, 0x1000},
        {0x1000, word, program, false, 0}, {0x1002, word, program, false, 0}},
        "Reset reads the vectors and prefetches the first two instruction words");
}

void selectsActiveStack()
{
    CpuState state;
    state.address(7) = 0x1234;
    state.address(6) = 0x5678;
    state.sr = 0x2000;
    state.address(7) = 0x9abc;
    expect(state.address(7) == 0x9abc && state.address(6) == 0x5678, "Supervisor A7 selects SSP");
    state.sr = 0;
    expect(state.address(7) == 0x1234 && state.ssp == 0x9abc, "User A7 selects USP and preserves SSP");
}

void resetStopsOnBusError()
{
    TestBus bus;
    bus.rejected = 2;
    M68000 cpu(bus);
    cpu.reset();
    expect(cpu.state().halted && bus.transfers.size() == 2, "A bus fault during reset halts the CPU");
    bus.rejected.reset();
    cpu.reset();
    expect(!cpu.state().halted, "External reset recovers a halted CPU");
}

void moveAndEffectiveAddresses()
{
    TestBus bus;
    M68000 cpu(bus);
    auto& state = cpu.state();
    state.pc = 0x100;
    state.sr = 0x2013;
    bus.word(0x100, 0x347c); // MOVEA.W #$8000,A2
    bus.word(0x102, 0x8000);
    bus.word(0x104, 0x47fa); // LEA (6,PC),A3
    bus.word(0x106, 6);
    bus.word(0x108, 0x4853); // PEA (A3)
    bus.word(0x10a, 0x763f); // MOVEQ #63,D3
    bus.word(0x10c, 0x3032); // MOVE.W (-1,A2,D3.W),D0
    bus.word(0x10e, 0x30ff);
    state.ssp = 0x200;
    bus.word(0xff803e, 0xabcd);
    const auto executed = StepStatus::executed;
    expect(cpu.step().status == executed && state.a[2] == 0xffff8000 && state.sr == 0x2013,
        "MOVEA.W sign-extends its source and preserves CCR");
    expect(cpu.step().status == executed && state.a[3] == 0x10c,
        "PC-relative LEA uses the address of the extension word");
    expect(cpu.step().status == executed && state.ssp == 0x1fc &&
        bus.ram[0x1fc] == 0 && bus.ram[0x1ff] == 0x0c,
        "PEA pushes the computed address");
    expect(cpu.step().status == executed && state.d[3] == 63 && (state.sr & 0x1f) == 0x10,
        "MOVEQ sets N/Z and clears V/C while preserving X");
    expect(cpu.step().status == executed && state.d[0] == 0xabcd && (state.sr & 0x1f) == 0x18,
        "Indexed MOVE sign-extends the displacement and emits a 24-bit bus address");
}

void moveBusLanesAndOrder()
{
    TestBus bus;
    M68000 cpu(bus);
    auto& state = cpu.state();
    state.pc = 0x300;
    state.usp = 0x501;
    bus.word(0x300, 0x101f); // MOVE.B (A7)+,D0
    bus.word(0x302, 0x1f00); // MOVE.B D0,-(A7)
    bus.word(0x304, 0x2100); // MOVE.L D0,-(A0)
    bus.word(0x306, 0x2210); // MOVE.L (A0),D1
    bus.ram[0x501] = 0x42;
    state.a[0] = 2;
    state.d[0] = 0x12345600;
    const auto executed = StepStatus::executed;
    expect(cpu.step().status == executed && state.usp == 0x503 && state.d[0] == 0x12345642,
        "Byte postincrement uses two for A7 and preserves upper D0");
    expect(bus.transfers[1] == Transfer{0x501, AccessWidth::byte, FunctionCode::userData, false, 0x42},
        "Byte reads preserve the odd byte address");
    expect(cpu.step().status == executed && state.usp == 0x501 && bus.ram[0x501] == 0x42,
        "Byte predecrement uses two for A7");
    bus.transfers.clear();
    expect(cpu.step().status == executed && state.a[0] == 0xfffffffe,
        "Predecrement wraps the full address register");
    std::erase_if(bus.transfers, [](const Transfer& transfer) { return !transfer.write; });
    expect(bus.transfers == std::vector<Transfer>{
        {0, AccessWidth::word, FunctionCode::userData, true, 0x5642},
        {0xfffffe, AccessWidth::word, FunctionCode::userData, true, 0x1234}},
        "Predecrement MOVE.L writes the low word first across the 24-bit boundary");
    expect(cpu.step().status == executed && state.d[1] == 0x12345642,
        "Long reads combine wrapped word addresses in big-endian order");
}

void arithmeticAndLogic()
{
    TestBus bus;
    M68000 cpu(bus);
    auto& state = cpu.state();
    state.pc = 0x100;
    state.d[0] = 0xabcd007f;
    state.d[1] = 1;
    state.a[0] = 0x1000;
    bus.word(0x100, 0xd001); // ADD.B D1,D0
    bus.word(0x102, 0x0400); // SUBI.B #$81,D0
    bus.word(0x104, 0x0081);
    bus.word(0x106, 0xb000); // CMP.B D0,D0
    bus.word(0x108, 0xd0fc); // ADDA.W #$ffff,A0
    bus.word(0x10a, 0xffff);
    bus.word(0x10c, 0x4210); // CLR.B (A0)
    bus.word(0x10e, 0x4600); // NOT.B D0
    bus.ram[0x0fff] = 0x77;
    expect(cpu.step().cycles == 4 && state.d[0] == 0xabcd0080 && (state.sr & 31) == 10,
        "ADD.B detects signed overflow and preserves the rest of D0");
    expect(cpu.step().cycles == 8 && state.d[0] == 0xabcd00ff && (state.sr & 31) == 25,
        "SUBI.B sets unsigned borrow and extend");
    expect(cpu.step().status == StepStatus::executed && (state.sr & 31) == 20,
        "CMP sets flags without modifying X or the destination");
    expect(cpu.step().status == StepStatus::executed && state.a[0] == 0x0fff && (state.sr & 31) == 20,
        "ADDA sign-extends a word without changing CCR");
    bus.transfers.clear();
    expect(cpu.step().status == StepStatus::executed && bus.ram[0x0fff] == 0 &&
        bus.transfers.front() == Transfer{0x0fff, AccessWidth::byte, FunctionCode::userData, false, 0x77},
        "MC68000 CLR reads the original memory operand before writing");
    expect(cpu.step().status == StepStatus::executed && state.d[0] == 0xabcd0000 && (state.sr & 31) == 20,
        "NOT sets Z and preserves X");
}

void controlFlowAndStack()
{
    TestBus bus;
    M68000 cpu(bus);
    auto& state = cpu.state();
    state.pc = 0x100;
    state.usp = 0x1000;
    state.sr = 4;
    bus.word(0x100, 0x6602); // BNE.S $104, not taken
    bus.word(0x102, 0x6104); // BSR.S $108
    bus.word(0x104, 0x57c1); // SEQ D1
    bus.word(0x106, 0x600c); // BRA.S $114
    bus.word(0x108, 0x4e56); // LINK A6,#-4
    bus.word(0x10a, 0xfffc);
    bus.word(0x10c, 0x4e5e); // UNLK A6
    bus.word(0x10e, 0x4e75); // RTS
    bus.word(0x114, 0x51ca); // DBF D2,$114
    bus.word(0x116, 0xfffe);
    state.a[6] = 0xaabbccdd;
    state.d[2] = 0x12340001;
    expect(cpu.step().cycles == 8 && state.pc == 0x102, "Branch not taken consumes the short instruction");
    expect(cpu.step().cycles == 18 && state.pc == 0x108 && state.usp == 0xffc, "BSR pushes the return PC");
    expect(cpu.step().cycles == 16 && state.a[6] == 0xff8 && state.usp == 0xff4, "LINK allocates a frame");
    expect(cpu.step().cycles == 12 && state.a[6] == 0xaabbccdd && state.usp == 0xffc, "UNLK restores the frame");
    expect(cpu.step().cycles == 16 && state.pc == 0x104 && state.usp == 0x1000, "RTS pops the return PC");
    expect(cpu.step().cycles == 6 && state.d[1] == 0xff && state.sr == 4, "Scc writes its condition and preserves CCR");
    expect(cpu.step().cycles == 10 && state.pc == 0x114, "BRA target uses PC after the opcode");
    expect(cpu.step().cycles == 10 && state.pc == 0x114 && state.d[2] == 0x12340000, "DBcc branches while the counter runs");
    expect(cpu.step().cycles == 14 && state.pc == 0x118 && state.d[2] == 0x1234ffff, "DBcc exits after word wrap");
}

void extendedInstructions()
{
    TestBus bus;
    M68000 cpu(bus);
    auto& state = cpu.state();
    state.pc = 0x100;
    state.sr = 0x14;
    state.d[0] = 0x000000ff;
    state.d[2] = 0x12345678;
    state.a[0] = 0x200;
    state.a[1] = 0x300;
    bus.word(0x100, 0xd101); // ADDX.B D1,D0
    bus.word(0x102, 0xe318); // ROL.B #1,D0
    bus.word(0x104, 0x08c0); // BSET #0,D0
    bus.word(0x106, 0);
    bus.word(0x108, 0x0548); // MOVEP.L (0,A0),D2
    bus.word(0x10a, 0);
    bus.word(0x10c, 0x48e1); // MOVEM.L D0/D2,-(A1)
    bus.word(0x10e, 0xa000);
    bus.word(0x110, 0xc0fc); // MULU.W #6,D0
    bus.word(0x112, 6);
    bus.word(0x114, 0x80fc); // DIVU.W #4,D0
    bus.word(0x116, 4);
    bus.word(0x118, 0xc101); // ABCD D1,D0
    bus.word(0x11a, 0x4ad0); // TAS (A0)
    bus.ram[0x200] = 0x11;
    bus.ram[0x202] = 0x22;
    bus.ram[0x204] = 0x33;
    bus.ram[0x206] = 0x44;
    expect(cpu.step().status == StepStatus::executed && state.d[0] == 0 && (state.sr & 31) == 21,
        "ADDX consumes X and preserves cumulative Z on a zero result");
    expect(cpu.step().cycles == 8 && state.d[0] == 0 && (state.sr & 31) == 20,
        "ROL sets C from the shifted bit and preserves X");
    expect(cpu.step().status == StepStatus::executed && state.d[0] == 1 && (state.sr & 4),
        "BSET sets Z from the previous bit");
    expect(cpu.step().cycles == 24 && state.d[2] == 0x11223344, "MOVEP.L gathers bytes on one lane");
    expect(cpu.step().status == StepStatus::executed && state.a[1] == 0x2f8 &&
        bus.ram[0x2fb] == 1 && bus.ram[0x2fc] == 0x11,
        "MOVEM predecrement reverses the register mask and stores ordered long values");
    expect(cpu.step().status == StepStatus::executed && state.d[0] == 6, "MULU produces a long result");
    expect(cpu.step().status == StepStatus::executed && state.d[0] == 0x00020001,
        "DIVU packs remainder above quotient");
    state.d[0] = 0x99;
    state.d[1] = 0x01;
    state.sr &= 0xffef;
    expect(cpu.step().status == StepStatus::executed && state.d[0] == 0 && (state.sr & 0x11) == 0x11,
        "ABCD corrects the decimal sum and sets carry/extend");
    expect(cpu.step().status == StepStatus::executed && bus.ram[0x200] == 0x91 && !(state.sr & 8),
        "TAS tests the original byte and sets bit seven");
}

void exceptionsAndInterrupts()
{
    TestBus bus;
    M68000 cpu(bus);
    auto& state = cpu.state();
    state.pc = 0x100;
    state.usp = 0x800;
    state.ssp = 0x900;
    bus.word(0x100, 0x4e43); // TRAP #3
    bus.word(35 * 4 + 2, 0x200);
    bus.word(0x200, 0x4e73); // RTE
    bus.word(0x102, 0x4e72); // STOP in user mode
    bus.word(8 * 4 + 2, 0x220);
    bus.word(0x220, 0x4e72); // STOP #$2700
    bus.word(0x222, 0x2700);
    bus.word(31 * 4 + 2, 0x240);
    bus.word(0x240, 0x4e73); // RTE
    bus.word(0x224, 0x4e71);
    expect(cpu.step().cycles == 34 && state.pc == 0x200 && state.ssp == 0x8fa && state.usp == 0x800,
        "TRAP switches to SSP and vectors through the trap table");
    expect(bus.ram[0x8fa] == 0 && bus.ram[0x8ff] == 2, "TRAP stacks original SR and next PC");
    expect(cpu.step().cycles == 20 && state.pc == 0x102 && state.sr == 0 && state.ssp == 0x900,
        "RTE pops the supervisor frame before restoring user mode");
    expect(cpu.step().status == StepStatus::exception && state.pc == 0x220 && bus.ram[0x8ff] == 2,
        "User STOP raises privilege violation and stacks the offending PC");
    expect(cpu.step().cycles == 4 && state.stopped, "Supervisor STOP loads SR and suspends execution");
    cpu.setInterruptLevel(6);
    expect(cpu.step().status == StepStatus::stopped, "A masked interrupt leaves STOP active");
    cpu.setInterruptLevel(7);
    expect(cpu.step().cycles == 44 && state.pc == 0x240 && !state.stopped,
        "A rising level 7 takes its autovector despite mask seven");
    expect(cpu.step().cycles == 20 && state.pc == 0x224, "RTE restores the PC after STOP");
    expect(cpu.step().cycles == 4 && state.pc == 0x226, "A held level 7 is not a second rising edge");

    cpu.setInterruptLevel(0);
    state.sr = 0x2000;
    bus.autoVector = false;
    bus.vector = 64;
    bus.word(64 * 4, 0);
    bus.word(64 * 4 + 2, 0x260);
    cpu.setInterruptLevel(2);
    const auto beforeIack = bus.transfers.size();
    expect(cpu.step().status == StepStatus::exception && state.pc == 0x260 && bus.acknowledged == 2,
        "IACK can return a device vector");
    expect(bus.transfersAtIack == beforeIack + 1
        && bus.transfers[beforeIack].write && bus.transfers[beforeIack].address == state.ssp + 4,
        "IACK follows the stacked PC low word and precedes the remaining frame writes");
    bus.vector.reset();
    bus.word(24 * 4 + 2, 0x280);
    cpu.setInterruptLevel(3);
    expect(cpu.step().status == StepStatus::exception && state.pc == 0x280 && bus.acknowledged == 3,
        "An unacknowledged request takes the spurious vector");
}

void conditionalTrap()
{
    TestBus bus;
    M68000 cpu(bus);
    auto& state = cpu.state();
    state.pc = 0x100;
    state.sr = 0x2000;
    state.ssp = 0x900;
    bus.word(0x100, 0x4e76);
    bus.word(0x102, 0x4e76);
    bus.word(7 * 4 + 2, 0x200);
    expect(cpu.step().cycles == 4 && state.pc == 0x102 && state.ssp == 0x900,
        "TRAPV continues when V is clear");
    state.sr |= 2;
    expect(cpu.step().cycles == 34 && state.pc == 0x200 && state.ssp == 0x8fa
        && bus.ram[0x8ff] == 4, "TRAPV with V set takes vector 7 and stacks the next PC");
}

void accessExceptions()
{
    TestBus bus;
    M68000 cpu(bus);
    auto& state = cpu.state();
    state.pc = 0x100;
    state.ssp = 0x900;
    state.a[0] = 0x301;
    bus.word(0x100, 0x3010); // MOVE.W (A0),D0
    bus.word(3 * 4 + 2, 0x200);
    bus.word(2 * 4 + 2, 0x220);
    expect(cpu.step().cycles == 50 && state.pc == 0x200 && state.ssp == 0x8f2,
        "An odd word access raises address error and constructs the seven-word frame");
    expect(bus.ram[0x8f3] == 0x11 && bus.ram[0x8f6] == 3 && bus.ram[0x8f7] == 1
        && bus.ram[0x8f8] == 0x30 && bus.ram[0x8f9] == 0x10,
        "Fault frame records access status, fault address and instruction word");
    state.pc = 0x100;
    state.a[0] = 0x300;
    bus.rejected = 0x300;
    expect(cpu.step().cycles == 50 && state.pc == 0x220, "Rejected bus transfer takes the bus-error vector");
    state.pc = 0x100;
    state.ssp = 0x901;
    expect(cpu.step().status == StepStatus::halted && state.halted, "A second fault stacking bus error halts the CPU");
}

void instructionPrefetchAndTrace()
{
    TestBus bus;
    M68000 cpu(bus);
    auto& state = cpu.state();
    state.pc = 0x100;
    state.sr = 0xa000;
    state.ssp = 0x900;
    bus.word(0x100, 0x4e71);
    bus.word(0x102, 0x7205);
    bus.word(0x104, 0x4e71);
    bus.word(9 * 4 + 2, 0x300);
    bus.word(0x300, 0x4e73);
    expect(cpu.step().cycles == 4 && state.pc == 0x102, "Instruction completes before the trace boundary");
    cpu.setInterruptLevel(7);
    expect(cpu.step().cycles == 34 && state.pc == 0x300, "Pending trace is higher priority than interrupt");

    TestBus otherBus;
    M68000 otherCpu(otherBus);
    otherCpu.state().pc = 0x100;
    otherBus.word(0x100, 0x4e71);
    otherBus.word(0x102, 0x7205);
    otherBus.word(0x104, 0x4e71);
    expect(otherCpu.step().status == StepStatus::executed, "NOP completes before the next instruction");
    otherBus.word(0x102, 0x7206);
    expect(otherCpu.step().status == StepStatus::executed && otherCpu.state().d[1] == 5,
        "A bus write does not change the prefetched next instruction");
}

void classifyOpcodes()
{
    constexpr auto instruction = OpcodeClass::instruction;
    constexpr auto illegal = OpcodeClass::illegal;
    expect(M68000::classify(0x1040) == illegal, "MOVE.B to address register is illegal");
    expect(M68000::classify(0x4afc) == illegal && M68000::classify(0x42c0) == illegal,
        "ILLEGAL and the later MOVE from CCR encoding are illegal on MC68000");
    expect(M68000::classify(0x4e74) == illegal && M68000::classify(0x4e73) == instruction,
        "RTD and RTE use distinct processor availability");
    expect(M68000::classify(0xe8d0) == illegal, "68020 bit-field encoding is illegal");
    std::array<unsigned, 4> count{};
    for (unsigned word = 0; word <= 0xffff; ++word) {
        const auto opcode = static_cast<std::uint16_t>(word);
        const auto classification = M68000::classify(opcode);
        ++count[static_cast<unsigned>(classification)];
        if (classification != instruction) {
            continue;
        }
        TestBus bus;
        M68000 cpu(bus);
        cpu.state().sr = 0x2000;
        cpu.state().pc = 0x10000;
        cpu.state().ssp = 0x20000;
        bus.word(0x10000, opcode);
        const auto outcome = cpu.step();
        if (outcome.status == StepStatus::unimplemented) {
            std::cerr << "Missing implementation for opcode " << std::hex << opcode << '\n';
            std::exit(EXIT_FAILURE);
        }
    }
    expect(count[static_cast<unsigned>(OpcodeClass::lineA)] == 4096, "All line-A opcodes have their own class");
    expect(count[static_cast<unsigned>(OpcodeClass::lineF)] == 4096, "All line-F opcodes have their own class");
    std::cout << "MC68000 opcode counts: " << count[0] << " legal, " << count[1] << " illegal, "
        << count[2] << " line-A, " << count[3] << " line-F\n";
}

void divisionTiming()
{
    TestBus bus;
    M68000 cpu(bus);
    cpu.state().pc = 0x100;
    bus.word(0x100, 0x80c1); // DIVU D1,D0
    bus.word(0x102, 0x81c1); // DIVS D1,D0
    bus.word(0x104, 0x80c1);
    cpu.state().d[0] = 0x51929f83;
    cpu.state().d[1] = 47213;
    expect(cpu.step().cycles == 110 && cpu.state().d[0] == 0x0164713b,
        "DIVU timing follows the successive remainder paths");
    cpu.state().d[0] = static_cast<std::uint32_t>(-12345);
    cpu.state().d[1] = 3;
    expect(cpu.step().cycles == 150 && cpu.state().d[0] == 0x0000efed,
        "DIVS timing includes signs and absolute quotient bit decisions");
    cpu.state().d[0] = 0x12340000;
    cpu.state().d[1] = 5;
    expect(cpu.step().cycles == 10 && cpu.state().d[0] == 0x12340000 && (cpu.state().sr & 2),
        "DIVU detects an oversized quotient before the division loop");
}

}

int main(int argc, char** argv)
{
    if (argc == 2 && std::string_view(argv[1]) == "arithmetic") {
        arithmeticAndLogic();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "control") {
        controlFlowAndStack();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "extended") {
        extendedInstructions();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "exceptions") {
        exceptionsAndInterrupts();
        accessExceptions();
        conditionalTrap();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "prefetch") {
        instructionPrefetchAndTrace();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "decode") {
        classifyOpcodes();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "division") {
        divisionTiming();
        return 0;
    }
    resetReadsVectors();
    selectsActiveStack();
    resetStopsOnBusError();
    moveAndEffectiveAddresses();
    moveBusLanesAndOrder();
}
