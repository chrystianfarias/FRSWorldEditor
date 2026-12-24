#include "io/GateAuto.h"

#include "core/Log.h"
#include "io/RegionCreate.h"
#include "io/RegionImport.h"
#include "io/TrackImport.h"
#include "nfs/CustomRegions.h"
#include "nfs/FreeRoam.h"
#include "nfs/World.h"

#include <windows.h>

#include <algorithm>
#include <cmath>

namespace io {
namespace {

struct Place { const wchar_t* region; float x, y, z, heading; const char* label; };

// The starts of the game's closed tracks (ForwardStartingPosition of their
// races), one for each place that lies apart in the region.
constexpr Place kStarts[] = {
    { L"L4RG", 2453, -452, 0, 90, "AIRPORT URL" },
    { L"L4RG", -1647, -1983, 43, 209, "INDUSTRIAL URL" },
    { L"L4RB", 994, 35, 2.1f, 144, "DRAG 1" },
    { L"L4RB", 1205, -1490, 1.9f, 203, "DRAG 2" },
    { L"L4RB", 2453, -1422, 468.1f, 90, "DRAG 3" },
    { L"L4RC", 813, -324, 28.8f, 0, "DRIFT 1" },
    { L"L4RC", -1184, -675, 6.6f, 0, "DRIFT 2" },
    { L"L4RC", -126, 920, 2.5f, 90, "DRIFT 3" },
    { L"L4RF", -343, -181, 0.1f, 0, "STREET X 1" },
    { L"L4RF", -1556, -1935, 32.1f, 180, "STREET X 2" },
    { L"L4RH", -3, 220, 0, 0, "TEST TRACK" },
};

// Open ground beside the city's roads, looked at one by one in the game: the
// heading leads back to the road.
constexpr Place kCity[] = {
    { L"L4RA", 533, -569, 17.7f, 135, "" },
    { L"L4RA", -136, -1692, 13.6f, 315, "" },
    { L"L4RA", -557, 506, 22.2f, 90, "" },
    { L"L4RA", -1310, 689, 39.3f, 180, "" },
    { L"L4RA", 384, 1163, 34.8f, 45, "" },
    { L"L4RA", -746, 1822, 153.6f, 180, "" },
};

std::string Utf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int size = ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), nullptr, 0, nullptr, nullptr);
    std::string out((size_t)std::max(size, 0), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), out.data(), size, nullptr, nullptr);
    return out;
}

float Wrap(float degrees) {
    degrees = std::fmod(degrees, 360.0f);
    return degrees < 0 ? degrees + 360.0f : degrees;
}

Vec3 Along(const nfs::GateEnd& e, float ahead, float left) {
    const float a = e.heading * kPi / 180.0f, c = std::cos(a), s = std::sin(a);
    return { e.at.x + c * ahead - s * left, e.at.y + s * ahead + c * left, e.at.z };
}

// Even ground for a gate and the car that comes out of it: from 4 m behind to
// `out` metres ahead, as wide as the gate.
bool Open(const nfs::World& world, const nfs::GateEnd& e, float out) {
    float before = e.at.z;
    for (float ahead = 0; ahead <= out; ahead += 3.0f)
        for (float left : { 0.0f, -e.width * 0.5f, e.width * 0.5f }) {
            const Vec3 p = Along(e, ahead, left);
            float z;
            if (!nfs::GroundBelow(world, p.x, p.y, before + 1.5f, z) || std::fabs(z - before) > 1.2f) return false;
            if (left == 0.0f) before = z;
        }
    // No wall across it.
    const Vec3 from = Along(e, -3.0f, 0), to = Along(e, out, 0);
    const auto side = [](const Vec3& a, const Vec3& b, float x, float y) { return (b.x - a.x) * (y - a.y) - (b.y - a.y) * (x - a.x); };
    for (const auto& section : world.Loaded())
        for (const nfs::CollisionPack& pack : section->collision) {
            if (pack.bounds.Valid() && (std::max(from.x, to.x) < pack.bounds.min.x || std::min(from.x, to.x) > pack.bounds.max.x ||
                                        std::max(from.y, to.y) < pack.bounds.min.y || std::min(from.y, to.y) > pack.bounds.max.y))
                continue;
            for (const nfs::CollisionPolygon& q : pack.polygons) {
                if (!(q.barrier && q.raceGroup == 0) && !q.Vertical()) continue;
                const Vec3 &a = q.corners[0], &b = q.corners[2];
                if (q.Vertical() && (std::max(a.z, b.z) < e.at.z - 1 || std::min(a.z, b.z) > e.at.z + 4)) continue;
                for (float left : { 0.0f, -e.width * 0.45f, e.width * 0.45f }) {
                    const Vec3 p = Along(e, -3.0f, left), r = Along(e, out, left);
                    if ((side(p, r, a.x, a.y) > 0) != (side(p, r, b.x, b.y) > 0) &&
                        (side(a, b, p.x, p.y) > 0) != (side(a, b, r.x, r.y) > 0))
                        return false;
                }
            }
        }
    return true;
}

bool Taken(const nfs::GateFile& file, const Vec3& at, float room) {
    for (const nfs::Gate& g : file.gates) {
        if (std::hypot(g.a.at.x - at.x, g.a.at.y - at.y) < room) return true;
        if (g.to.empty() && std::hypot(g.b.at.x - at.x, g.b.at.y - at.y) < room) return true;
    }
    return false;
}

bool SamePlace(const nfs::GateMade& m, const Vec3& offset, float yaw) {
    const float turn = Wrap(m.yaw - yaw);
    return std::fabs(m.offset.x - offset.x) < 0.02f && std::fabs(m.offset.y - offset.y) < 0.02f &&
           std::fabs(m.offset.z - offset.z) < 0.02f && (turn < 0.02f || turn > 359.98f);
}

bool Exists(const std::wstring& game, const std::wstring& region) {
    nfs::CustomRegion custom;
    return nfs::FindCustomRegion(game, region, custom) ||
           ::GetFileAttributesW((game + L"\\TRACKS\\" + region + L".BUN").c_str()) != INVALID_FILE_ATTRIBUTES;
}

} // namespace

const char* RegionTitle(const std::wstring& region) {
    static constexpr struct { const wchar_t* region; const char* title; } kTitles[] = {
        { L"L4RA", "the city (Bayview)" },
        { L"L4RB", "drag strips" },
        { L"L4RC", "drift tracks" },
        { L"L4RD", "the city, a second copy" },
        { L"L4RF", "Street X tracks" },
        { L"L4RG", "URL speedways: airport and industrial" },
        { L"L4RH", "performance test track" },
        { L"L4RR", "the city's replay cameras" },
    };
    for (const auto& t : kTitles)
        if (region == t.region) return t.title;
    return "";
}

std::string AreaLabel(const std::wstring& game, const std::wstring& region) {
    nfs::CustomRegion custom;
    if (nfs::FindCustomRegion(game, region, custom)) return custom.title.empty() ? Utf8(region) : custom.title;
    if (region == L"L4RA") return "BAYVIEW";
    for (const Place& p : kStarts)
        if (region == p.region) return p.label;
    return Utf8(region);
}

bool AreaEntrance(const std::wstring& game, const std::wstring& region, nfs::GateEnd& out) {
    out = nfs::GateEnd();
    nfs::SpawnPoint spawn;
    if (nfs::ReadSpawn(game, region, spawn)) {
        out.at = { spawn.x, spawn.y, spawn.z };
        out.heading = spawn.heading;
        return true;
    }
    std::vector<ImportedTrack> maps;
    nfs::CustomRegion custom;
    if (nfs::FindCustomRegion(game, region, custom)) {
        if (ReadTracks(game + L"\\models", region, maps) && !maps.empty()) {
            out.at = { maps[0].startX, maps[0].startY, maps[0].startZ };
            out.heading = maps[0].startHeading;
            return true;
        }
        return RegionStart(game, custom, out.at);
    }
    if (region == L"L4RA") {
        out.at = { kCity[0].x, kCity[0].y, kCity[0].z };
        out.heading = kCity[0].heading;
        return true;
    }
    for (const Place& p : kStarts)
        if (region == p.region) {
            out.at = { p.x, p.y, p.z };
            out.heading = p.heading;
            return true;
        }
    return false;
}

bool GateOnGround(const nfs::World& world, nfs::GateEnd& end, float below) {
    float z;
    if (!nfs::GroundBelow(world, end.at.x, end.at.y, end.at.z + 3.0f, z) || z < end.at.z - below) return false;
    end.at.z = z;
    return true;
}

bool FreeGatePlace(const nfs::World& world, const std::wstring& game, const nfs::GateFile& file,
                   const nfs::GateEnd& road, nfs::GateEnd& end) {
    nfs::CustomRegion custom;
    const std::wstring region = world.Region();
    const bool made = nfs::FindCustomRegion(game, region, custom);
    end = nfs::GateEnd();
    if (region == L"L4RA" || (made && !custom.empty && custom.source == L"L4RA"))
        for (const Place& p : kCity) {
            end.at = { p.x, p.y, p.z };
            end.heading = p.heading;
            if (!Taken(file, end.at, 25.0f) && GateOnGround(world, end) && Open(world, end, 12.0f)) return true;
        }
    // Beside the road, where there is room; the farther from its middle the better.
    for (float ahead = 24; ahead <= 240; ahead += 12)
        for (int back = 0; back < 2; ++back)
            for (float left : { 14.0f, -14.0f, 11.0f, -11.0f, 8.0f, -8.0f, 5.0f, -5.0f }) {
                end = nfs::GateEnd();
                end.heading = road.heading;
                end.width = 8.0f;
                end.at = Along(road, back ? -ahead : ahead, left);
                if (!Taken(file, end.at, 14.0f) && GateOnGround(world, end) && Open(world, end, 15.0f)) return true;
            }
    end = road;
    end.width = 8.0f;
    return false;
}

RegionImport AirportPlace(const std::wstring& game, const std::wstring& target) {
    RegionImport import = SuggestImport(game, target, L"L4RG");
    // Its visibility zones begin where the city's end, and the tunnel crosses at
    // the corner of the last one: elsewhere the two overlap or leave a gap, and
    // in a gap the game unloads everything.
    import.offset = { 424.5f, -1236.5f, 24.0f };
    import.yawDegrees = 0.0f;
    return import;
}

bool AtAirport(const RegionImport& i) {
    return i.source == L"L4RG" && std::fabs(i.offset.x - 424.5f) < 1 && std::fabs(i.offset.y + 1236.5f) < 1 &&
           std::fabs(i.offset.z - 24.0f) < 1 && std::fabs(i.yawDegrees) < 0.1f;
}

void AirportTunnel(const RegionImport& i, Vec3 out[kAirportTunnelPoints]) {
    out[0] = { 1800.0f, -596.6f, 24.0f };
    out[1] = { 1818.0f, -594.4f, 24.36f };
    out[2] = { 1858.0f, -594.5f, 24.02f };
    out[3] = Vec3{ 2026.0f, 470.0f, 0.02f } + i.offset;
    out[4] = Vec3{ 2056.0f, 470.0f, 0.02f } + i.offset;
}

bool LinkAirport(const std::wstring& game, const std::wstring& region, const RegionImport& import) {
    nfs::GateFile file = nfs::ReadGates(game, region);
    const std::string key = "import:" + Utf8(import.source);
    for (const nfs::Gate& g : file.gates) if (g.through && g.b.in == key) return true;
    Vec3 way[kAirportTunnelPoints];
    AirportTunnel(import, way);
    nfs::Gate g;
    g.id = file.FreeId();
    g.through = true;
    g.a.at = way[2];
    g.a.heading = 180.0f;
    g.a.label = "TUNNEL TO THE AIRPORT";
    g.b.at = way[3];
    g.b.heading = 0.0f;
    g.b.label = "BAYVIEW";
    g.b.in = key;
    file.gates.push_back(g);
    return nfs::WriteGates(game, region, file);
}

std::string PlaceKey(const std::wstring& game, const std::wstring& region, const Vec3& at) {
    std::vector<RegionImport> imports;
    ReadImports(game + L"\\models", region, imports);
    for (const RegionImport& i : imports) {
        for (const Vec2& c : SectionCentres(game, i.source)) {
            const Vec3 p = i.Transform().TransformPoint({ c.x, c.y, 0 });
            if (std::hypot(p.x - at.x, p.y - at.y) < 300.0f) return "import:" + Utf8(i.source);
        }
    }
    std::vector<ImportedTrack> maps;
    ReadTracks(game + L"\\models", region, maps);
    for (const ImportedTrack& m : maps)
        for (const TrackZone& zone : m.zones) {
            bool inside = false;
            for (size_t k = 0, j = zone.ring.size() - 1; k < zone.ring.size(); j = k++) {
                const Vec2 &a = zone.ring[k], &b = zone.ring[j];
                if ((a.y > at.y) != (b.y > at.y) && at.x < (b.x - a.x) * (at.y - a.y) / (b.y - a.y) + a.x) inside = !inside;
            }
            if (inside) return "map:" + m.name;
        }
    return {};
}

GateSync SyncGates(const nfs::World& world, const std::wstring& game, bool makeMissing) {
    GateSync sync;
    int &made = sync.made, &removed = sync.removed;
    const std::wstring region = world.Region();
    if (game.empty() || region.empty() || world.IsUnderground1() || world.IsWorld()) return sync;
    nfs::GateFile file = nfs::ReadGates(game, region);
    sync.before = file;
    const std::wstring models = game + L"\\models";
    std::vector<RegionImport> imports;
    std::vector<ImportedTrack> maps;
    ReadImports(models, region, imports);
    ReadTracks(models, region, maps);
    nfs::CustomRegion custom;
    const bool own = nfs::FindCustomRegion(game, region, custom);
    bool changed = false;
    const auto hasGate = [&](const std::string& key) {
        return std::any_of(file.gates.begin(), file.gates.end(), [&](const nfs::Gate& g) { return g.a.in == key || g.b.in == key; });
    };
    const bool make = file.automatic || makeMissing;
    if (makeMissing)
        file.made.erase(std::remove_if(file.made.begin(), file.made.end(), [&](const nfs::GateMade& m) { return !hasGate(m.key); }), file.made.end());

    const auto drop = [&](const std::string& key) {
        for (size_t k = file.gates.size(); k-- > 0;)
            if (file.gates[k].a.in == key || file.gates[k].b.in == key) {
                file.gates.erase(file.gates.begin() + (ptrdiff_t)k);
                ++removed;
            }
        file.made.erase(std::remove_if(file.made.begin(), file.made.end(), [&](const nfs::GateMade& m) { return m.key == key; }),
                        file.made.end());
        changed = true;
    };

    // Moved since: the ends in it go with it.
    const auto follow = [&](const std::string& key, const nfs::GateMade& was, const Vec3& offset, float yaw) {
        const float turn = yaw - was.yaw, a = turn * kPi / 180.0f, c = std::cos(a), s = std::sin(a);
        for (nfs::Gate& g : file.gates)
            for (nfs::GateEnd* e : { &g.a, &g.b })
                if (e->in == key) {
                    const Vec3 p = e->at - was.offset;
                    e->at = { offset.x + p.x * c - p.y * s, offset.y + p.x * s + p.y * c, offset.z + p.z };
                    e->heading = Wrap(e->heading + turn);
                }
    };

    // Taken out since: their gates too.
    std::vector<std::string> gone;
    for (const nfs::GateMade& m : file.made) {
        bool here = false;
        for (const RegionImport& i : imports) here |= m.key == "import:" + Utf8(i.source);
        for (const ImportedTrack& t : maps) here |= m.key == "map:" + t.name;
        if (!here) gone.push_back(m.key);
    }
    for (const std::string& key : gone) drop(key);
    for (size_t k = file.gates.size(); k-- > 0;)
        if (!file.gates[k].to.empty() && !Exists(game, file.gates[k].to)) {
            file.gates.erase(file.gates.begin() + (ptrdiff_t)k);
            ++removed;
            changed = true;
        }

    const std::string here = AreaLabel(game, region);
    nfs::GateEnd entrance;
    const bool entered = AreaEntrance(game, region, entrance);
    const auto add = [&](nfs::GateEnd target, const std::string& key) {
        // The markers of some tracks hang well over their ground (the airport's by 11 m).
        if (!GateOnGround(world, target, 40.0f)) {
            LOG_WARN("gates: no ground at %s (%.0f, %.0f, %.1f)", target.label.c_str(), target.at.x, target.at.y, target.at.z);
            return;
        }
        nfs::Gate gate;
        // Where it leads is taken as well: a map can start right at the entrance.
        nfs::GateFile standing = file;
        standing.gates.push_back({ 0, target, target });
        if (!FreeGatePlace(world, game, standing, entrance, gate.a) &&
            (!entered || Taken(standing, gate.a.at, 12.0f) || !GateOnGround(world, gate.a)))
            return;
        gate.id = file.FreeId();
        gate.a.label = target.label;
        gate.b = target;
        gate.b.label = here;
        gate.b.in = key;
        file.gates.push_back(gate);
        ++made;
        LOG_INFO("gates: %s from (%.0f, %.0f) to (%.0f, %.0f)", gate.a.label.c_str(), gate.a.at.x, gate.a.at.y, gate.b.at.x, gate.b.at.y);
    };

    for (const RegionImport& i : imports) {
        const std::string key = "import:" + Utf8(i.source);
        if (const nfs::GateMade* m = file.Made(key)) {
            if (SamePlace(*m, i.offset, i.yawDegrees)) continue;
            follow(key, *m, i.offset, i.yawDegrees);
        } else if (make) {
            const int before = made;
            bool known = false;
            for (const Place& p : kStarts) {
                if (i.source != p.region) continue;
                known = true;
                // Reached by road already.
                const Vec3 place = i.Transform().TransformPoint({ p.x, p.y, p.z });
                if (std::any_of(file.gates.begin(), file.gates.end(), [&](const nfs::Gate& g) {
                        return g.through && g.b.in == key && std::hypot(g.b.at.x - place.x, g.b.at.y - place.y) < 1500.0f; })) {
                    known = false;
                    continue;
                }
                nfs::GateEnd target;
                target.at = i.Transform().TransformPoint({ p.x, p.y, p.z });
                target.heading = Wrap(p.heading + i.yawDegrees);
                target.width = 11.0f;
                target.label = p.label;
                add(target, key);
            }
            if (known && made == before) continue;      // nothing stands there yet: tried again next time
        }
        file.made.erase(std::remove_if(file.made.begin(), file.made.end(), [&](const nfs::GateMade& m) { return m.key == key; }), file.made.end());
        file.made.push_back({ i.offset, i.yawDegrees, key });
        changed = true;
    }
    for (size_t k = 0; k < maps.size(); ++k) {
        const ImportedTrack& t = maps[k];
        const std::string key = "map:" + t.name;
        if (const nfs::GateMade* m = file.Made(key)) {
            if (SamePlace(*m, t.offset, t.yawDegrees)) continue;
            follow(key, *m, t.offset, t.yawDegrees);
            file.made.erase(std::remove_if(file.made.begin(), file.made.end(), [&](const nfs::GateMade& o) { return o.key == key; }), file.made.end());
        } else if (make && !(own && custom.empty && k == 0)) {
            // An area's first map is where the area is entered; the others are reached from it.
            nfs::GateEnd target;
            target.at = { t.startX, t.startY, t.startZ };
            target.heading = t.startHeading;
            target.width = 11.0f;
            target.label = t.name;
            add(target, key);
        }
        file.made.push_back({ t.offset, t.yawDegrees, key });
        changed = true;
    }

    for (const RegionImport& i : imports) sync.waiting += !hasGate("import:" + Utf8(i.source));
    for (size_t k = own && custom.empty ? 1 : 0; k < maps.size(); ++k) sync.waiting += !hasGate("map:" + maps[k].name);

    // An area of its own is another world to the game, behind its loading
    // screen: a gate there is made by hand only (ui/GateTools).
    if (changed) {
        sync.changed = nfs::WriteGates(game, region, file);
        if (!sync.changed) LOG_WARN("gates: %S not written", nfs::GatesPath(game, region).c_str());
    }
    return sync;
}

} // namespace io
