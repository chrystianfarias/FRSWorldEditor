#pragma once

#include "io/RegionImport.h"
#include "nfs/Gates.h"

#include <string>
#include <vector>

namespace nfs { class World; }

namespace io {

// A region of the game by what a player calls it: "City (Bayview)",
// "Speedway: Airport and Industrial"... English; empty for one not known.
const char* RegionTitle(const std::wstring& region);

// What an area is called on a gate that leads to it: a made one's title,
// BAYVIEW for the city.
std::string AreaLabel(const std::wstring& gameFolder, const std::wstring& region);

// Where a car enters an area: its start point, its first map's road, or its
// start grid. False when none is known.
bool AreaEntrance(const std::wstring& gameFolder, const std::wstring& region, nfs::GateEnd& out);

// Puts a gate's end on the ground of the open world. False when there is none
// within a few metres (`below`: how far under it).
bool GateOnGround(const nfs::World& world, nfs::GateEnd& end, float below = 6.0f);

// A place for one more gate out of the way of traffic: in the city, lots and
// lay-bys known to be open; elsewhere beside the road `road` stands on.
// False when there is none; `end` is then on that road itself.
bool FreeGatePlace(const nfs::World& world, const std::wstring& gameFolder, const nfs::GateFile& file,
                   const nfs::GateEnd& road, nfs::GateEnd& end);

// The airport speedway (L4RG) beside the city's own airport, right behind the
// terminal: its place there, and the tunnel's way to it -- from the ring road,
// over the service yard, through the wall under the terminal, onto the
// taxiway. The first two points are on open ground, the tunnel starts at the
// third and ends before the last.
RegionImport AirportPlace(const std::wstring& gameFolder, const std::wstring& target);
bool AtAirport(const RegionImport& import);
constexpr int kAirportTunnelPoints = 5;
void AirportTunnel(const RegionImport& import, Vec3 out[kAirportTunnelPoints]);
// What lies at either end of the tunnel is loaded ahead at the other.
bool LinkAirport(const std::wstring& gameFolder, const std::wstring& region, const RegionImport& import);

// What the point stands in: "import:L4RG", "map:Monza", or empty.
std::string PlaceKey(const std::wstring& gameFolder, const std::wstring& region, const Vec3& at);

// Brings the gates of the open region up to date with what is in it: the ends
// in a region or a map that moved go with it, the gates of one taken out go
// too, and one brought in gets its gates (one to each place in it) when the
// file says so ("auto on") or with `makeMissing`, which also makes those of
// what has none any more. `before` gets the file as it was.
struct GateSync {
    int made = 0, removed = 0;
    int waiting = 0;             // regions and maps without a gate
    bool changed = false;        // written
    nfs::GateFile before;
};
GateSync SyncGates(const nfs::World& world, const std::wstring& gameFolder, bool makeMissing = false);

} // namespace io
