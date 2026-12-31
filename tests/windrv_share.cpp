#define NOMINMAX
#include <windows.h>
#include "machine/windrv_share.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace fs = std::filesystem;
void expect(bool ok, const char* what)
{
    if (!ok) throw std::runtime_error(what);
}

int main(int argc, char** argv)
try {
    expect(argc == 2, "Missing test directory");
    const auto root = fs::path(argv[1]) / "windrv-ctest";
    expect(fs::create_directories(root), "Test folder already exists");
    fs::create_directory(root / "SUB");
    struct Cleanup {
        fs::path dir;
        ~Cleanup()
        {
            std::error_code ec;
            for (auto file : {L"NEW.TXT", L"REN.TXT", L"TEMP"}) fs::remove(dir / "SUB" / file, ec);
            for (auto file : {L"AAA.TXT", L"B.TXT", L"LINK.TXT", L"LONG.EXTENSION", L"\u8868.TXT"})
                fs::remove(dir / "SUB" / file, ec);
            fs::remove(dir / "SUB", ec);
            fs::remove(dir, ec);
        }
    } cleanup{root};
    expect(ace68k::WindrvShare::available(root.lexically_normal())
        && !ace68k::WindrvShare::available(root.root_path())
        && !ace68k::WindrvShare::available(root / "missing"), "Require an existing local subfolder");
    std::ofstream(root / "SUB/AAA.TXT") << "abcdef";
    std::ofstream(root / "SUB/B.TXT") << "second";
    std::ofstream(root / L"SUB/\u8868.TXT") << "sjis";
    std::ofstream(root / "SUB/LONG.EXTENSION") << "hidden";
    fs::create_hard_link(root / "SUB/LONG.EXTENSION", root / "SUB/LINK.TXT");
    ace68k::WindrvShare share(root);
    std::array<std::uint8_t, 4096> ram{};
    auto* h = ram.data();
    auto* ns = h + 256;
    auto* info = h + 512;
    auto* fcb = h + 768;
    const auto set = [](auto* p, unsigned n) {
        for (int i = 3; i >= 0; --i) { p[i] = n & 255; n >>= 8; }
    };
    const auto call = [&](int op, unsigned arg = 0, unsigned target = 256, unsigned key = 768) {
        h[2] = op;
        set(h + 14, target);
        set(h + 18, arg);
        set(h + 22, key);
        expect(share.execute(ram, h) == 0, "Unexpected device error");
        return static_cast<int32_t>((uint32_t{h[18]} << 24) | (h[19] << 16) | (h[20] << 8) | h[21]);
    };
    const auto name = [&](std::string_view base) {
        std::fill_n(ns + 67, 8, ' ');
        std::copy(base.begin(), base.end(), ns + 67);
        std::copy_n("TXT", 3, ns + 75);
    };
    std::copy_n("\tSUB\t", 5, ns + 2);
    expect(call(0x41) == 0, "Directory exists");
    name("AAA");
    info[0] = 0x10;
    expect(call(0x47, 512) < 0, "Directory-only search excludes files");
    name("????????");
    info[0] = 0x20;
    expect(call(0x47, 512) == 0 && info[30] == 'A' && info[29] == 6, "Sorted FILES with size");
    ram[1280] = 0x20;
    expect(call(0x47, 1280) == 0 && ram[1310] == 'A', "Second search starts independently");
    expect(call(0x48, 512) == 0 && info[30] == 'B', "NFILES");
    expect(call(0x48, 512) == 0 && info[30] == 0x95 && info[31] == 0x5c, "CP932 trail byte");
    expect(call(0x48, 512) < 0, "Unrepresentable names and multiple hard links are excluded");
    expect(call(0x48, 1280) == 0 && ram[1310] == 'B', "First search does not consume second search");
    expect(call(0x47, 512) == 0 && info[30] == 'A', "Restart search");
    fs::create_hard_link(root / "SUB/B.TXT", root / "SUB/NEW.TXT");
    info[0] = 0x10;
    expect(call(0x48, 512) == 0 && info[30] == 0x95, "Skip a newly hard-linked candidate, keep FILES mask");
    fs::remove(root / "SUB/NEW.TXT");
    info[0] = 0x20;
    expect(call(0x47, 512) == 0 && info[30] == 'A', "New search sees restored file");
    std::ofstream(root / "SUB/NEW.TXT") << "later";
    expect(call(0x48, 512) == 0 && info[30] == 'B' && call(0x48, 512) == 0 && info[30] == 0x95
        && call(0x48, 512) == -18, "NFILES keeps the original candidate list");
    fs::remove(root / "SUB/NEW.TXT");
    name("aaa");
    expect(call(0x4a) == 0 && fcb[67] == 6, "Read-only open");
    expect(call(0x4f) != 0 && h[18] == fcb[60] && h[19] == fcb[61]
        && h[20] == fcb[58] && h[21] == fcb[59], "FILEDATE returns date before time");
    h[2] = 0x4f;
    expect(share.execute(ram, h) == 0x700d, "Timestamp update denied");
    h[2] = 0x46;
    expect(share.execute(ram, h) == 0x700d, "Attribute update denied");
    h[2] = 0x4a;
    fcb[15] = 2;
    expect(share.execute(ram, h) == 0x700d, "Read-write open denied");
    fcb[15] = 0;
    name("\x95\x5c");
    expect(call(0x4a, 0, 256, 1024) == 0, "Second FCB");
    expect(call(0x4c, 3, 1536) == 3 && ram[1538] == 'c' && fcb[9] == 3, "Read advances FCB");
    expect(call(0x4c, 8, 1536, 1024) == 4 && ram[1536] == 's', "Independent read");
    h[13] = 2;
    expect(call(0x4e, -2) == 4 && call(0x4c, 8, 1536) == 2 && ram[1536] == 'e'
        && call(0x4c, 8, 1536) == 0, "End-relative seek and EOF");
    h[13] = 0;
    expect(call(0x4e, 1) == 1, "Absolute seek");
    h[13] = 1;
    expect(call(0x4e, 2) == 3 && call(0x4e, -4) < 0 && fcb[9] == 3, "Relative seek and invalid offset");
    h[13] = 0;
    expect(call(0x4e, 1) == 1 && call(0x4c, 20, 4090) < 0 && fcb[9] == 1, "RAM boundary");
    expect(call(0x4b) == 0 && call(0x4c, 1, 1536) < 0, "Closed FCB");
    name("LINK");
    expect(call(0x4a) < 0, "Multiple hard links cannot be opened");
    std::copy_n("\t..\t\0", 5, ns + 2);
    expect(call(0x41) < 0, "No parent traversal");
    for (auto op : {0x42, 0x43, 0x44, 0x45, 0x49, 0x4d, 0x54}) {
        h[2] = op;
        expect(share.execute(ram, h) == 0x700d, "Mutation rejected");
    }
    share.reset();
    expect(call(0x4c, 1, 1536, 1024) < 0, "Reset drops handles");
    expect(call(0x48, 1280) < 0, "Reset drops searches");

    share = ace68k::WindrvShare(root, true);
    std::copy_n("\tSUB\t\0", 6, ns + 2);
    name("TEMP");
    std::fill_n(ns + 75, 3, ' ');
    expect(call(0x42) == 0 && fs::is_directory(root / "SUB/TEMP"), "Create directory");
    expect(call(0x43) == 0 && !fs::exists(root / "SUB/TEMP"), "Remove empty directory");
    name("NEW");
    const auto file = root / "SUB/NEW.TXT";
    expect(call(0x49, 0, 256, 4080) < 0 && !fs::exists(file), "Check FCB before creating");
    fcb[15] = 2;
    expect(call(0x49) == 0 && fs::exists(file), "NEWFILE creates a file");
    std::copy_n("abcdef", 6, ram.data() + 1536);
    expect(call(0x4d, 6, 1536) == 6 && fcb[9] == 6 && fcb[67] == 6 && call(0x56) == 0,
        "Write, advance, resize and flush");
    expect(call(0x4e, 2) == 2 && call(0x4d, 0, 0) == 0 && fcb[67] == 2, "Zero write truncates");
    expect(call(0x4f, 0x58216000) == 0 && call(0x4b) == 0 && fs::file_size(file) == 2,
        "Close truncated file");
    expect(call(0x49) < 0 && fs::file_size(file) == 2, "NEWFILE preserves existing data");
    fcb[15] = 0;
    expect(call(0x4a) == 0 && call(0x4f) == 0x58216000, "Timestamp survives reopen");
    fcb[15] = 2;
    expect(call(0x4d, 1, 1536) < 0 && call(0x4b) == 0, "FCB cannot upgrade read access");
    const auto lock = CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    expect(lock != INVALID_HANDLE_VALUE, "Acquire exclusive Windows handle");
    const int conflict = call(0x49, 1);
    CloseHandle(lock);
    expect(conflict < 0 && fs::file_size(file) == 2, "Sharing violation preserves file");
    expect(call(0x49, 1) == 0 && fcb[67] == 0 && call(0x4d, 3, 1536) == 3 && call(0x4b) == 0,
        "CREATE replaces contents");
    h[13] = 1;
    expect((call(0x46) & 1) && call(0x49, 1) < 0 && fs::file_size(file) == 3, "Read-only attribute");
    h[13] = 0;
    expect(call(0x46) == 0, "Clear attribute");
    auto* dst = ram.data() + 2048;
    std::copy_n(ns, 88, dst);
    std::copy_n("AAA", 3, dst + 67);
    expect(call(0x44, 2048) < 0 && fs::file_size(file) == 3, "Rename never replaces");
    std::copy_n("REN", 3, dst + 67);
    expect(call(0x44, 2048) == 0 && !fs::exists(file), "Rename");
    share = ace68k::WindrvShare(root, true);
    name("REN");
    expect(call(0x4a) == 0 && call(0x4c, 4, 1600) == 3 && ram[1602] == 'c'
        && call(0x4b) == 0 && call(0x45) == 0 && !fs::exists(root / "SUB/REN.TXT"),
        "Reopen after restart, read and delete");
    for (auto bad : {"LINK", "NUL", "a:b", "..\\X", "A/B", "?"}) {
        name(bad);
        expect(call(0x49, 1) < 0, "Refuse unsafe target");
    }
    expect(fs::file_size(root / "SUB/LINK.TXT") == 6, "No truncation through a hard link");
    name("NEW");
    std::copy_n("\t..\t\0", 5, ns + 2);
    expect(call(0x49, 1) < 0, "Reject parent traversal on create");
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
