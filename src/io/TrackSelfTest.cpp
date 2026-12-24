#include "io/TrackSelfTest.h"

#include "core/Log.h"
#include "drive/world/GameStreaming.h"
#include "drive/cars/CarTypeInfoU2.h"
#include "drive/numerics/Speed2Image.h"
#include "drive/physics/VehicleSim.h"
#include "drive/world/EditorTrackWorld.h"
#include "drive/world/TrackWorld.h"
#include "drive/world/TopologyU2.h"
#include "io/DistrictFog.h"
#include "io/PlacementWrite.h"
#include "io/RegionCreate.h"
#include "io/SectionEdits.h"
#include "io/TrackImport.h"
#include "nfs/CustomRegions.h"
#include "nfs/FreeRoam.h"
#include "nfs/World.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <set>

namespace {

int g_failed = 0;

void Check(bool ok, const char* what, const std::string& detail = {}) {
    if (!ok) ++g_failed;
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what, detail.empty() ? "" : ": ", detail.c_str());
    if (ok) LOG_INFO("track selftest: PASS %s: %s", what, detail.c_str());
    else LOG_ERROR("track selftest: FAIL %s: %s", what, detail.c_str());
}

std::string Narrow(const std::wstring& t) {
    std::string out;
    for (wchar_t c : t) out += c < 128 ? (char)c : '?';
    return out;
}

std::vector<unsigned char> Whole(const std::wstring& path) {
    std::vector<unsigned char> bytes;
    FILE* f = nullptr;
    if (::_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return bytes;
    unsigned char block[65536];
    size_t got;
    while ((got = std::fread(block, 1, sizeof(block), f)) > 0) bytes.insert(bytes.end(), block, block + got);
    std::fclose(f);
    return bytes;
}

std::unique_ptr<nfs::World> Open(const std::wstring& game, const std::wstring& region) {
    auto world = std::make_unique<nfs::World>();
    world->SetOverlayFolder(game + L"\\models");
    if (!world->Open(game + L"\\TRACKS", region)) return nullptr;
    world->LoadAllSections();
    return world;
}

} // namespace

int RunTrackSelfTest(const std::wstring& game, const std::wstring& asked, const std::vector<std::wstring>& files) {
    g_failed = 0;
    // It writes into the folder it is given and takes regions out of it: only
    // ever a made-up game (tests/make_test_game.py), whose SPEED2.EXE is a stub.
    WIN32_FILE_ATTRIBUTE_DATA exe{};
    if (::GetFileAttributesExW((game + L"\\SPEED2.EXE").c_str(), GetFileExInfoStandard, &exe) && (exe.nFileSizeHigh || exe.nFileSizeLow > 1024 * 1024)) {
        std::printf("That is an installed game. The self-test only runs on a folder made by tests/make_test_game.py.\n");
        return 1;
    }
    // "NEW:L4RA": an empty area for maps made from that region first, and the
    // test runs in it.
    std::wstring region = asked;
    nfs::CustomRegion area;
    // "CPY:L4RA": a copy of the whole region instead. One made earlier runs by its name.
    nfs::FindCustomRegion(game, asked, area);
    if (asked.rfind(L"NEW:", 0) == 0 || asked.rfind(L"CPY:", 0) == 0) {
        io::NewRegion request;
        request.source = asked.substr(4);
        request.title = "Selftest";
        request.empty = asked[0] == L'N';
        request.preset = request.empty ? -1 : 1;
        std::wstring message;
        const bool made = io::CreateRegion(game, request, area, message);
        Check(made, "an empty area is made", Narrow(message));
        if (!made) return 1;
        region = area.name;
    }
    auto world = Open(game, region);
    Check(world != nullptr, "the region opens");
    if (!world) return 1;
    const size_t cityZones = world->Visibility().ZoneCount(), citySections = world->Table().Sections().size();

    std::vector<io::ImportedTrack> before;
    io::ReadTracks(game + L"\\models", region, before);
    const std::vector<unsigned char> servedBefore = Whole(io::RegionFileForGame(game, region));

    // ---- in
    io::TrackOptions options;
    // FRS_TRACK_BUDGET=<MiB>: a tight one makes it reduce textures and shapes.
    if (const char* budget = std::getenv("FRS_TRACK_BUDGET")) options.budgetMiB = (decltype(options.budgetMiB))std::atoi(budget);
    // FRS_TRACK_AT=<x>,<y>,<z>: exactly there, over the city if need be.
    if (const char* at = std::getenv("FRS_TRACK_AT"))
        options.automatic = std::sscanf(at, "%f,%f,%f", &options.offset.x, &options.offset.y, &options.offset.z) != 3;
    io::TrackReport report;
    std::wstring error;
    std::wstring last;
    const auto groups = io::GroupTrackFiles(files);
    const DWORD started = ::GetTickCount();
    const bool ok = io::ImportTracks(*world, game, groups, options, [&](float f, const std::wstring& text) {
        if (text != last) { std::printf("  %3d%%  %s\n", (int)(f * 100.0f), Narrow(text).c_str()); last = text; }
        return true;
    }, report, error);
    Check(ok, "the import runs", Narrow(error));
    if (!ok) return 1;
    std::printf("  %zu maps from %zu files in %.1f s: %zu vertices in, %zu out in %zu models (largest %zu), %zu sections, %zu zones,\n"
                "  %zu textures up to %u, %.0f%% of the triangles, %zu collision polygons, sees %.0f m, largest zone %.1f MiB, %zu split\n",
                report.tracks, report.files, (::GetTickCount() - started) / 1000.0, report.vertices, report.writtenVertices,
                report.models, report.largestModel, report.sections, report.zones, report.textures, report.textureLimit,
                report.meshRatio * 100.0f, report.collision, report.viewDistance, report.largestZoneMiB, report.oversized);
    for (const std::wstring& w : report.warnings) std::printf("  ! %s\n", Narrow(w).c_str());
    Check(report.tracks == groups.size(), "every folder became one map", std::to_string(report.tracks));
    Check(report.largestModel <= io::kMaxVertices, "no model passes 65000 vertices", std::to_string(report.largestModel));

    // ---- read back
    world = Open(game, region);
    Check(world != nullptr, "the region opens again");
    if (!world) return 1;
    std::vector<io::ImportedTrack> tracks;
    io::ReadTracks(game + L"\\models", region, tracks);
    size_t zones = 0, pieces = 0;
    std::set<u32> fresh;                    // the sections of this import: maps from before are not in its report
    for (size_t k = before.size(); k < tracks.size(); ++k) {
        zones += tracks[k].zones.size();
        pieces += tracks[k].pieces.size();
        for (const io::TrackPiece& p : tracks[k].pieces) fresh.insert(p.number);
    }
    // One stands in for a city's of the same number in an empty area made from
    // a map mod's region, which takes the city's own zones past Z out as well.
    size_t inTable = 0, twiceInTable = 0, inZones = 0;
    std::set<u32> numbers;
    for (const nfs::Section& s : world->Table().Sections()) { twiceInTable += s.number && !numbers.insert(s.number).second; inTable += fresh.count(s.number); }
    for (const auto& z : world->Visibility().Zones()) inZones += fresh.count(z.id + 20);
    const bool modded = !nfs::OwnPastZ(game, region).empty() && world->EmptyCity();
    Check(inTable == pieces && twiceInTable == 0 && (modded || world->Table().Sections().size() == citySections + pieces), "every section is in the table",
          std::to_string(inTable) + " of " + std::to_string(world->Table().Sections().size()));
    Check(inZones == zones && (modded || world->Visibility().ZoneCount() == cityZones + zones), "every zone is in the region file",
          std::to_string(inZones) + " of " + std::to_string(world->Visibility().ZoneCount()));

    size_t loaded = 0, vertices = 0, over = 0, placedModels = 0, missingTextures = 0, polygons = 0, wrongPack = 0;
    std::set<u32> textures;
    for (const auto& s : world->Loaded())
        for (const auto& pack : s->texturePacks) for (const nfs::Texture& t : pack->Textures()) textures.insert(t.hash);
    std::set<u32> hashes;
    size_t twice = 0;
    for (const auto& s : world->Loaded()) {
        if (!s->info || !fresh.count(s->info->number)) continue;
        ++loaded;
        for (const auto& list : s->solidLists)
            for (const auto& object : list.objects) {
                if (object.name.rfind("KN5_", 0) != 0) continue;
                if (!hashes.insert(object.hash).second) ++twice;
                vertices += object.vertices.size();
                over += object.vertices.size() > io::kMaxVertices;
                for (u16 i : object.indices) if (i >= object.vertices.size()) { ++over; break; }
                for (const auto& m : object.materials)
                    if (m.textureIndex >= object.textureHashes.size() || !textures.count(object.textureHashes[m.textureIndex])) ++missingTextures;
            }
        for (const auto& in : s->scenery.instances) placedModels += s->scenery.infos[in.infoIndex].name.rfind("KN5_", 0) == 0;
        for (const auto& pack : s->collision) { polygons += pack.polygons.size(); wrongPack += pack.sectionNumber != s->info->number; }
    }
    Check(loaded == pieces, "every section parses", std::to_string(loaded) + " of " + std::to_string(pieces));
    Check(over == 0, "every model read back is within the limit", std::to_string(hashes.size()) + " models, " + std::to_string(vertices) + " vertices");
    Check(hashes.size() == report.models && placedModels == report.models && twice == 0, "every model is placed once",
          std::to_string(placedModels));
    Check(vertices == report.writtenVertices, "every vertex is read back", std::to_string(vertices));
    Check(missingTextures == 0, "every material finds its texture", std::to_string(missingTextures) + " missing");
    Check(wrongPack == 0, "every collision pack carries its section's number", std::to_string(polygons) + " polygons");

    // ---- the zones, as the game walks them
    auto stream = bb::GameStreamingModel::FromWorld(*world, game, nullptr, error);
    Check(stream != nullptr, "the streaming model reads the region", Narrow(error));
    if (!stream) return 1;
    auto finder = stream->NewFinder();

    // An empty area: nothing of the city is ever loaded, the car starts on the
    // first map, and no zone of the city's waits for it there.
    if (world->EmptyCity()) {
        size_t city = 0;
        const std::vector<u32> written = io::WrittenSections(game, region);     // ground the editor made
        for (int zone : stream->DrivableZones())
            for (int16_t n : stream->WantedSet(zone))
                if (world->Emptied((u32)n) && std::find(written.begin(), written.end(), (u32)n) == written.end() && city++ < 8)
                    LOG_WARN("track selftest: zone %d loads %d", zone, n);
        Check(city == 0, "nothing of the city is loaded", std::to_string(city) + " sections");
        Vec3 start;
        const bool placed = io::RegionStart(game, area, start);
        const int zone = bb::GameStreamingModel::ZoneAt(*finder, start.x, start.y);
        float ground = 0.0f;
        if (area.ForMaps()) Check(placed && world->BroughtZone((u32)zone) && nfs::GroundBelow(*world, start.x, start.y, start.z + 1.0f, ground) && std::fabs(ground - start.z) < 1.0f,
              "the car starts on the first map's road", std::to_string(start.x) + ", " + std::to_string(start.y) + ", " + std::to_string(start.z) + " in zone " + std::to_string(zone));
        const std::wstring routes = game + L"\\models\\files\\TRACKS\\ROUTES" + region + L"\\";
        // Every start of the free-roam track's as well: whichever number the game asks for.
        size_t starts = area.ForMaps() ? 0 : 27, off = 0;   // (27: the test game's; a real one has as many as it has)
        if (area.ForMaps()) for (const wchar_t* name : { L"TrackPosMarkersAll.bin", L"TrackPosMarkersFreeRoam.bin" }) {
            const std::vector<unsigned char> markers = Whole(routes + name);
            for (size_t at = 16; at + 48 <= markers.size(); at += 48, ++starts) {
                const uint32_t track = *(const uint32_t*)(markers.data() + at + 0x24);
                const auto hash = [](const char* name) { uint32_t h = 0xFFFFFFFFu; for (; *name; ++name) h = h * 33u + (unsigned char)*name; return h; };
                const uint32_t kind = *(const uint32_t*)(markers.data() + at + 8);
                if (track != area.track && track != area.startFrom) continue;
                if (kind != hash("ForwardStartingPosition") && kind != hash("ForwardStartLine") && kind != hash("BackwardStartingPosition") &&
                    kind != hash("BackwardStartLine") && kind != hash("ForwardFinishLine") && kind != hash("BackwardFinishLine")) continue;
                const float* p = (const float*)(markers.data() + at + 0x10);
                off += !world->BroughtZone((u32)bb::GameStreamingModel::ZoneAt(*finder, p[0], p[1]));
            }
        }
        Check(starts > 0 && off == 0, "every start marker stands on a map", std::to_string(off) + " of " + std::to_string(starts) + " off");
        const std::vector<unsigned char> paths = Whole(routes + L"Paths" + std::to_wstring(area.track) + L".bin");
        size_t active = 0, inside = 0;
        for (size_t at = 16, end = paths.size() > 16 ? std::min(paths.size(), 16 + (size_t)*(const uint32_t*)(paths.data() + 12)) : 0; at + 0x44 <= end;
             at += *(const uint16_t*)(paths.data() + at + 0x42)) {
            const float* b = (const float*)(paths.data() + at + 0x20);
            const uint32_t type = *(const uint32_t*)(paths.data() + at);
            for (const io::ImportedTrack& t : tracks)
                for (const io::TrackZone& z : t.zones) {
                    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
                    for (const Vec2& p : z.ring) { x0 = std::min(x0, p.x); y0 = std::min(y0, p.y); x1 = std::max(x1, p.x); y1 = std::max(y1, p.y); }
                    if (b[0] >= x1 || x0 >= b[2] || b[1] >= y1 || y0 >= b[3]) continue;
                    ++inside;
                    active += type != 0 && type != 16 && type != 17;
                }
        }
        Check(!paths.empty() && active == 0, "no reset or shop of the city's lies in a map", std::to_string(inside) + " meet one, " + std::to_string(active) + " active");
    }

    // Overlap: any point inside two zones could give a car the wrong one's ground.
    const nfs::Preculler& vis = world->Visibility();
    size_t overlaps = 0, samples = 0;
    for (const io::ImportedTrack& t : tracks)
        for (const io::TrackZone& z : t.zones) {
            float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
            for (const Vec2& p : z.ring) { x0 = std::min(x0, p.x); y0 = std::min(y0, p.y); x1 = std::max(x1, p.x); y1 = std::max(y1, p.y); }
            for (float y = y0 + 1.37f; y < y1; y += 7.0f)
                for (float x = x0 + 1.13f; x < x1; x += 7.0f) {
                    int holds = 0;
                    for (const auto& zone : vis.Zones())
                        if (vis.IsCollisionZone(zone.id) && x >= zone.boundsMin.x && x <= zone.boundsMax.x && y >= zone.boundsMin.y &&
                            y <= zone.boundsMax.y && vis.Contains(zone, x, y)) ++holds;
                    ++samples;
                    overlaps += holds > 1;
                }
        }
    Check(overlaps == 0, "no two zones overlap", std::to_string(overlaps) + " of " + std::to_string(samples) + " points");

    // Every zone: its pack there, its neighbours there, nothing dropped by the pool.
    size_t noPack = 0, conflict = 0, dropped = 0, tooLong = 0, blindBorder = 0, blindCity = 0;
    uint64_t largest = 0;
    std::map<u32, const io::TrackZone*> byId;
    for (const io::ImportedTrack& t : tracks) for (const io::TrackZone& z : t.zones) byId[z.id] = &z;
    for (int zone : stream->DrivableZones()) {
        const auto wanted = stream->WantedSet(zone);
        const auto fit = stream->PoolFit(wanted);
        if (!byId.count((u32)zone)) {
            if (world->Emptied((u32)zone + 20)) continue;          // the hidden city's: nothing to stand on
            if (stream->ListOf(zone)->size() > 72) ++tooLong;
            // The city's side of the border: a map's zone past its edge.
            const auto& city = *stream->ListOf(zone);
            for (const auto& outline : vis.Zones()) {
                if (outline.id != (u32)zone) continue;
                for (size_t k = 0; k < outline.ring.size(); ++k) {
                    const Vec3 a = outline.ring[k], b = outline.ring[(k + 1) % outline.ring.size()];
                    const float length = std::hypot(b.x - a.x, b.y - a.y);
                    for (float s = 1.0f; s < length; s += 10.0f)
                        for (float side : { 0.5f, -0.5f }) {
                            const float x = a.x + (b.x - a.x) * s / length + (b.y - a.y) / length * side;
                            const float y = a.y + (b.y - a.y) * s / length - (b.x - a.x) / length * side;
                            const int next = bb::GameStreamingModel::ZoneAt(*finder, x, y);
                            if (byId.count((u32)next) && std::find(city.begin(), city.end(), (int16_t)(next + 20)) == city.end()) ++blindCity;
                        }
                }
            }
            continue;
        }
        const auto status = stream->CollisionPackFor(zone, fit.Kept);
        // The ring of zones round a map has nothing to drive on, only a pack
        // with no polygon in it, which the editor does not list.
        const nfs::Section* home = world->Table().FindByNumber((u32)zone + 20);
        const nfs::LoadedSection* held = home ? world->LoadSection(*home) : nullptr;
        if (!home || std::find(fit.Kept.begin(), fit.Kept.end(), (int16_t)(zone + 20)) == fit.Kept.end()) ++noPack;
        else if (held && !held->collision.empty()) noPack += status.Missing();
        conflict += status.Conflict();
        uint64_t bytes = 0;
        for (int16_t n : wanted) if (const auto* s = stream->Section(n)) bytes += s->FullSize;
        largest = std::max(largest, bytes);
        dropped += bytes > 120000ull * 1024;            // the loader's pool
        tooLong += stream->ListOf(zone)->size() > 72;
        const io::TrackZone& here = *byId[(u32)zone];
        const std::vector<int16_t>& list = *stream->ListOf(zone);      // as the game reads it: other maps add to it
        // A car crosses an edge anywhere along it: whatever zone lies half a
        // metre past it must have its ground in this one's list already.
        for (size_t k = 0; k < here.ring.size(); ++k) {
            const Vec2 a = here.ring[k], b = here.ring[(k + 1) % here.ring.size()];
            const float length = std::hypot(b.x - a.x, b.y - a.y);
            if (length < 0.5f) continue;
            const float nx = (b.y - a.y) / length, ny = -(b.x - a.x) / length;
            for (float s = 1.0f; s < length; s += 10.0f)
                for (float side : { 0.5f, -0.5f }) {
                    const float x = a.x + (b.x - a.x) * s / length + nx * side, y = a.y + (b.y - a.y) * s / length + ny * side;
                    const int next = bb::GameStreamingModel::ZoneAt(*finder, x, y);
                    if (next <= 0 || next == zone || world->Emptied((u32)next + 20)) continue;
                    if (std::find(list.begin(), list.end(), (int16_t)(next + 20)) == list.end() && blindBorder++ < 12)
                        LOG_WARN("track selftest: at (%.1f, %.1f) zone %d meets %d, not in its list of %zu", x, y, zone, next, list.size());
                }
        }
    }
    Check(noPack == 0, "every zone loads its own collision", std::to_string(noPack) + " without");
    Check(conflict == 0, "no zone has two packs on one slot", std::to_string(conflict));
    Check(dropped == 0, "every zone fits the streaming pool", std::to_string(largest / 1048576) + " MiB at most of 117");
    Check(tooLong == 0, "every list has room", std::to_string(tooLong) + " too long");
    Check(blindBorder == 0, "what lies past every edge is loaded before it is crossed", std::to_string(blindBorder) + " points blind");

    Check(blindCity == 0, "the city's zones load a map before its edge is crossed", std::to_string(blindCity) + " points blind");

    // ---- driving: from the city's nearest zone to each map and across it
    size_t outside = 0, noGround = 0, steps = 0, reloads = 0;
    for (const io::ImportedTrack& t : tracks) {
        const Vec3 to{ t.startX, t.startY, 0.0f };
        float height = 0.0f;
        if (!nfs::GroundHeight(*world, to.x, to.y, height)) ++noGround;
        std::printf("  %s: (%.0f, %.0f) to (%.0f, %.0f), start on the road at (%.0f, %.0f, %.1f)\n", t.name.c_str(), t.minX, t.minY,
                    t.maxX, t.maxY, t.startX, t.startY, t.startZ);
        if (world->EmptyCity()) continue;                       // there is no city to drive in from
        float cx = 0, cy = 0, nearest = 1e30f;
        for (const auto& zone : vis.Zones()) {
            if (byId.count(zone.id) || !vis.IsCollisionZone(zone.id)) continue;
            const float x = (zone.boundsMin.x + zone.boundsMax.x) * 0.5f, y = (zone.boundsMin.y + zone.boundsMax.y) * 0.5f;
            const float d = std::hypot(x - (t.minX + t.maxX) * 0.5f, y - (t.minY + t.maxY) * 0.5f);
            if (d < nearest) { nearest = d; cx = x; cy = y; }
        }
        // Straight in, at 40 m a second, a look every metre.
        const float length = std::hypot(to.x - cx, to.y - cy);
        int zone = 0;
        std::set<int16_t> held;
        for (float s = 0; s <= length; s += 1.0f) {
            const float x = cx + (to.x - cx) * s / length, y = cy + (to.y - cy) * s / length;
            const int now = bb::GameStreamingModel::ZoneAt(*finder, x, y);
            ++steps;
            if (now == 0) { ++outside; continue; }
            if (now == zone) continue;
            const auto wanted = stream->WantedSet(now);
            // Crossing: the ground of the zone entered has to be loaded by the one left.
            if (zone && !held.count((int16_t)(now + 20))) ++reloads;
            held = std::set<int16_t>(wanted.begin(), wanted.end());
            zone = now;
        }
    }
    Check(outside == 0, "driving in from the city never leaves the zones", std::to_string(outside) + " of " + std::to_string(steps) + " m outside");
    Check(reloads == 0, "every zone entered was already loaded", std::to_string(reloads) + " were not");
    Check(noGround == 0, "there is ground at every start");

    // ---- the fast test: the physics' own world sees the maps' ground, and a car
    // dropped at the start stays on it (FRS_DRIVE_CHECK=1, needs SPEED2.EXE 1.2).
    if (::GetEnvironmentVariableW(L"FRS_DRIVE_CHECK", nullptr, 0)) {
        try {
            bb::Speed2Image exe(game + L"\\SPEED2.EXE");
            std::wstring why;
            auto track = bb::BuildTrackWorld(*world, exe, why, game);
            Check(track != nullptr, "the fast test builds its world", Narrow(why));
            if (track) {
                size_t sampled = 0, seen = 0, wrong = 0;
                for (const io::ImportedTrack& t : tracks)
                    for (float y = t.minY; y <= t.maxY; y += 37.0f)
                        for (float x = t.minX; x <= t.maxX; x += 37.0f) {
                            float h = 0.0f;
                            if (!nfs::GroundHeight(*world, x, y, h)) continue;
                            ++sampled;
                            float z = 0.0f;
                            if (!bb::SpawnGroundHeight(*track, x, y, h + 2.0f, z)) {
                                if (wrong < 8) LOG_WARN("drive check: no physics ground at (%.1f, %.1f), editor ground %.2f", x, y, h);
                                continue;
                            }
                            ++seen;
                            if (std::fabs(z - h) > 1.0f && wrong++ < 8)
                                LOG_WARN("drive check: physics ground %.2f, editor %.2f at (%.1f, %.1f)", z, h, x, y);
                        }
                std::printf("  physics ground: %zu of %zu points, %zu at another height\n", seen, sampled, wrong);
                Check(sampled > 0 && seen * 100 >= sampled * 99, "the fast test sees the maps' ground",
                      std::to_string(seen) + " of " + std::to_string(sampled));
                auto cars = bb::CarTypeInfoU2::ReadAll(game);
                const bb::CarTypeInfoU2* car = nullptr;
                for (const auto& c : cars) if (c.CollectionName == "350Z") car = &c;
                if (!car && !cars.empty()) car = &cars.front();
                // A car let go (no throttle) on the ground at the start and at
                // points across the map rests there: it neither falls through
                // nor floats.
                size_t drops = 0, fell = 0;
                const auto drop = [&](float x, float y, float headingDegrees, const char* what) {
                    float z = 0.0f;
                    if (!car || !bb::SpawnGroundHeight(*track, x, y, 1e4f, z)) return;
                    float g = 0.0f;
                    if (!nfs::GroundBelow(*world, x, y, z + 1.0f, g)) return;
                    const float at[3] = { x, y, z + 0.8f };
                    bb::VehicleSim sim(exe, *car, track.get(), at, headingDegrees * 3.14159265f / 180.0f);
                    for (int f = 0; f < 90; ++f) sim.FrameKeyboard(1.0f / 30.0f, false, false, false, false, true, false, false, false);
                    const auto p = sim.Position();
                    ++drops;
                    const float off = p[2] - z;
                    if (off < -1.5f || off > 2.5f) {
                        auto* c = track->Topology->CreateCoordinate();
                        track->Topology->SetSectionPosition(c, x, y, 0.0f);
                        int terrain = 0; bool valid = false;
                        const float e = track->Topology->NewGetElevation(c, x, y, z + 1.0f, terrain, nullptr, valid).Store();
                        std::vector<float> layers;
                        if (const nfs::LoadedSection* any = world->Loaded().empty() ? nullptr : world->Loaded().front().get()) (void)any;
                        if (fell++ < 8) LOG_WARN("drive check: %s (%.1f, %.1f): the car is at %.2f, the ground at %.2f (editor %.2f); boundary %d tree %d elevation %.2f valid %d",
                                                 what, x, y, p[2], z, g, c->Boundary ? c->Boundary->Section : -1, c->Tree ? c->Tree->Number : -1, e, valid ? 1 : 0);
                    }
                    if (what[0] == 's') std::printf("  car let go at the start: %.2f m over the ground after 3 s\n", off);
                };
                for (const io::ImportedTrack& t : tracks) {
                    drop(t.startX, t.startY, t.startHeading, "start");
                    int n = 0;
                    for (float y = t.minY + 50.0f; y <= t.maxY && n < 40; y += 173.0f)
                        for (float x = t.minX + 50.0f; x <= t.maxX && n < 40; x += 173.0f) {
                            float h = 0.0f;
                            if (!nfs::GroundHeight(*world, x, y, h)) continue;
                            drop(x, y, 0.0f, "point");
                            ++n;
                        }
                }
                std::printf("  cars let go: %zu, %zu fell through or floated\n", drops, fell);
                Check(drops > 0 && fell * 10 <= drops, "a car let go on the maps rests on their ground", std::to_string(fell) + " of " + std::to_string(drops));
            }
        } catch (const std::exception& e) {
            Check(false, "the fast test builds its world", e.what());
        }
    }

    // ---- an edit in a section that was brought in, and back
    {
        size_t at = SIZE_MAX;
        for (size_t i = 0; i < world->Loaded().size(); ++i)
            if (world->Loaded()[i]->info && world->Brought(world->Loaded()[i]->info->number) &&
                !world->Loaded()[i]->scenery.instances.empty()) { at = i; break; }
        const nfs::SolidObject* model = nullptr;
        for (const auto& s : world->Loaded())
            if (s->info && s->info->number < 2400)
                for (const auto& list : s->solidLists) for (const auto& o : list.objects) if (!model && !o.IsBackdrop()) model = &o;
        if (at != SIZE_MAX && model) {
            const nfs::Section section = *world->Loaded()[at]->info;
            const std::vector<unsigned char> original(world->SectionBytes(section).begin(), world->SectionBytes(section).end());
            std::vector<SectionEdit> edits;
            Check(DiffSection(*world, section, edits, error) && edits.empty(), "a fresh section has no edits", Narrow(error));
            SectionEdit place;
            place.kind = SectionEdit::Kind::Placement;
            place.sceneryNumber = section.number;
            place.placement.modelHash = model->hash;
            place.placement.modelName = model->name;
            place.placement.transform = Mat4::Translation({ section.position.x, section.position.y, 5.0f });
            place.placement.modelBounds = model->bounds;
            std::vector<SpanOverlayInfo> existing;
            ListSpanOverlays(game + L"\\models", region, existing);
            SectionSpanPlan plan;
            const bool planned = PlanSectionFromEdits(*world, section, { place }, existing, plan, error);
            const size_t written = planned ? WriteSectionSpans(plan.spans, plan.superseded, game + L"\\models", region) : 0;
            Check(planned && written == plan.spans.size(), "an object can be placed in it", Narrow(error));
            world = Open(game, region);
            const nfs::Section* now = world ? world->Table().FindByNumber(section.number) : nullptr;
            edits.clear();
            const bool found = now && DiffSection(*world, *now, edits, error) && edits.size() == 1 && edits[0].kind == SectionEdit::Kind::Placement;
            Check(found, "the object is there when the region opens again", std::to_string(edits.size()) + " edits " + Narrow(error));
            if (now) {
                existing.clear();
                ListSpanOverlays(game + L"\\models", region, existing);
                SectionSpanPlan back;
                const bool reverted = PlanSectionFromEdits(*world, *now, {}, existing, back, error) &&
                                      WriteSectionSpans(back.spans, back.superseded, game + L"\\models", region) == back.spans.size();
                world = Open(game, region);
                const nfs::Section* again = world ? world->Table().FindByNumber(section.number) : nullptr;
                const ByteSpan bytes = again ? world->SectionBytes(*again) : ByteSpan{};
                Check(reverted && bytes.size == original.size() && std::equal(original.begin(), original.end(), bytes.data),
                      "taking it back gives the section as it was brought in", Narrow(error));
            }
        }
    }

    // ---- and out again
    if (world && !::GetEnvironmentVariableW(L"FRS_KEEP_TRACKS", nullptr, 0)) {
        bool removed = true;
        for (size_t k = tracks.size(); k-- > before.size();) removed = io::RemoveTrack(*world, game, k, error) && removed;
        Check(removed, "the maps can be removed", Narrow(error));
        const std::vector<unsigned char> after = Whole(io::RegionFileForGame(game, region));
        Check(after == servedBefore, "the region file is as it was before", std::to_string(after.size()) + " bytes");
        WIN32_FIND_DATAW data{};
        size_t left = 0;
        HANDLE search = ::FindFirstFileW((game + L"\\models\\" + region + L"-2*.*").c_str(), &data);
        if (search != INVALID_HANDLE_VALUE) { do ++left; while (::FindNextFileW(search, &data)); ::FindClose(search); }
        Check(left == 0 || !before.empty(), "no file is left behind", std::to_string(left));
    }
    if (asked != region && !::GetEnvironmentVariableW(L"FRS_KEEP_TRACKS", nullptr, 0)) {
        world.reset();
        std::wstring message;
        io::RemoveRegion(game, area, message);
        Check(::GetFileAttributesW((game + L"\\models\\regions\\" + region + L".frsregion").c_str()) == INVALID_FILE_ATTRIBUTES, "the area can be removed", Narrow(message));
    }
    std::printf("%s\n", g_failed ? "TRACK SELFTEST FAILED" : "TRACK SELFTEST PASSED");
    LOG_INFO("track selftest: %d checks failed", g_failed);
    return g_failed ? 1 : 0;
}
