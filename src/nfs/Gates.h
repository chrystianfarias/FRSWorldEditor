#pragma once

#include "core/Math.h"

#include <string>
#include <vector>

namespace nfs {

// Travel gates: a car that drives into one end comes out of the other, with
// no menu and no loading screen (loader/src/Gates.cpp does it in the game;
// the ground at the other end is streamed in as the car comes near). An end in
// another area of the game is reached through the game's own loading screen.
//
// <game>\models\gates-<REGION>.txt:
//
//   auto on                          (only when gates are to be made by themselves)
//   show on                          (only when the gates are to be seen in the game)
//   made <x> <y> <z> <yaw> <key>     what gates were already made for, and where it lay
//   gate <id>
//   a <x> <y> <z> <heading> <width> <what is written over it: where it leads>
//   b <x> <y> <z> <heading> <width> <what is written over it>
//   ain <key> / bin <key>            what the end stands in: "import:L4RG", "map:Monza"
//   through                          a road joins the ends: nobody is put anywhere, the other end is only loaded ahead
//   to <REGION>                      b lies in that area; its own file has the way back
//   end
//
// The heading is the one a car comes out with, in degrees counter-clockwise
// from +X. A gate is entered against it: from behind a car just drives
// through, so one may stand on a track's start line.
struct GateEnd {
    Vec3  at;
    float heading = 0.0f;
    float width = 10.0f;
    std::string label;               // UTF-8
    std::string in;
};
struct Gate {
    int id = 0;
    GateEnd a, b;
    std::wstring to;
    bool through = false;            // the road is really there (a tunnel): only what lies at its other end is loaded ahead
};
struct GateMade {
    Vec3  offset;
    float yaw = 0.0f;
    std::string key;
};
struct GateFile {
    bool automatic = false;          // a gate made for every map and region added, without asking
    bool show = false;               // a light in the game; else only the editor shows them
    std::vector<GateMade> made;
    std::vector<Gate> gates;

    int FreeId() const;
    const GateMade* Made(const std::string& key) const;
};

std::wstring GatesPath(const std::wstring& gameFolder, const std::wstring& region);
// An absent file reads as an empty one.
GateFile ReadGates(const std::wstring& gameFolder, const std::wstring& region);
bool WriteGates(const std::wstring& gameFolder, const std::wstring& region, const GateFile& file);

} // namespace nfs
