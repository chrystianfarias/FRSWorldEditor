#include "nfs/Gates.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace nfs {

int GateFile::FreeId() const {
    int id = 1;
    for (const Gate& g : gates) id = std::max(id, g.id + 1);
    return id;
}

const GateMade* GateFile::Made(const std::string& key) const {
    for (const GateMade& m : made)
        if (m.key == key) return &m;
    return nullptr;
}

std::wstring GatesPath(const std::wstring& gameFolder, const std::wstring& region) {
    return gameFolder + L"\\models\\gates-" + region + L".txt";
}

GateFile ReadGates(const std::wstring& gameFolder, const std::wstring& region) {
    GateFile file;
    if (gameFolder.empty() || region.empty()) return file;
    std::ifstream in(GatesPath(gameFolder, region).c_str());
    const auto rest = [](std::istringstream& words) {
        std::string text;
        std::getline(words >> std::ws, text);
        while (!text.empty() && (text.back() == '\r' || text.back() == ' ')) text.pop_back();
        return text;
    };
    std::string line;
    Gate gate;
    bool open = false, a = false, b = false;
    while (std::getline(in, line)) {
        std::istringstream words(line);
        std::string key;
        if (!(words >> key)) continue;
        if (key == "auto") {
            file.automatic = rest(words) == "on";
        } else if (key == "show") {
            file.show = rest(words) == "on";
        } else if (key == "made") {
            GateMade m;
            if (words >> m.offset.x >> m.offset.y >> m.offset.z >> m.yaw) {
                m.key = rest(words);
                file.made.push_back(m);
            }
        } else if (key == "gate") {
            gate = Gate();
            words >> gate.id;
            open = true;
            a = b = false;
        } else if (!open) {
            continue;
        } else if (key == "a" || key == "b") {
            GateEnd& e = key == "a" ? gate.a : gate.b;
            if (words >> e.at.x >> e.at.y >> e.at.z >> e.heading >> e.width) {
                e.label = rest(words);
                (key == "a" ? a : b) = true;
            }
        } else if (key == "ain") {
            gate.a.in = rest(words);
        } else if (key == "bin") {
            gate.b.in = rest(words);
        } else if (key == "through") {
            gate.through = true;
        } else if (key == "to") {
            const std::string to = rest(words);
            gate.to.assign(to.begin(), to.end());
        } else if (key == "end") {
            if (a && b) file.gates.push_back(gate);
            open = false;
        }
    }
    return file;
}

bool WriteGates(const std::wstring& gameFolder, const std::wstring& region, const GateFile& file) {
    if (gameFolder.empty() || region.empty()) return false;
    const std::wstring path = GatesPath(gameFolder, region);
    if (file.gates.empty() && file.made.empty() && !file.automatic && !file.show) {
        ::DeleteFileW(path.c_str());
        return true;
    }
    ::CreateDirectoryW((gameFolder + L"\\models").c_str(), nullptr);
    std::ofstream out(path.c_str(), std::ios::trunc);
    if (!out) return false;
    char text[200];
    out << "# FRS World Editor: travel gates of this area (FRSWorldLoader.asi reads this)\n";
    if (file.automatic) out << "auto on\n";
    if (file.show) out << "show on\n";
    for (const GateMade& m : file.made) {
        std::snprintf(text, sizeof text, "made %.3f %.3f %.3f %.3f ", m.offset.x, m.offset.y, m.offset.z, m.yaw);
        out << text << m.key << "\n";
    }
    for (const Gate& g : file.gates) {
        out << "gate " << g.id << "\n";
        for (int k = 0; k < 2; ++k) {
            const GateEnd& e = k ? g.b : g.a;
            std::snprintf(text, sizeof text, "%c %.2f %.2f %.2f %.1f %.1f ", k ? 'b' : 'a', e.at.x, e.at.y, e.at.z, e.heading, e.width);
            out << text << e.label << "\n";
        }
        if (!g.a.in.empty()) out << "ain " << g.a.in << "\n";
        if (!g.b.in.empty()) out << "bin " << g.b.in << "\n";
        if (!g.to.empty()) out << "to " << std::string(g.to.begin(), g.to.end()) << "\n";
        if (g.through) out << "through\n";
        out << "end\n";
    }
    return (bool)out;
}

} // namespace nfs
