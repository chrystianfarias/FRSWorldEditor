#include "nfs/CustomRegions.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace nfs {

namespace {

std::wstring Widen(const std::string& text) {
    std::wstring out(text.size(), L'\0');
    for (size_t i = 0; i < text.size(); ++i) out[i] = (wchar_t)(unsigned char)text[i];
    return out;
}

std::string Narrow(const std::wstring& text) {
    std::string out(text.size(), '\0');
    for (size_t i = 0; i < text.size(); ++i) out[i] = (char)text[i];
    return out;
}

std::wstring Upper(std::wstring text) {
    for (wchar_t& c : text) c = (wchar_t)::towupper(c);
    return text;
}

bool ReadOne(const std::wstring& path, CustomRegion& out) {
    std::ifstream in(path);
    std::string line;
    if (!std::getline(in, line) || line.rfind("FRSREGION", 0) != 0) return false;
    out = CustomRegion{};
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::istringstream words(line);
        std::string key;
        words >> key;
        if (key == "region") { std::string v; words >> v; out.name = Upper(Widen(v)); }
        else if (key == "source") { std::string v; words >> v; out.source = Upper(Widen(v)); }
        else if (key == "track") { unsigned v = 0; words >> v; out.track = (u16)v; }
        else if (key == "start") { unsigned v = 0; words >> v; out.startFrom = (u16)v; }
        else if (key == "name") std::getline(words >> std::ws, out.title);
        else if (key == "kind") { std::string v; words >> v; out.empty = v == "empty"; }
        else if (key == "terrain") words >> out.terrainPreset >> out.terrainSize >> out.terrainSeed;
        else if (key == "trackinfo") {
            std::string hex;
            words >> hex;
            out.trackInfo.clear();
            for (size_t i = 0; i + 1 < hex.size(); i += 2)
                out.trackInfo.push_back((u8)std::stoi(hex.substr(i, 2), nullptr, 16));
        }
    }
    return !out.name.empty() && !out.source.empty() && out.name != out.source;
}

} // namespace

namespace {
std::wstring SpawnFile(const std::wstring& gameFolder, const std::wstring& region) {
    return gameFolder + L"\\models\\spawn-" + Upper(region) + L".txt";
}
} // namespace

bool ReadSpawn(const std::wstring& gameFolder, const std::wstring& region, SpawnPoint& out) {
    if (gameFolder.empty() || region.empty()) return false;
    std::ifstream in(SpawnFile(gameFolder, region));
    std::string key;
    SpawnPoint s;
    if (!(in >> key) || key != "spawn" || !(in >> s.x >> s.y >> s.z >> s.heading)) return false;
    out = s;
    return true;
}

bool WriteSpawn(const std::wstring& gameFolder, const std::wstring& region, const SpawnPoint& spawn) {
    ::CreateDirectoryW((gameFolder + L"\\models").c_str(), nullptr);
    std::ofstream out(SpawnFile(gameFolder, region), std::ios::trunc);
    if (!out) return false;
    char line[128];
    std::snprintf(line, sizeof line, "spawn %.3f %.3f %.3f %.2f\n", spawn.x, spawn.y, spawn.z, spawn.heading);
    out << line;
    return (bool)out;
}

bool ClearSpawn(const std::wstring& gameFolder, const std::wstring& region) {
    return ::DeleteFileW(SpawnFile(gameFolder, region).c_str()) != FALSE;
}

std::wstring CustomRegionFolder(const std::wstring& gameFolder) { return gameFolder + L"\\models\\regions"; }

std::vector<CustomRegion> ReadCustomRegions(const std::wstring& gameFolder) {
    std::vector<CustomRegion> out;
    const std::wstring folder = CustomRegionFolder(gameFolder);
    WIN32_FIND_DATAW found{};
    HANDLE find = ::FindFirstFileW((folder + L"\\*.frsregion").c_str(), &found);
    if (find == INVALID_HANDLE_VALUE) return out;
    do {
        CustomRegion region;
        if (ReadOne(folder + L"\\" + found.cFileName, region)) out.push_back(std::move(region));
    } while (::FindNextFileW(find, &found));
    ::FindClose(find);
    return out;
}

bool FindCustomRegion(const std::wstring& gameFolder, const std::wstring& region, CustomRegion& out) {
    return ReadOne(CustomRegionFolder(gameFolder) + L"\\" + Upper(region) + L".frsregion", out);
}

bool WriteCustomRegion(const std::wstring& gameFolder, const CustomRegion& region) {
    ::CreateDirectoryW((gameFolder + L"\\models").c_str(), nullptr);
    ::CreateDirectoryW(CustomRegionFolder(gameFolder).c_str(), nullptr);
    std::ofstream out(CustomRegionFolder(gameFolder) + L"\\" + Upper(region.name) + L".frsregion", std::ios::trunc);
    if (!out) return false;
    out << "FRSREGION 1\n";
    out << "region " << Narrow(region.name) << "\n";
    out << "source " << Narrow(region.source) << "\n";
    out << "track " << region.track << "\n";
    if (region.startFrom) out << "start " << region.startFrom << "\n";
    out << "name " << region.title << "\n";
    if (region.empty) {
        out << "kind empty\n";
        out << "terrain " << region.terrainPreset << " " << region.terrainSize << " " << region.terrainSeed << "\n";
    }
    out << "trackinfo ";
    char hex[3];
    for (u8 b : region.trackInfo) {
        std::snprintf(hex, sizeof hex, "%02X", b);
        out << hex;
    }
    out << "\n";
    return (bool)out;
}

bool DeleteCustomRegion(const std::wstring& gameFolder, const std::wstring& region) {
    return ::DeleteFileW((CustomRegionFolder(gameFolder) + L"\\" + Upper(region) + L".frsregion").c_str()) != FALSE;
}

std::wstring SourceRegion(const std::wstring& gameFolder, const std::wstring& region) {
    if (::GetFileAttributesW((gameFolder + L"\\TRACKS\\STREAM" + region + L".BUN").c_str()) != INVALID_FILE_ATTRIBUTES)
        return region;
    CustomRegion custom;
    if (FindCustomRegion(gameFolder, region, custom)) return custom.source;
    return region;
}

std::wstring ShippedTrackFile(const std::wstring& gameFolder, const std::wstring& region,
                              const std::wstring& relative) {
    const std::wstring source = SourceRegion(gameFolder, region);
    std::wstring path = relative;
    if (source != region && !region.empty()) {
        const std::wstring upperRegion = Upper(region);
        std::wstring upper = Upper(path);
        for (size_t at = upper.find(upperRegion); at != std::wstring::npos; at = upper.find(upperRegion, at + source.size())) {
            path.replace(at, region.size(), source);
            upper.replace(at, region.size(), source);
        }
    }
    return gameFolder + L"\\TRACKS\\" + path;
}

std::vector<u32> OwnPastZ(const std::wstring& gameFolder, const std::wstring& region) {
    std::vector<u32> out;
    std::ifstream in(ShippedTrackFile(gameFolder, region, region + L".BUN"), std::ios::binary);
    u32 head[2];
    while (in.read((char*)head, 8)) {
        if (head[0] != 0x00034110) { in.seekg(head[1], std::ios::cur); continue; }
        std::vector<char> table(head[1]);
        if (!in.read(table.data(), (std::streamsize)table.size())) break;
        for (size_t at = 0; at + 80 <= table.size(); at += 80) {
            u32 number;
            std::memcpy(&number, table.data() + at + 8, 4);
            if (number >= 2700) out.push_back(number);
        }
        break;
    }
    if (out.empty()) return out;
    std::sort(out.begin(), out.end());
    std::ifstream maps(gameFolder + L"\\models\\kn5maps-" + region + L".txt");
    std::string line;
    while (std::getline(maps, line)) {
        if (line.rfind("section ", 0) != 0) continue;
        const u32 number = (u32)std::strtoul(line.c_str() + 8, nullptr, 10);
        const auto at = std::lower_bound(out.begin(), out.end(), number);
        if (at != out.end() && *at == number) out.erase(at);
    }
    return out;
}

} // namespace nfs
