#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace ace68k {

class WindrvShare {
public:
    explicit WindrvShare(const std::filesystem::path& root, bool writable = false)
        : root_(root.lexically_normal()), writable_(writable) {}
    static bool available(const std::filesystem::path& root);
    void reset();
    // The bus has checked the 26-byte remote request and the unit number.
    unsigned execute(std::span<std::uint8_t> ram, std::uint8_t* header);

private:
    struct Close { void operator()(void* file) const; };
    using Handle = std::unique_ptr<void, Close>;
    struct OpenFile {
        Handle handle;
        bool writable;
    };
    struct Search {
        std::vector<std::filesystem::path> candidates;
        unsigned attributes{};
        std::size_t next{};
    };
    std::filesystem::path root_;
    bool writable_;
    std::map<unsigned, Search> searches_;
    std::map<unsigned, OpenFile> files_;
};

}
