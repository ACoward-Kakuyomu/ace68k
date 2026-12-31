#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "machine/windrv_share.h"
#include <algorithm>

namespace ace68k {
void WindrvShare::Close::operator()(void* file) const { CloseHandle(file); }

void WindrvShare::reset()
{
    searches_.clear();
    files_.clear();
}

namespace {
namespace fs = std::filesystem;
using Byte = std::uint8_t;

unsigned readLong(const Byte* p)
{
    return (unsigned{p[0]} << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

void putWord(Byte* p, unsigned n)
{
    p[0] = static_cast<Byte>(n >> 8);
    p[1] = static_cast<Byte>(n);
}

void putLong(Byte* p, unsigned n)
{
    putWord(p, n >> 16);
    putWord(p + 2, n);
}

// Use the same name restrictions for enumeration and new leaf names.
std::string guestName(const std::wstring& name)
{
    if (name.empty() || name.back() == '.' || name.find_first_of(L" :*?\\/<>\"|") != name.npos
        || std::ranges::any_of(name, [](wchar_t c) { return c < 32; })) return {};
    const auto dot = name.find(L'.');
    if (dot == 0 || dot != name.rfind(L'.')) return {};
    auto base = name.substr(0, dot);
    for (auto& c : base) if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
    if (base == L"CON" || base == L"AUX" || base == L"PRN" || base == L"NUL"
        || base == L"CONIN$" || base == L"CONOUT$"
        || (base.size() == 4 && (base.starts_with(L"COM") || base.starts_with(L"LPT"))
            && base[3] >= '0' && base[3] <= '9')) return {};
    char bytes[23];
    const int length = WideCharToMultiByte(932, WC_NO_BEST_FIT_CHARS, name.c_str(), -1, bytes, 23, nullptr, nullptr);
    wchar_t back[23];
    if (!length || !MultiByteToWideChar(932, MB_ERR_INVALID_CHARS, bytes, length, back, 23) || name != back) return {};
    std::string result(bytes);
    const auto ext = result.find('.');
    if (std::min(ext, result.size()) > 18 || (ext != result.npos && result.size() - ext > 4)) return {};
    return result;
}

std::string folded(std::string name)
{
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (IsDBCSLeadByteEx(932, static_cast<Byte>(name[i]))) ++i;
        else if (name[i] >= 'a' && name[i] <= 'z') name[i] -= 'a' - 'A';
    }
    return name;
}

std::string field(const Byte* p, unsigned width)
{
    std::string text(reinterpret_cast<const char*>(p), width);
    if (const auto end = text.find('\0'); end != text.npos) text.resize(end);
    while (!text.empty() && text.back() == ' ') text.pop_back();
    return text;
}

bool matches(std::string_view pattern, std::string_view name)
{
    for (unsigned i = 0; i < pattern.size(); ++i) {
        if (pattern[i] != '?' && (i >= name.size() || pattern[i] != name[i])) return false;
    }
    return name.size() <= pattern.size() || pattern == "????????";
}

std::string filename(const Byte* ns)
{
    auto base = field(ns + 67, 8) + field(ns + 78, 10);
    const auto ext = field(ns + 75, 3);
    if (!ext.empty()) base += "." + ext;
    return base;
}

fs::path newPath(const fs::path& dir, const std::string& leaf)
{
    wchar_t name[23];
    if (dir.empty() || leaf.empty() || !MultiByteToWideChar(932, MB_ERR_INVALID_CHARS,
        leaf.c_str(), -1, name, 23) || guestName(name) != leaf) return {};
    return dir / name;
}

constexpr int hostError(DWORD error)
{
    switch (error) {
    case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: return -23;
    case ERROR_FILE_EXISTS: case ERROR_ALREADY_EXISTS: return -80;
    case ERROR_FILE_NOT_FOUND: return -2;
    case ERROR_PATH_NOT_FOUND: return -3;
    case ERROR_DIR_NOT_EMPTY: return -21;
    default: return -5;
    }
}
static_assert(hostError(ERROR_DISK_FULL) == -23 && hostError(ERROR_HANDLE_DISK_FULL) == -23);

unsigned fileStamp(const FILETIME& modified)
{
    WORD date{}, time{};
    FILETIME local{};
    if (FileTimeToLocalFileTime(&modified, &local))
        FileTimeToDosDateTime(&local, &date, &time);
    return (unsigned{time} << 16) | date;
}

unsigned guestAttributes(DWORD attributes, bool writable)
{
    return (attributes & FILE_ATTRIBUTE_DIRECTORY) ? 0x10 : (attributes & 7) | (writable ? 0x20 : 0x21);
}

bool safeHandle(HANDLE file, const fs::path& path, bool directory, BY_HANDLE_FILE_INFORMATION& info)
{
    if (!GetFileInformationByHandle(file, &info)
        || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        || bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory
        || (!directory && (info.nNumberOfLinks != 1 || info.nFileSizeHigh || info.nFileSizeLow > INT32_MAX))) return false;
    const auto expected = L"\\\\?\\" + path.native();
    std::wstring actual(expected.size() + 1, 0);
    return GetFinalPathNameByHandleW(file, actual.data(), static_cast<DWORD>(actual.size()), 0) == expected.size()
        && CompareStringOrdinal(actual.data(), -1, expected.c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool directoryExists(const fs::path& path)
{
    BY_HANDLE_FILE_INFORMATION info{};
    const auto file = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    const bool valid = safeHandle(file, path, true, info);
    CloseHandle(file);
    return valid;
}

// Match exact, round-trippable names, including for parent directories. Never
// interpret a guest-supplied short alias, drive, separator or stream as a path.
using Listing = std::map<std::string, fs::path>;
Listing list(const fs::path& dir)
{
    Listing result;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const auto key = folded(guestName(it->path().filename().native()));
        if (key.empty()) continue;
        auto [entry, inserted] = result.emplace(key, it->path());
        if (!inserted) entry->second.clear();
    }
    if (ec) result.clear();
    return result;
}

fs::path resolveDirectory(fs::path dir, const Byte* ns)
{
    if (!WindrvShare::available(dir)) return {};
    std::string_view path(reinterpret_cast<const char*>(ns + 2), 65);
    const auto end = path.find('\0');
    if (end == path.npos) return {};
    path = path.substr(0, end);
    if (path.starts_with('\t')) path.remove_prefix(1);
    while (!path.empty()) {
        const auto split = path.find('\t');
        auto names = list(dir);
        const auto found = names.find(folded(std::string(path.substr(0, split))));
        if (found == names.end() || found->second.empty() || !directoryExists(found->second)) return {};
        dir = found->second;
        if (split == path.npos) break;
        path.remove_prefix(split + 1);
    }
    return dir;
}
}

bool WindrvShare::available(const fs::path& root)
{
    if (!root.is_absolute() || root.root_name().native().size() != 2 || root == root.root_path()) return false;
    const auto type = GetDriveTypeW(root.root_path().c_str());
    return (type == DRIVE_FIXED || type == DRIVE_REMOVABLE || type == DRIVE_RAMDISK) && directoryExists(root);
}

unsigned WindrvShare::execute(std::span<Byte> ram, Byte* h)
{
    const unsigned op = h[2] & 0x7f;
    const auto address = readLong(h + 14) & 0xffffff;
    const auto arg = readLong(h + 18);
    const auto key = readLong(h + 22) & 0xffffff;
    const auto buffer = [&](unsigned offset, unsigned length) -> Byte* {
        if (!offset || offset >= ram.size() || length > ram.size() - offset) return nullptr;
        return ram.data() + offset;
    };
    const auto finish = [&](unsigned value) {
        putLong(h + 18, value);
        return 0u;
    };
    constexpr unsigned invalid = 0x5003, protectedDisk = 0x700d;
    switch (op) {
    case 0x42: case 0x43: case 0x44: case 0x45: case 0x49: case 0x4d:
        if (!writable_) return protectedDisk;
        break;
    case 0x54: return protectedDisk;
    case 0x46: if (!writable_ && h[13] != 0xff) return protectedDisk; break;
    case 0x4f: if (!writable_ && arg) return protectedDisk; break;
    case 0x56:
        for (const auto& [id, file] : files_) {
            if (file.writable && !FlushFileBuffers(file.handle.get())) return finish(hostError(GetLastError()));
        }
        return finish(0);
    case 0x57: return finish(0);
    case 0x50: {
        auto* cap = buffer(address, 8);
        if (!cap) return finish(-9);
        ULARGE_INTEGER free{};
        if (writable_ && !GetDiskFreeSpaceExW(root_.c_str(), &free, nullptr, nullptr))
            return finish(hostError(GetLastError()));
        const auto clusters = static_cast<unsigned>(std::min(free.QuadPart / 1024, 0xfffeULL));
        putWord(cap, clusters);
        putWord(cap + 2, 0xfffe);
        putWord(cap + 4, 1);
        putWord(cap + 6, 1024);
        return finish(clusters * 1024);
    }
    case 0x51:
        if (h[13] != 0) return finish(-1);
        h[13] = writable_ ? 0x02 : 0x0a;
        return finish(h[13]);
    case 0x52: {
        auto* dpb = buffer(address, 21);
        if (!dpb) return finish(-9);
        std::fill_n(dpb, 16, 0);
        putWord(dpb, 1024);
        putWord(dpb + 12, 0xffff);
        dpb[20] = 0xf3;
        return finish(0);
    }
    case 0x41: case 0x47: case 0x48: case 0x4a: case 0x4b: case 0x4c: case 0x4e: break;
    default: return invalid;
    }

    auto* fcb = buffer(key, 68);
    if (op >= 0x4b && op <= 0x4f) {
        const auto it = files_.find(key);
        if (!fcb || it == files_.end()) return finish(-6);
        const auto file = it->second.handle.get();
        if (op == 0x4b) {
            files_.erase(it);
            return finish(0);
        }
        // FILEDATE returns date:time, while FCB and FILES store time:date.
        if (op == 0x4f) {
            if (arg) {
                FILETIME local{}, utc{};
                if (!DosDateTimeToFileTime(static_cast<WORD>(arg >> 16), static_cast<WORD>(arg), &local)
                    || !LocalFileTimeToFileTime(&local, &utc)) return finish(-14);
                if (!SetFileTime(file, nullptr, nullptr, &utc)) return finish(hostError(GetLastError()));
                putLong(fcb + 58, (arg << 16) | (arg >> 16));
                return finish(0);
            }
            const auto stamp = readLong(fcb + 58);
            return finish((stamp << 16) | (stamp >> 16));
        }
        const auto pos = readLong(fcb + 6);
        if (op == 0x4e) {
            if (h[13] > 2) return finish(-14);
            const std::int64_t base = h[13] == 0 ? 0 : h[13] == 1 ? pos : readLong(fcb + 64);
            const auto next = base + static_cast<std::int32_t>(arg);
            if (next < 0 || next > INT32_MAX) return finish(-25);
            putLong(fcb + 6, static_cast<unsigned>(next));
            return finish(static_cast<unsigned>(next));
        }
        const bool writing = op == 0x4d;
        if (writing && !it->second.writable) return finish(-19);
        if (!writing && !arg) return finish(0);
        auto* data = buffer(address, arg);
        if (arg && !data) return finish(-9);
        if (pos > INT32_MAX || (writing && arg > INT32_MAX - pos)) return finish(-25);
        LARGE_INTEGER offset{};
        offset.QuadPart = pos;
        DWORD count{};
        if (!SetFilePointerEx(file, offset, nullptr, FILE_BEGIN)) return finish(-25);
        if (writing) {
            if (!(arg ? WriteFile(file, data, arg, &count, nullptr) : SetEndOfFile(file)))
                return finish(hostError(GetLastError()));
            putLong(fcb + 64, arg ? std::max<unsigned>(readLong(fcb + 64), pos + count) : pos);
        } else if (!ReadFile(file, data, arg, &count, nullptr)) return finish(-5);
        putLong(fcb + 6, pos + count);
        return finish(count);
    }

    const auto searchKey = arg & 0xffffff;
    auto* info = buffer(searchKey, 53);
    if (op != 0x48) {
        auto* ns = buffer(address, op == 0x41 ? 67 : 88);
        if (!ns) return finish(-9);
        if (op == 0x47) {
            if (!info) return finish(-9);
            searches_.erase(searchKey);
        }
        const bool creating = op == 0x49;
        const bool opening = creating || op == 0x4a;
        if (opening && !fcb) return finish(-9);
        const auto mode = opening ? fcb[15] & 15 : 0;
        if (mode && !writable_) return protectedDisk;
        if (mode > 2 || (creating && arg > 1)) return finish(-14);
        const auto dir = resolveDirectory(root_, ns);
        if (dir.empty()) return finish(-3);
        if (op == 0x41) return finish(0);

        auto names = list(dir);
        const auto leaf = filename(ns);
        const auto query = folded(leaf);
        const auto found = names.find(query);
        if (op == 0x42) {
            if (found != names.end()) return finish(-20);
            const auto target = newPath(dir, leaf);
            if (target.empty()) return finish(-13);
            return finish(CreateDirectoryW(target.c_str(), nullptr) ? 0 : hostError(GetLastError()));
        }
        const bool fresh = creating && found == names.end();
        if (creating && !fresh && !arg) return finish(-80);
        if (op == 0x47) {
            const auto base = folded(field(ns + 67, 8) + field(ns + 78, 10));
            const auto ext = folded(field(ns + 75, 3));
            auto& search = searches_[searchKey];
            search.attributes = info[0];
            for (auto& [name, path] : names) {
                if (path.empty()) continue;
                const std::string_view leafName(name);
                const auto dot = leafName.find('.');
                if (matches(base, leafName.substr(0, dot))
                    && matches(ext, dot == leafName.npos ? "" : leafName.substr(dot + 1)))
                    search.candidates.push_back(std::move(path));
            }
        } else {
            if (!fresh && (found == names.end() || found->second.empty())) return finish(-2);
            const auto path = fresh ? newPath(dir, leaf) : found->second;
            if (path.empty()) return finish(-13);
            const auto attributes = fresh ? 0 : GetFileAttributesW(path.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return finish(-2);
            const bool folder = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            const bool write = creating || (op == 0x4a && mode != 0);
            if ((opening && folder) || (write && (attributes & FILE_ATTRIBUTE_READONLY))) return finish(-5);
            const unsigned attr = guestAttributes(attributes, writable_);
            const auto access = write ? GENERIC_READ | GENERIC_WRITE : opening ? GENERIC_READ : FILE_READ_ATTRIBUTES;
            const auto raw = CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr, fresh ? CREATE_NEW : OPEN_EXISTING,
                FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (raw == INVALID_HANDLE_VALUE) return finish(hostError(GetLastError()));
            Handle file(raw);
            BY_HANDLE_FILE_INFORMATION meta{};
            if (!safeHandle(raw, path, folder, meta)) return finish(-2);
            if (op == 0x43 || op == 0x45) {
                if (folder != (op == 0x43)) return finish(-5);
                file.reset();
                const auto ok = folder ? RemoveDirectoryW(path.c_str()) : DeleteFileW(path.c_str());
                return finish(ok ? 0 : hostError(GetLastError()));
            }
            if (op == 0x44) {
                const auto* dst = buffer(searchKey, 88);
                if (!dst) return finish(-9);
                const auto parent = resolveDirectory(root_, dst);
                const auto target = newPath(parent, filename(dst));
                if (target.empty()) return finish(-13);
                file.reset();
                return finish(MoveFileW(path.c_str(), target.c_str()) ? 0 : hostError(GetLastError()));
            }
            if (op == 0x46) {
                if (h[13] == 0xff) return finish(attr);
                const auto flags = h[13] & 0x27;
                if (!SetFileAttributesW(path.c_str(), flags ? flags : FILE_ATTRIBUTE_NORMAL))
                    return finish(hostError(GetLastError()));
                return finish(flags);
            }
            // Never truncate through a short alias, a reparse point or a hard link.
            if (creating && !fresh && !SetEndOfFile(raw)) return finish(hostError(GetLastError()));
            if (creating && (h[13] & 7) && !SetFileAttributesW(path.c_str(), (h[13] & 7) | FILE_ATTRIBUTE_ARCHIVE))
                return finish(hostError(GetLastError()));
            files_[key] = {std::move(file), write};
            putLong(fcb + 6, 0);
            fcb[47] = static_cast<Byte>(creating ? (h[13] & 7) | 0x20 : attr);
            putLong(fcb + 58, fileStamp(meta.ftLastWriteTime));
            putLong(fcb + 64, creating ? 0 : meta.nFileSizeLow);
            return finish(0);
        }
    }

    // Snapshot names in FILES order, but validate only up to the next result.
    const auto it = searches_.find(searchKey);
    if (!info || it == searches_.end()) return finish(-18);
    auto& search = it->second;
    while (search.next < search.candidates.size()) {
        const auto& path = search.candidates[search.next++];
        const auto attributes = GetFileAttributesW(path.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        const auto attr = guestAttributes(attributes, writable_);
        if (!(search.attributes & attr)) continue;
        const auto raw = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (raw == INVALID_HANDLE_VALUE) continue;
        Handle file(raw);
        BY_HANDLE_FILE_INFORMATION meta{};
        if (!safeHandle(raw, path, (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0, meta)) continue;
        const auto name = guestName(path.filename().native());
        info[21] = static_cast<Byte>(attr);
        putLong(info + 22, fileStamp(meta.ftLastWriteTime));
        putLong(info + 26, meta.nFileSizeLow);
        std::fill_n(info + 30, 23, 0);
        std::copy(name.begin(), name.end(), info + 30);
        if (search.next == search.candidates.size()) searches_.erase(it);
        return finish(0);
    }
    searches_.erase(it);
    return finish(op == 0x47 ? -2 : -18);
}
}
