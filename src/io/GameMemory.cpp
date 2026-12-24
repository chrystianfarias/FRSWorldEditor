#include "io/GameMemory.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <vector>

namespace io {

namespace {

std::wstring Exe(const std::wstring& game) { return game + L"\\SPEED2.EXE"; }

bool ReadAll(const std::wstring& path, std::vector<unsigned char>& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !out.empty();
}

// The offset of IMAGE_FILE_HEADER.Characteristics and of the optional
// header's CheckSum, or false when this is not a 32-bit PE file.
bool Header(const std::vector<unsigned char>& file, size_t& characteristics, size_t& checksum) {
    if (file.size() < 0x200 || file[0] != 'M' || file[1] != 'Z') return false;
    uint32_t pe = 0;
    std::memcpy(&pe, file.data() + 0x3C, 4);
    if ((size_t)pe + 0x60 > file.size() || std::memcmp(file.data() + pe, "PE\0\0", 4) != 0) return false;
    uint16_t magic = 0;
    std::memcpy(&magic, file.data() + pe + 24, 2);
    if (magic != 0x10B) return false;                    // PE32
    characteristics = pe + 4 + 18;
    checksum = pe + 24 + 64;
    return true;
}

uint32_t PeChecksum(const std::vector<unsigned char>& file, size_t checksumAt) {
    uint64_t sum = 0;
    const size_t words = file.size() / 2;
    for (size_t k = 0; k < words; ++k) {
        const size_t at = k * 2;
        if (at == checksumAt || at == checksumAt + 2) continue;
        sum += (uint32_t)file[at] | ((uint32_t)file[at + 1] << 8);
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    if (file.size() & 1) { sum += file.back(); sum = (sum & 0xFFFF) + (sum >> 16); }
    sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint32_t)sum + (uint32_t)file.size();
}

} // namespace

bool GameIsLargeAddressAware(const std::wstring& gameFolder, bool* readable) {
    std::vector<unsigned char> head(4096);
    std::ifstream in(Exe(gameFolder), std::ios::binary);
    in.read((char*)head.data(), (std::streamsize)head.size());
    head.resize((size_t)std::max<std::streamsize>(0, in.gcount()));
    size_t characteristics = 0, checksum = 0;
    const bool ok = Header(head, characteristics, checksum);
    if (readable) *readable = ok;
    if (!ok) return false;
    uint16_t flags = 0;
    std::memcpy(&flags, head.data() + characteristics, 2);
    return (flags & IMAGE_FILE_LARGE_ADDRESS_AWARE) != 0;
}

bool MakeGameLargeAddressAware(const std::wstring& gameFolder, std::wstring& message) {
    const std::wstring exe = Exe(gameFolder);
    std::vector<unsigned char> file;
    if (!ReadAll(exe, file)) { message = L"SPEED2.EXE could not be read."; return false; }
    size_t characteristics = 0, checksum = 0;
    if (!Header(file, characteristics, checksum)) { message = L"SPEED2.EXE is not a program this patch knows."; return false; }
    uint16_t flags = 0;
    std::memcpy(&flags, file.data() + characteristics, 2);
    if (flags & IMAGE_FILE_LARGE_ADDRESS_AWARE) { message = L"SPEED2.EXE already has the 4 GB patch."; return true; }

    const std::wstring backup = exe + L".frs-backup";
    if (::GetFileAttributesW(backup.c_str()) == INVALID_FILE_ATTRIBUTES && !::CopyFileW(exe.c_str(), backup.c_str(), TRUE)) {
        message = L"Could not copy SPEED2.EXE to SPEED2.EXE.frs-backup, so it was left as it is. (Is the game running, or in a folder that needs administrator rights?)";
        return false;
    }
    // The header checksum is brought up to date only when it was right
    // before: retail SPEED2.EXE carries one that never was, and it stays.
    uint32_t old = 0;
    std::memcpy(&old, file.data() + checksum, 4);
    const bool checksumWasRight = old != 0 && PeChecksum(file, checksum) == old;
    flags |= IMAGE_FILE_LARGE_ADDRESS_AWARE;
    std::memcpy(file.data() + characteristics, &flags, 2);
    if (checksumWasRight) {
        const uint32_t sum = PeChecksum(file, checksum);
        std::memcpy(file.data() + checksum, &sum, 4);
    }
    const std::wstring temp = exe + L".frs-new";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out || !out.write((const char*)file.data(), (std::streamsize)file.size())) {
            ::DeleteFileW(temp.c_str());
            message = L"Could not write next to SPEED2.EXE. (Is the game running, or in a folder that needs administrator rights?)";
            return false;
        }
    }
    if (!::MoveFileExW(temp.c_str(), exe.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        ::DeleteFileW(temp.c_str());
        message = L"SPEED2.EXE could not be replaced. Close the game and try again.";
        return false;
    }
    message = L"4 GB patch applied: the game can use 4 GB and streams twice as much of a map. The original is kept as SPEED2.EXE.frs-backup.";
    return true;
}

unsigned StreamingPoolMiB(const std::wstring& gameFolder) {
    const std::wstring ini = gameFolder + L"\\scripts\\FRSWorldLoader.ini";
    const int set = (int)::GetPrivateProfileIntW(L"Limits", L"StreamingPoolKiB", 0, ini.c_str());
    const int kib = set > 0 ? set : GameIsLargeAddressAware(gameFolder) ? 240000 : 120000;
    return (unsigned)std::max(1, kib / 1024);
}

unsigned ZoneBudgetMiB(const std::wstring& gameFolder, int quality) {
    static constexpr float kShare[] = { 0.28f, 0.38f, 0.48f };
    const float pool = (float)StreamingPoolMiB(gameFolder);
    const float share = kShare[std::clamp(quality, 0, 2)];
    return (unsigned)std::clamp(pool * share, 24.0f, 160.0f);
}

} // namespace io
