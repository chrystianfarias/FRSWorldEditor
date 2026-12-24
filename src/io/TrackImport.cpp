#include "io/TrackImport.h"

#include "core/Log.h"
#include "io/CollisionEdit.h"
#include "io/DistrictFog.h"
#include "io/ImageDecode.h"
#include "io/Kn5.h"
#include "io/MeshOverlay.h"
#include "io/ModelCopy.h"
#include "io/RegionCreate.h"
#include "io/RegionImport.h"
#include "io/SectionEdits.h"
#include "io/SectionRebuild.h"
#include "io/TextureImport.h"
#include "nfs/ChunkIds.h"
#include "nfs/ChunkReader.h"
#include "nfs/Collision.h"
#include "nfs/CustomRegions.h"
#include "nfs/FreeRoam.h"
#include "nfs/SceneryEdit.h"
#include "nfs/World.h"

#include "clipper2/clipper.engine.h"
#include "meshoptimizer.h"

#include <windows.h>
#include <objbase.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace io {

namespace {

constexpr int   kFirstLetter = 27;          // '[': the letters the loader opens past Z
constexpr int   kLastLetter = 63;
constexpr int   kZonesPerLetter = 19;       // zone n's section is n + 20
constexpr int   kSharedPerLetter = 60;      // texture sections: 40..99
constexpr float kRootCell = 256.0f;
constexpr float kSmallestCell = 64.0f;
constexpr float kCollisionReach = 14.0f;    // a pack covers its zone and this much past it: a car's length and more
constexpr float kNearRing = 150.0f;         // always loaded round a zone
constexpr float kBesideReach = 250.0f;      // city and track load each other's nearest within this
constexpr float kLeastView = 380.0f;        // a zone that sees less has the textures halved instead
constexpr size_t kMaxPieces = 44;           // geometry sections in one list, below what the game's own lists hold
constexpr size_t kMaxList = 70;             // of the 72 a shipped-size list has room for
constexpr size_t kMaxMaterials = 24;        // in one model
constexpr float  kGridCell = 64.0f;          // the placement search: squares over what the game's collision reaches

// 128 of them each way over +/-4096, or 256 over a map mod's larger range.
int   GridCells() { return 128; }
float GridLow(int) { return -4096.0f; }
// What the game's collision can hold (i16 eighths of a metre), a metre in from the edge.
bool  InPlan(float x, float y) { return std::fabs(x) < 4095.0f && std::fabs(y) < 4095.0f; }

std::wstring Widen(const std::string& t) {
    if (t.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, t.c_str(), (int)t.size(), nullptr, 0);
    std::wstring out((size_t)std::max(n, 0), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, t.c_str(), (int)t.size(), out.data(), n);
    return out;
}

std::string Utf8(const std::wstring& t) {
    if (t.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, t.c_str(), (int)t.size(), nullptr, 0, nullptr, nullptr);
    std::string out((size_t)std::max(n, 0), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, t.c_str(), (int)t.size(), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring FolderOf(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : path.substr(0, slash);
}

std::wstring FileOf(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

std::wstring Lower(std::wstring t) {
    for (wchar_t& c : t) c = (wchar_t)std::towlower(c);
    return t;
}

std::wstring SpanKey(const std::wstring& region, u32 number) {
    return region + L"-" + std::to_wstring(number) + L"-stream";
}

std::string SectionName(u32 number) {
    return std::string(1, (char)('A' + number / 100 - 1)) + std::to_string(number % 100);
}

u32 Get32(const u8* p) { u32 v; std::memcpy(&v, p, 4); return v; }
void Set32(std::vector<u8>& b, size_t at, u32 v) { std::memcpy(b.data() + at, &v, 4); }

// ---------------------------------------------------------------------------
// What is being brought in
// ---------------------------------------------------------------------------

enum class Alpha : u8 { None, CutOut, Blend };

// What a triangle is painted with: a texture in one of three ways, or a colour.
struct Paint {
    int   model = -1, texture = -1;
    Alpha alpha = Alpha::None;
    u32   color = 0xFFB4B4B4u;          // without a texture
    // The texture, once read:
    u32 width = 0, height = 0;          // as it will be stored
    std::vector<u32> pixels;
    NewTexture built;
    bool usable = false;
};

struct Vertex { Vec3 p; Vec2 uv; u32 color = 0xFF808080u; };

struct Triangle { u32 v[3]; u32 paint; };

struct GroundTriangle { Vec3 c[3]; u8 surface; };
struct GroundWall { Vec3 a, b; float height; u8 surface; };

struct Cell { float x0, y0, x1, y1; };

// One zone and its section.
struct Piece {
    Cell cell{};                        // the square it was cut from
    std::vector<Vec2> ring;
    Cell box{};                         // of the ring
    std::vector<u32> triangles;         // into Track::triangles
    std::vector<nfs::CollisionPolygon> collision;
    std::vector<u32> own;               // paints whose texture it carries itself
    std::vector<u32> shared;            // texture sections it needs, into Track::shared
    std::set<u32> paints;
    u32 zone = 0, section = 0;
    size_t bytes = 0;
    std::vector<size_t> sees;           // pieces its zone loads
    std::vector<u32> list;
    float view = 0.0f;
};

struct Shared { std::vector<u32> paints; u32 section = 0; size_t bytes = 0; float x = 0, y = 0; };

struct Track {
    std::string name;
    std::vector<std::wstring> files;
    std::vector<kn5::Model> models;
    std::vector<Paint> paints;
    std::vector<Vertex> vertices;
    std::vector<Triangle> triangles;
    std::vector<GroundTriangle> ground;
    std::vector<GroundWall> walls;
    std::vector<kn5::Spawn> spawns;      // AC_START_0 and the like, placed as the meshes are
    std::vector<Piece> pieces;
    std::vector<Shared> shared;
    Vec3 offset;
    int firstLetter = 0, letters = 0;
};

// ---------------------------------------------------------------------------
// The zones already on the map, and polygons with them taken out
// ---------------------------------------------------------------------------

constexpr double kClip = 1000.0;        // the clipper works in whole millimetres

struct Taken { std::vector<Vec2> ring; Cell box; u32 id; };

Cell BoxOf(const std::vector<Vec2>& ring) {
    Cell c{ 1e30f, 1e30f, -1e30f, -1e30f };
    for (const Vec2& p : ring) {
        c.x0 = std::min(c.x0, p.x); c.y0 = std::min(c.y0, p.y);
        c.x1 = std::max(c.x1, p.x); c.y1 = std::max(c.y1, p.y);
    }
    return c;
}

bool Touch(const Cell& a, const Cell& b, float reach = 0.0f) {
    return a.x0 <= b.x1 + reach && b.x0 <= a.x1 + reach && a.y0 <= b.y1 + reach && b.y0 <= a.y1 + reach;
}

float Distance(const Cell& a, const Cell& b) {
    const float dx = std::max({ 0.0f, a.x0 - b.x1, b.x0 - a.x1 });
    const float dy = std::max({ 0.0f, a.y0 - b.y1, b.y0 - a.y1 });
    return std::sqrt(dx * dx + dy * dy);
}

bool InRing(const std::vector<Vec2>& ring, float x, float y) {
    bool in = false;
    for (size_t i = 0, j = ring.size() - 1; i < ring.size(); j = i++)
        if ((ring[i].y > y) != (ring[j].y > y) &&
            x < (ring[j].x - ring[i].x) * (y - ring[i].y) / (ring[j].y - ring[i].y) + ring[i].x)
            in = !in;
    return in;
}

// The square less every taken zone, as rings without holes: a square with a
// zone inside it is halved until none has one.
void FreeParts(const Cell& cell, const std::vector<Taken>& taken, std::vector<std::vector<Vec2>>& out, int depth = 0) {
    using namespace Clipper2Lib;
    const auto point = [](double x, double y) { return Point64((int64_t)std::llround(x * kClip), (int64_t)std::llround(y * kClip)); };
    Paths64 blocked;
    for (const Taken& t : taken) {
        if (!Touch(cell, t.box)) continue;
        Path64 path;
        for (const Vec2& p : t.ring) path.push_back(point(p.x, p.y));
        if (Area(path) < 0) std::reverse(path.begin(), path.end());
        blocked.push_back(std::move(path));
    }
    const Path64 square{ point(cell.x0, cell.y0), point(cell.x1, cell.y0), point(cell.x1, cell.y1), point(cell.x0, cell.y1) };
    if (blocked.empty()) {
        out.push_back({ { cell.x0, cell.y0 }, { cell.x1, cell.y0 }, { cell.x1, cell.y1 }, { cell.x0, cell.y1 } });
        return;
    }
    Clipper64 clipper;
    clipper.PreserveCollinear(false);
    clipper.AddSubject({ square });
    clipper.AddClip(blocked);
    Paths64 free;
    if (!clipper.Execute(ClipType::Difference, FillRule::NonZero, free)) return;
    const bool holes = std::any_of(free.begin(), free.end(), [](const Path64& p) { return Area(p) < 0; });
    if (holes && depth < 6) {
        Cell a = cell, b = cell;
        if (cell.x1 - cell.x0 >= cell.y1 - cell.y0) a.x1 = b.x0 = (cell.x0 + cell.x1) * 0.5f;
        else a.y1 = b.y0 = (cell.y0 + cell.y1) * 0.5f;
        FreeParts(a, taken, out, depth + 1);
        FreeParts(b, taken, out, depth + 1);
        return;
    }
    for (const Path64& path : free) {
        if (Area(path) < 4.0 * kClip * kClip || path.size() < 3) continue;   // less than 4 square metres: nothing stands on it
        std::vector<Vec2> ring;
        for (const Point64& p : path) ring.push_back({ (float)((double)p.x / kClip), (float)((double)p.y / kClip) });
        out.push_back(std::move(ring));
    }
}

// ---------------------------------------------------------------------------
// Reading: the files as one soup of triangles and one of collision
// ---------------------------------------------------------------------------

// The placement Assetto Corsa gives a track's files (models.ini beside them):
// POSITION in its own axes and ROTATION in degrees, almost always zero.
struct Placed { Vec3 position; float heading = 0.0f; };

std::map<std::wstring, Placed> ReadModelsIni(const std::wstring& folder) {
    std::map<std::wstring, Placed> out;
    WIN32_FIND_DATAW found{};
    HANDLE search = ::FindFirstFileW((folder + L"\\models*.ini").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) return out;
    do {
        std::ifstream in(folder + L"\\" + found.cFileName);
        std::string line;
        std::wstring file;
        Placed placed;
        const auto keep = [&] { if (!file.empty()) out.emplace(Lower(FileOf(file)), placed); file.clear(); placed = {}; };
        while (std::getline(in, line)) {
            line = line.substr(0, line.find(';'));
            if (!line.empty() && line[0] == '[') { keep(); continue; }
            const size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string key = line.substr(0, eq), value = line.substr(eq + 1);
            const auto trim = [](std::string& t) {
                while (!t.empty() && std::isspace((unsigned char)t.back())) t.pop_back();
                while (!t.empty() && std::isspace((unsigned char)t.front())) t.erase(0, 1);
            };
            trim(key);
            trim(value);
            float a = 0, b = 0, c = 0;
            if (key == "FILE") file = Widen(value);
            else if (key == "POSITION" && std::sscanf(value.c_str(), "%f,%f,%f", &a, &b, &c) == 3) placed.position = { a, -c, b };
            else if (key == "ROTATION" && std::sscanf(value.c_str(), "%f,%f,%f", &a, &b, &c) >= 1) placed.heading = a;
        }
        keep();
    } while (::FindNextFileW(search, &found));
    ::FindClose(search);
    return out;
}

// The game's surface for an Assetto Corsa surface key (the letters after the
// number in a solid mesh's name).
u8 SurfaceOf(const std::string& key, bool& wall) {
    const auto has = [&](const char* text) { return key.find(text) != std::string::npos; };
    wall = has("WALL") || has("BARRIER") || has("FENCE") || has("GUARD");
    if (wall) return nfs::kSurfaceSolidWall;
    if (has("GRASS") || has("GRS")) return nfs::kSurfaceGrass;
    if (has("GRAVEL") || has("SAND")) return 0x09;
    if (has("DIRT") || has("EARTH") || has("MUD")) return 0x08;
    if (has("KERB") || has("CURB") || has("RUMBLE")) return 0x0A;         // rough road
    if (has("COBBLE") || has("PAVE")) return 0x0B;
    if (has("SIDEWALK") || has("CONCRETE")) return nfs::kSurfaceSidewalk;
    if (has("WOOD")) return 0x11;
    if (has("METAL") || has("GRATE")) return 0x19;
    return nfs::kSurfaceRoad;
}

struct CornerKey {
    i32 x, y, z;
    bool operator==(const CornerKey& o) const { return x == o.x && y == o.y && z == o.z; }
};
struct CornerHash {
    size_t operator()(const CornerKey& k) const {
        u64 h = 1469598103934665603ull;
        for (i32 v : { k.x, k.y, k.z }) h = (h ^ (u32)v) * 1099511628211ull;
        return (size_t)h;
    }
};
CornerKey KeyOf(const Vec3& p) {
    return { (i32)std::lround(p.x * 100.0f), (i32)std::lround(p.y * 100.0f), (i32)std::lround(p.z * 100.0f) };
}

// Collision out of one mesh. Race tracks have a corner every metre, where the
// game's own ground has one every ten: flat runs are joined first (nothing
// moves by more than `tolerance`), which is what keeps the wheels' search and
// the car's list of near polygons short.
void AddCollision(const kn5::Mesh& mesh, bool named, Track& track, std::unordered_set<u64>& wallsSeen) {
    bool wallKey = false;
    const u8 surface = named ? SurfaceOf(mesh.surface, wallKey) : nfs::kSurfaceRoad;

    std::unordered_map<CornerKey, u32, CornerHash> welded;
    std::vector<Vec3> corners;
    std::vector<u32> indices;
    std::vector<u32> remap(mesh.positions.size());
    for (size_t v = 0; v < mesh.positions.size(); ++v) {
        const auto [at, fresh] = welded.emplace(KeyOf(mesh.positions[v]), (u32)corners.size());
        if (fresh) corners.push_back(mesh.positions[v]);
        remap[v] = at->second;
    }
    for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
        const u32 a = remap[mesh.indices[t]], b = remap[mesh.indices[t + 1]], c = remap[mesh.indices[t + 2]];
        if (a == b || b == c || c == a) continue;
        indices.insert(indices.end(), { a, b, c });
    }
    if (indices.size() > 300) {
        std::vector<u32> fewer(indices.size());
        const size_t kept = meshopt_simplify(fewer.data(), indices.data(), indices.size(), &corners[0].x, corners.size(),
                                             sizeof(Vec3), indices.size() / 12, 0.03f,
                                             meshopt_SimplifyLockBorder | meshopt_SimplifyErrorAbsolute, nullptr);
        if (kept >= 3) { fewer.resize(kept); indices = std::move(fewer); }
    }

    for (size_t t = 0; t + 2 < indices.size(); t += 3) {
        const Vec3 c[3] = { corners[indices[t]], corners[indices[t + 1]], corners[indices[t + 2]] };
        const Vec3 cross = Cross(c[1] - c[0], c[2] - c[0]);
        const float area = Length(cross);
        if (area < 1e-4f) continue;
        const float up = cross.z / area;
        // Drawn meshes stand in for the solid ones a track without any lacks:
        // only what faces up, or stands as tall as a kerb a car cannot climb.
        if (!named && up < -0.1f) continue;
        if (std::fabs(up) >= 0.35f) {
            // A solid mesh is driven on from above whichever way it was wound;
            // a wall's top and underside are left to its sides.
            if (wallKey && up < 0.0f) continue;
            track.ground.push_back({ { c[0], c[1], c[2] }, wallKey ? nfs::kSurfaceSolidWall : surface });
            continue;
        }
        // A face that stands: a wall along its longest side seen from above,
        // from its foot to its top. The two triangles of one panel make the
        // same wall, kept once.
        int from = 0, to = 1;
        float longest = -1.0f;
        for (int i = 0; i < 3; ++i) {
            const int j = (i + 1) % 3;
            const float dx = c[j].x - c[i].x, dy = c[j].y - c[i].y, d = dx * dx + dy * dy;
            if (d > longest) { longest = d; from = i; to = j; }
        }
        const float foot = std::min({ c[0].z, c[1].z, c[2].z }), top = std::max({ c[0].z, c[1].z, c[2].z });
        if (longest < 0.15f * 0.15f || top - foot < (named ? 0.05f : 0.4f)) continue;
        Vec3 a = c[from], b = c[to];
        // Each end's own foot, so a wall on a slope follows it.
        const auto footAt = [&](const Vec3& p) {
            float z = p.z;
            for (const Vec3& q : c)
                if (std::fabs(q.x - p.x) < 0.05f && std::fabs(q.y - p.y) < 0.05f) z = std::min(z, q.z);
            return z;
        };
        a.z = footAt(a);
        b.z = footAt(b);
        const float height = std::clamp(top - std::max(a.z, b.z), 0.25f, 60.0f);
        const auto q = [](float v) { return (u64)(u32)(i32)std::lround(v * 8.0f); };
        u64 ka = q(a.x) * 0x9E3779B97F4A7C15ull ^ q(a.y) * 0xC2B2AE3D27D4EB4Full;
        u64 kb = q(b.x) * 0x9E3779B97F4A7C15ull ^ q(b.y) * 0xC2B2AE3D27D4EB4Full;
        if (ka > kb) std::swap(ka, kb);
        const u64 key = (ka * 31 + kb) ^ (q(std::floor(std::min(a.z, b.z) / 2.0f)) << 40);
        if (!wallsSeen.insert(key).second) continue;
        track.walls.push_back({ a, b, height, nfs::kSurfaceSolidWall });
    }
}

bool IsSky(const kn5::Mesh& mesh, const kn5::Material* material) {
    std::string name = mesh.name;
    for (char& c : name) c = (char)::toupper((unsigned char)c);
    return (material && material->shader == "ksSky") || name.find("SKYBOX") != std::string::npos ||
           name.find("SKYDOME") != std::string::npos;
}

// A triangle wider than a zone would stand in one and vanish from the others:
// halved along its longest side until it does not.
void AddTriangle(Track& track, const Triangle& t, int depth = 0) {
    const Vec3 &a = track.vertices[t.v[0]].p, &b = track.vertices[t.v[1]].p, &c = track.vertices[t.v[2]].p;
    const float d[3] = { Length(b - a), Length(c - b), Length(a - c) };
    const int k = d[0] >= d[1] && d[0] >= d[2] ? 0 : d[1] >= d[2] ? 1 : 2;
    if (d[k] < 220.0f || depth > 10) { track.triangles.push_back(t); return; }
    const Vertex from = track.vertices[t.v[k]], to = track.vertices[t.v[(k + 1) % 3]];
    Vertex middle;
    middle.p = (from.p + to.p) * 0.5f;
    middle.uv = { (from.uv.x + to.uv.x) * 0.5f, (from.uv.y + to.uv.y) * 0.5f };
    middle.color = from.color;
    const u32 m = (u32)track.vertices.size();
    track.vertices.push_back(middle);
    Triangle one = t, two = t;
    one.v[(k + 1) % 3] = m;
    two.v[k] = m;
    AddTriangle(track, one, depth + 1);
    AddTriangle(track, two, depth + 1);
}

// The holes in a track's solid ground, filled from what is drawn there: every
// drawn surface that faces up and has no solid ground within two metres above
// or below it becomes ground (simplified, as the solid meshes are).
size_t FillGaps(Track& track, const std::vector<std::pair<size_t, size_t>>& drawn) {
    constexpr float kCell = 4.0f;
    std::unordered_map<u64, std::vector<std::pair<float, float>>> solid;   // 4 m squares -> z ranges
    const auto key = [](int x, int y) { return ((u64)(u32)x << 32) | (u32)y; };
    for (const GroundTriangle& g : track.ground) {
        float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f, z0 = 1e30f, z1 = -1e30f;
        for (const Vec3& c : g.c) {
            x0 = std::min(x0, c.x); y0 = std::min(y0, c.y); x1 = std::max(x1, c.x); y1 = std::max(y1, c.y);
            z0 = std::min(z0, c.z); z1 = std::max(z1, c.z);
        }
        if (x1 - x0 > 400.0f || y1 - y0 > 400.0f) continue;
        for (int y = (int)std::floor(y0 / kCell); y <= (int)std::floor(y1 / kCell); ++y)
            for (int x = (int)std::floor(x0 / kCell); x <= (int)std::floor(x1 / kCell); ++x) solid[key(x, y)].push_back({ z0, z1 });
    }
    const auto covered = [&](const Vec3& p) {
        const auto found = solid.find(key((int)std::floor(p.x / kCell), (int)std::floor(p.y / kCell)));
        if (found == solid.end()) return false;
        for (const auto& [z0, z1] : found->second)
            if (p.z > z0 - 2.0f && p.z < z1 + 2.0f) return true;
        return false;
    };
    size_t added = 0;
    for (const auto& [model, index] : drawn) {
        const kn5::Mesh& mesh = track.models[model].meshes[index];
        if (mesh.physical || mesh.indices.size() < 3) continue;
        std::string name = mesh.name;
        const kn5::Material* material = mesh.material >= 0 ? &track.models[model].materials[(size_t)mesh.material] : nullptr;
        if (material) name += " " + material->name;
        for (char& c : name) c = (char)std::toupper((unsigned char)c);
        // Things that are not ground even where they face up.
        bool skip = false;
        for (const char* word : { "TREE", "BUSH", "LEAF", "PEOPLE", "CROWD", "FLAG", "SKY", "CLOUD", "GLASS", "WINDOW", "CAR_", "LIGHT", "SHADOW" })
            skip |= name.find(word) != std::string::npos;
        if (skip) continue;
        const bool road = name.find("ROAD") != std::string::npos || name.find("ASPH") != std::string::npos ||
                          name.find("TARMAC") != std::string::npos || name.find("PIT") != std::string::npos;
        std::vector<u32> indices = mesh.indices;
        if (indices.size() > 300) {
            std::vector<u32> fewer(indices.size());
            const size_t kept = meshopt_simplify(fewer.data(), indices.data(), indices.size(), &mesh.positions[0].x,
                                                 mesh.positions.size(), sizeof(Vec3), indices.size() / 16, 0.08f,
                                                 meshopt_SimplifyLockBorder | meshopt_SimplifyErrorAbsolute, nullptr);
            if (kept >= 3) { fewer.resize(kept); indices = std::move(fewer); }
        }
        for (size_t t = 0; t + 2 < indices.size(); t += 3) {
            const Vec3 c[3] = { mesh.positions[indices[t]], mesh.positions[indices[t + 1]], mesh.positions[indices[t + 2]] };
            const Vec3 cross = Cross(c[1] - c[0], c[2] - c[0]);
            const float area = Length(cross);
            if (area < 1e-3f || cross.z / area < 0.55f) continue;           // only what faces up
            const Vec3 middle = (c[0] + c[1] + c[2]) * (1.0f / 3.0f);
            if (covered(middle) && covered(c[0]) && covered(c[1]) && covered(c[2])) continue;
            track.ground.push_back({ { c[0], c[1], c[2] }, road ? nfs::kSurfaceRoad : nfs::kSurfaceGrass });
            ++added;
        }
    }
    return added;
}

// A layer drawn over another surface: the groove and skid marks laid on the
// road, painted lines, decals. Assetto Corsa draws these with a depth bias;
// the game has none, so on the same plane as the road under them they
// flicker. They are lifted a little off it instead (kOverlayLift).
constexpr float kOverlayLift = 0.035f;

bool IsOverlay(const kn5::Mesh& mesh, const kn5::Material* material) {
    if (material && material->alphaBlend) return true;
    std::string text = mesh.name;
    if (material) text += " " + material->name + " " + material->shader;
    for (char& c : text) c = (char)std::tolower((unsigned char)c);
    static const char* const kWords[] = { "groove", "decal", "skid", "rubber", "tyremark", "tiremark", "marks", "sticker" };
    for (const char* word : kWords) if (text.find(word) != std::string::npos) return true;
    return false;
}

// The same triangle drawn twice -- by two layouts of a track both added, or a
// file and its copy -- flickers, two surfaces in one place. The later copy is
// left out. Triangles count as the same when their corners agree to 2 cm.
size_t DropDuplicateTriangles(Track& track) {
    if (track.triangles.size() < 2) return 0;
    const auto key = [&](const Triangle& t) {
        u64 corner[3];
        for (int k = 0; k < 3; ++k) {
            const Vec3& p = track.vertices[t.v[k]].p;
            const u64 x = (u64)(i64)std::llround(p.x * 50.0) & 0x1FFFFF, y = (u64)(i64)std::llround(p.y * 50.0) & 0x1FFFFF,
                      z = (u64)(i64)std::llround(p.z * 50.0) & 0x1FFFFF;
            corner[k] = x | (y << 21) | (z << 42);
        }
        std::sort(corner, corner + 3);
        u64 h = 1469598103934665603ull;
        for (u64 c : corner) h = (h ^ c) * 1099511628211ull, h ^= h >> 29;
        return h;
    };
    std::vector<std::pair<u64, u32>> keys(track.triangles.size());
    for (size_t k = 0; k < track.triangles.size(); ++k) keys[k] = { key(track.triangles[k]), (u32)k };
    std::sort(keys.begin(), keys.end());
    std::vector<bool> drop(track.triangles.size(), false);
    size_t dropped = 0;
    for (size_t k = 1; k < keys.size(); ++k)
        if (keys[k].first == keys[k - 1].first) { drop[keys[k].second] = true; ++dropped; }
    if (!dropped) return 0;
    size_t kept = 0;
    for (size_t k = 0; k < track.triangles.size(); ++k) if (!drop[k]) track.triangles[kept++] = track.triangles[k];
    track.triangles.resize(kept);
    return dropped;
}

bool ReadTrack(Track& track, const TrackOptions& options, TrackReport& report, std::wstring& error,
               const std::function<bool(float, const std::wstring&)>& progress) {
    std::map<std::wstring, Placed> placed = ReadModelsIni(FolderOf(track.files.front()));
    const float yaw = options.yawDegrees * kPi / 180.0f;
    std::unordered_set<u64> wallsSeen;
    bool anyNamed = false;
    std::vector<std::pair<size_t, size_t>> drawn;           // for collision when nothing is named solid

    for (size_t f = 0; f < track.files.size(); ++f) {
        if (!progress((float)f / (float)track.files.size(), FileOf(track.files[f]))) return false;
        kn5::Model model;
        std::wstring why;
        if (!kn5::Read(track.files[f], model, why)) {
            error = FileOf(track.files[f]) + L": " + why;
            return false;
        }
        Placed at;
        if (const auto found = placed.find(Lower(FileOf(track.files[f]))); found != placed.end()) at = found->second;
        const float heading = at.heading * kPi / 180.0f;
        const auto move = [&](const Vec3& v, bool direction) {
            const float c1 = std::cos(heading), s1 = std::sin(heading);
            Vec3 p{ v.x * c1 - v.y * s1, v.x * s1 + v.y * c1, v.z };
            if (!direction) p = (p + at.position) * options.scale;
            const float c2 = std::cos(yaw), s2 = std::sin(yaw);
            return Vec3{ p.x * c2 - p.y * s2, p.x * s2 + p.y * c2, p.z };
        };
        report.vertices += model.VertexCount();
        report.triangles += model.TriangleCount();
        ++report.files;

        for (const kn5::Spawn& spawn : model.spawns) {
            kn5::Spawn placedSpawn = spawn;
            placedSpawn.position = move(spawn.position, false);
            placedSpawn.forward = move(spawn.forward, true);
            track.spawns.push_back(placedSpawn);
        }
        std::map<std::tuple<int, int, u32>, u32> paintOf;   // texture, alpha, colour
        const int modelIndex = (int)track.models.size();
        for (kn5::Mesh& mesh : model.meshes) {
            for (Vec3& p : mesh.positions) p = move(p, false);
            for (Vec3& n : mesh.normals) n = move(n, true);
        }
        for (size_t m = 0; m < model.meshes.size(); ++m) {
            const kn5::Mesh& mesh = model.meshes[m];
            const kn5::Material* material = mesh.material >= 0 ? &model.materials[(size_t)mesh.material] : nullptr;
            if (IsSky(mesh, material)) continue;
            if (mesh.physical) {
                anyNamed = true;
                if (options.collision) AddCollision(mesh, true, track, wallsSeen);
            }
            if (!mesh.visible) continue;
            if (!material || !(material->alphaBlend || material->alphaTest)) drawn.push_back({ (size_t)modelIndex, m });

            const int texture = material ? material->texture : -1;
            const Alpha alpha = !material ? Alpha::None : material->alphaTest ? Alpha::CutOut
                                                        : material->alphaBlend ? Alpha::Blend : Alpha::None;
            u32 color = 0;
            if (texture < 0) {
                const u32 v = (u32)std::clamp((material ? material->diffuse : 0.6f) * 255.0f, 40.0f, 220.0f) & 0xF0u;
                color = 0xFF000000u | v * 0x010101u;
            }
            const auto [slot, fresh] = paintOf.emplace(std::make_tuple(texture, (int)alpha, color), (u32)track.paints.size());
            if (fresh) {
                Paint paint;
                paint.model = modelIndex;
                paint.texture = texture;
                paint.alpha = texture < 0 ? Alpha::None : alpha;
                paint.color = color;
                track.paints.push_back(std::move(paint));
            }
            const u32 base = (u32)track.vertices.size();
            const float lift = IsOverlay(mesh, material) ? kOverlayLift : 0.0f;
            if (lift > 0.0f) ++report.overlays;
            for (size_t v = 0; v < mesh.positions.size(); ++v) {
                Vertex vertex;
                vertex.p = mesh.positions[v] + mesh.normals[v] * lift;
                vertex.uv = mesh.uvs[v];
                // The game has no lights on the track: what little there is, is
                // baked here -- the sky from above, a softer side. 0x80 shows
                // a texture as it is (the game doubles it).
                const Vec3& n = mesh.normals[v];
                const float light = (0.80f + 0.20f * n.z + 0.05f * n.x) * options.brightness;
                const u32 grey = (u32)std::clamp(light * 128.0f, 8.0f, 255.0f);
                vertex.color = 0xFF000000u | grey * 0x010101u;
                track.vertices.push_back(vertex);
            }
            for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3)
                AddTriangle(track, { { base + mesh.indices[t], base + mesh.indices[t + 1], base + mesh.indices[t + 2] }, slot->second });
        }
        track.models.push_back(std::move(model));
    }
    // No mesh of any file is named solid: what is drawn is made solid.
    if (options.collision && !anyNamed) {
        for (const auto& [model, mesh] : drawn) AddCollision(track.models[model].meshes[mesh], false, track, wallsSeen);
        report.warnings.push_back(Widen(track.name) + L": no mesh is marked solid in it, so the collision was made from what is drawn.");
    }
    if (options.collision && options.fillGaps && anyNamed) {
        const size_t filled = FillGaps(track, drawn);
        LOG_INFO("tracks: %s: %zu drawn ground triangles made solid where the solid meshes leave holes", track.name.c_str(), filled);
    }
    for (kn5::Model& model : track.models) { model.meshes.clear(); model.meshes.shrink_to_fit(); }
    const size_t duplicates = DropDuplicateTriangles(track);
    report.duplicates += duplicates;
    if (duplicates) LOG_INFO("tracks: %s: %zu triangles drawn twice in one place left out", track.name.c_str(), duplicates);
    if (duplicates > 2000)
        report.warnings.push_back(Widen(track.name) + L": " + std::to_wstring(duplicates) +
                                  L" triangles were drawn twice in the same place (two layouts of the track added together?); the copies were left out.");
    if (track.triangles.empty()) {
        error = Widen(track.name) + L": nothing in it is drawn.";
        return false;
    }
    if (options.collision && track.ground.empty())
        report.warnings.push_back(Widen(track.name) + L": it has no ground to drive on.");
    return true;
}

// ---------------------------------------------------------------------------
// Placing
// ---------------------------------------------------------------------------

struct Grid {
    std::vector<u8> on = std::vector<u8>((size_t)GridCells() * (size_t)GridCells(), 0);
    static int Of(float v, int axis) { return (int)std::floor((v - GridLow(axis)) / kGridCell); }
    static bool In(int x, int y) { return x >= 0 && y >= 0 && x < GridCells() && y < GridCells(); }
    void Add(float x, float y) { const int a = Of(x, 0), b = Of(y, 1); if (In(a, b)) on[(size_t)b * (size_t)GridCells() + (size_t)a] = 1; }
};

Grid TakenGrid(const std::vector<Taken>& taken) {
    Grid grid;
    for (const Taken& t : taken) {
        for (float y = t.box.y0; y <= t.box.y1 + 8.0f; y += 16.0f)
            for (float x = t.box.x0; x <= t.box.x1 + 8.0f; x += 16.0f)
                if (InRing(t.ring, x, y)) grid.Add(x, y);
        for (size_t k = 0; k < t.ring.size(); ++k) {
            const Vec2 a = t.ring[k], b = t.ring[(k + 1) % t.ring.size()];
            const int steps = std::max(1, (int)(std::hypot(b.x - a.x, b.y - a.y) / 16.0f));
            for (int s = 0; s <= steps; ++s)
                grid.Add(a.x + (b.x - a.x) * (float)s / (float)steps, a.y + (b.y - a.y) * (float)s / (float)steps);
        }
    }
    return grid;
}

// The free spot next to what is there, nearest to `beside`. Everything the
// track draws stays inside the range the game's collision reaches when there
// is any place where it does.
// `hidden`: zones of a city an empty region does without. Free too, but what
// lies off them needs nothing taken out of the region file: used when the map
// has no room beside them.
Vec3 FindPlace(const Track& track, const std::vector<Taken>& taken, const std::vector<Taken>& hidden, const Vec3& beside) {
    const Grid blocked = TakenGrid(taken), city = TakenGrid(hidden);
    // How far every square is from a taken one, in squares (two passes, chamfer).
    const size_t kGridCells = (size_t)GridCells();
    const double lowGridX = GridLow(0), lowGridY = GridLow(1);
    std::vector<float> away(kGridCells * kGridCells, 1e6f);
    const int n = (int)kGridCells;
    for (size_t k = 0; k < away.size(); ++k) if (blocked.on[k]) away[k] = 0.0f;
    const auto relax = [&](int x, int y, int dx, int dy, float step) {
        if (Grid::In(x + dx, y + dy))
            away[(size_t)y * kGridCells + (size_t)x] = std::min(away[(size_t)y * kGridCells + (size_t)x],
                                                               away[(size_t)(y + dy) * kGridCells + (size_t)(x + dx)] + step);
    };
    for (int y = 0; y < n; ++y) for (int x = 0; x < n; ++x) { relax(x, y, -1, 0, 1); relax(x, y, 0, -1, 1); relax(x, y, -1, -1, 1.414f); relax(x, y, 1, -1, 1.414f); }
    for (int y = n - 1; y >= 0; --y) for (int x = n - 1; x >= 0; --x) { relax(x, y, 1, 0, 1); relax(x, y, 0, 1, 1); relax(x, y, 1, 1, 1.414f); relax(x, y, -1, 1, 1.414f); }

    // The track's own squares, from its lowest corner: the ground first, a
    // backdrop hill a kilometre off should not push the road out of range.
    std::set<std::pair<int, int>> ground, all;
    float lowX = 1e30f, lowY = 1e30f;
    for (const Triangle& t : track.triangles) { const Vec3& p = track.vertices[t.v[0]].p; lowX = std::min(lowX, p.x); lowY = std::min(lowY, p.y); }
    lowX = std::floor(lowX / kGridCell) * kGridCell;
    lowY = std::floor(lowY / kGridCell) * kGridCell;
    const auto square = [&](const Vec3& p) {
        return std::make_pair((int)std::floor((p.x - lowX) / kGridCell), (int)std::floor((p.y - lowY) / kGridCell));
    };
    for (const Triangle& t : track.triangles) for (u32 v : t.v) all.insert(square(track.vertices[v].p));
    for (const GroundTriangle& g : track.ground) for (const Vec3& c : g.c) ground.insert(square(c));
    if (ground.empty()) ground = all;
    // Thinned when there are thousands: the search visits them for every spot.
    std::vector<std::pair<int, int>> cells(all.begin(), all.end()), floor(ground.begin(), ground.end());
    float cx = 0, cy = 0;
    for (const auto& c : floor) { cx += (float)c.first; cy += (float)c.second; }
    cx /= (float)floor.size();
    cy /= (float)floor.size();
    int wide = 0, high = 0;
    for (const auto& c : cells) { wide = std::max(wide, c.first); high = std::max(high, c.second); }

    double best = 1e30;
    int bestX = 0, bestY = 0;
    for (int oy = -high; oy < n; ++oy)
        for (int ox = -wide; ox < n; ++ox) {
            const double mx = (ox + cx + 0.5) * kGridCell + lowGridX - beside.x, my = (oy + cy + 0.5) * kGridCell + lowGridY - beside.y;
            double cost = std::sqrt(mx * mx + my * my) * 0.2;
            if (cost >= best) continue;
            double outside = 0, over = 0, gap = 1e6;
            for (const auto& c : floor) if (!Grid::In(c.first + ox, c.second + oy)) outside += 1;
            cost += outside * 3000.0;
            if (cost >= best) continue;
            for (const auto& c : cells) {
                const int x = c.first + ox, y = c.second + oy;
                if (!Grid::In(x, y)) { over += 0.05; continue; }
                const float d = away[(size_t)y * kGridCells + (size_t)x];
                if (d < 1.0f) over += 1;
                else if (!hidden.empty() && city.on[(size_t)y * kGridCells + (size_t)x]) over += 0.02;
                gap = std::min<double>(gap, d);
            }
            cost += over * 2000.0;
            // One square between them, not more: near enough to drive across.
            if (gap < 1e5) cost += std::fabs(gap - 2.0) * 40.0;
            if (cost < best) { best = cost; bestX = ox; bestY = oy; }
        }
    return { (float)bestX * kGridCell + (float)lowGridX - lowX, (float)bestY * kGridCell + (float)lowGridY - lowY, 0.0f };
}

// The height that brings the track's ground level with the city's where the
// two are closest.
float FindHeight(const nfs::World& world, const Track& track, const std::vector<Taken>& taken) {
    if (track.ground.empty()) return 0.0f;
    // With no ground to meet, a map stands a little over the game's zero:
    // some are modelled at their real height, hundreds of metres up.
    const auto alone = [&] {
        double sum = 0;
        for (const GroundTriangle& g : track.ground) sum += (g.c[0].z + g.c[1].z + g.c[2].z) / 3.0;
        return world.EmptyCity() ? 30.0f - (float)(sum / (double)track.ground.size()) : 0.0f;
    };
    if (taken.empty()) return alone();
    // The track's ground averaged by square, then the pair of squares closest
    // to a zone with ground in it.
    std::map<std::pair<int, int>, std::pair<double, int>> own;
    for (const GroundTriangle& g : track.ground) {
        const Vec3 m = (g.c[0] + g.c[1] + g.c[2]) * (1.0f / 3.0f) + track.offset;
        auto& slot = own[{ Grid::Of(m.x, 0), Grid::Of(m.y, 1) }];
        slot.first += m.z;
        ++slot.second;
    }
    std::vector<std::tuple<float, float, float, float>> pairs;    // distance, city x, y, own height
    for (const auto& [cell, sum] : own) {
        const float x = ((float)cell.first + 0.5f) * kGridCell + GridLow(0), y = ((float)cell.second + 0.5f) * kGridCell + GridLow(1);
        for (const Taken& t : taken) {
            const Cell here{ x, y, x, y };
            const float d = Distance(here, t.box);
            if (d > 900.0f) continue;
            const float px = std::clamp(x, t.box.x0, t.box.x1), py = std::clamp(y, t.box.y0, t.box.y1);
            pairs.push_back({ d, px, py, (float)(sum.first / sum.second) });
        }
    }
    std::sort(pairs.begin(), pairs.end());
    for (size_t k = 0; k < pairs.size() && k < 400; ++k) {
        const auto& [d, x, y, z] = pairs[k];
        for (float r : { 0.0f, 12.0f, 30.0f, 60.0f })
            for (int a = 0; a < (r > 0.0f ? 8 : 1); ++a) {
                float height = 0.0f;
                if (nfs::GroundHeight(world, x + r * std::cos((float)a * 0.785398f), y + r * std::sin((float)a * 0.785398f), height))
                    return height - z;
            }
    }
    return alone();
}

// ---------------------------------------------------------------------------
// Cutting it into pieces
// ---------------------------------------------------------------------------

struct Square { std::vector<u32> triangles, ground; };      // what stands in one, by the middle of each triangle

Vec3 MiddleOf(const Track& track, u32 triangle) {
    const Triangle& t = track.triangles[triangle];
    return (track.vertices[t.v[0]].p + track.vertices[t.v[1]].p + track.vertices[t.v[2]].p) * (1.0f / 3.0f);
}
Vec3 MiddleOf(const GroundTriangle& g) { return (g.c[0] + g.c[1] + g.c[2]) * (1.0f / 3.0f); }

// The collision of one section is indexed with 16-bit counts, over cells that
// each list every polygon in them: far fewer than those hold go in one.
constexpr size_t kMostGround = 9000;

void Split(const Track& track, const Cell& cell, Square square, size_t mostTriangles, float smallest,
           std::vector<std::pair<Cell, std::vector<u32>>>& out) {
    const float side = cell.x1 - cell.x0;
    const bool heavy = square.triangles.size() > mostTriangles, dense = square.ground.size() > kMostGround;
    // Dense collision is a hard limit of the file, a heavy picture only slow.
    if (!(heavy && side > smallest * 1.01f) && !(dense && side > 20.0f)) {
        out.push_back({ cell, std::move(square.triangles) });
        return;
    }
    const float mx = (cell.x0 + cell.x1) * 0.5f, my = (cell.y0 + cell.y1) * 0.5f;
    Square part[4];
    const auto quarter = [&](const Vec3& m) { return (m.x >= mx ? 1 : 0) + (m.y >= my ? 2 : 0); };
    for (u32 t : square.triangles) part[quarter(MiddleOf(track, t))].triangles.push_back(t);
    for (u32 g : square.ground) part[quarter(MiddleOf(track.ground[g]))].ground.push_back(g);
    const Cell cells[4] = { { cell.x0, cell.y0, mx, my }, { mx, cell.y0, cell.x1, my }, { cell.x0, my, mx, cell.y1 }, { mx, my, cell.x1, cell.y1 } };
    for (int k = 0; k < 4; ++k) Split(track, cells[k], std::move(part[k]), mostTriangles, smallest, out);
}

using CellList = std::vector<std::pair<Cell, std::vector<u32>>>;

// The pieces those squares make: the free ground in each, with what is drawn there.
bool Assemble(Track& track, const std::vector<Taken>& taken, CellList& cells) {
    track.pieces.clear();
    std::vector<std::pair<Cell, std::vector<u32>>> homeless;
    for (auto& [cell, list] : cells) {
        std::vector<std::vector<Vec2>> rings;
        FreeParts(cell, taken, rings);
        if (rings.empty()) { if (!list.empty()) homeless.push_back({ cell, std::move(list) }); continue; }
        const size_t first = track.pieces.size();
        for (std::vector<Vec2>& ring : rings) {
            Piece piece;
            piece.cell = cell;
            piece.box = BoxOf(ring);
            piece.ring = std::move(ring);
            track.pieces.push_back(std::move(piece));
        }
        for (u32 t : list) {
            size_t home = first;
            if (track.pieces.size() - first > 1) {
                const Vec3 m = MiddleOf(track, t);
                float nearest = 1e30f;
                for (size_t k = first; k < track.pieces.size(); ++k) {
                    const float d = InRing(track.pieces[k].ring, m.x, m.y) ? -1.0f : Distance({ m.x, m.y, m.x, m.y }, track.pieces[k].box);
                    if (d < nearest) { nearest = d; home = k; }
                }
            }
            track.pieces[home].triangles.push_back(t);
        }
    }
    if (track.pieces.empty()) return false;
    // What stands wholly on the city's ground goes with the nearest piece.
    for (auto& [cell, list] : homeless) {
        size_t home = 0;
        for (size_t k = 1; k < track.pieces.size(); ++k)
            if (Distance(cell, track.pieces[k].box) < Distance(cell, track.pieces[home].box)) home = k;
        track.pieces[home].triangles.insert(track.pieces[home].triangles.end(), list.begin(), list.end());
    }
    track.letters = (int)((track.pieces.size() + kZonesPerLetter - 1) / kZonesPerLetter);
    return true;
}

// The best squares there are for so many zones: from large ones down, the one
// that needs it most cut into four while there are zones left. What a map too
// large for even squares gets: small ones where the road and the detail are,
// large ones over the hills round it. False when not even the large ones fit.
bool CutToFit(Track& track, const std::vector<Taken>& taken, size_t zones) {
    struct Leaf { Cell cell; Square square; size_t parts; float need; };
    const auto parts = [&](const Cell& cell) {
        std::vector<std::vector<Vec2>> rings;
        FreeParts(cell, taken, rings);
        return rings.size();
    };
    const auto need = [](const Leaf& l) {
        const float side = l.cell.x1 - l.cell.x0;
        if (l.square.ground.size() > kMostGround && side > 20.0f) return 1e6f + (float)l.square.ground.size();
        if (side <= kSmallestCell * 1.01f) return 0.0f;
        const float area = side * side / (kRootCell * kRootCell);
        return std::max((float)l.square.triangles.size() / 40000.0f, l.square.ground.empty() ? area * 0.1f : area * 0.9f);
    };
    for (float root : { 1024.0f, 1536.0f, 2048.0f, 3072.0f, 4096.0f }) {
        std::map<std::pair<int, int>, Square> squares;
        const auto at = [&](const Vec3& m) { return std::make_pair((int)std::floor(m.x / root), (int)std::floor(m.y / root)); };
        for (u32 t = 0; t < (u32)track.triangles.size(); ++t) squares[at(MiddleOf(track, t))].triangles.push_back(t);
        for (u32 g = 0; g < (u32)track.ground.size(); ++g) squares[at(MiddleOf(track.ground[g]))].ground.push_back(g);
        std::vector<Leaf> leaves;
        size_t used = 0;
        for (auto& [k, square] : squares) {
            Leaf l{ { (float)k.first * root, (float)k.second * root, (float)(k.first + 1) * root, (float)(k.second + 1) * root }, std::move(square), 0, 0.0f };
            l.parts = parts(l.cell);
            l.need = need(l);
            used += l.parts;
            leaves.push_back(std::move(l));
        }
        const auto less = [&](size_t a, size_t b) { return leaves[a].need < leaves[b].need; };
        std::vector<size_t> heap(leaves.size());
        for (size_t k = 0; k < heap.size(); ++k) heap[k] = k;
        std::make_heap(heap.begin(), heap.end(), less);
        bool must = false;                                     // ground denser than a section can hold was left whole
        while (!heap.empty()) {
            std::pop_heap(heap.begin(), heap.end(), less);
            const size_t k = heap.back();
            heap.pop_back();
            if (leaves[k].need <= 1.0f) break;
            const Cell c = leaves[k].cell;
            const float mx = (c.x0 + c.x1) * 0.5f, my = (c.y0 + c.y1) * 0.5f;
            const auto quarter = [&](const Vec3& m) { return (m.x >= mx ? 1 : 0) + (m.y >= my ? 2 : 0); };
            Leaf four[4] = { { { c.x0, c.y0, mx, my }, {}, 0, 0 }, { { mx, c.y0, c.x1, my }, {}, 0, 0 },
                             { { c.x0, my, mx, c.y1 }, {}, 0, 0 }, { { mx, my, c.x1, c.y1 }, {}, 0, 0 } };
            for (u32 t : leaves[k].square.triangles) four[quarter(MiddleOf(track, t))].square.triangles.push_back(t);
            for (u32 g : leaves[k].square.ground) four[quarter(MiddleOf(track.ground[g]))].square.ground.push_back(g);
            size_t now = 0;
            for (Leaf& l : four)
                if (!l.square.triangles.empty() || !l.square.ground.empty()) { l.parts = parts(l.cell); now += l.parts; }
            if (used - leaves[k].parts + now > zones) { must |= leaves[k].need >= 1e6f; leaves[k].need = 0.0f; continue; }
            used += now;
            used -= leaves[k].parts;
            bool first = true;
            for (Leaf& l : four) {
                if (l.square.triangles.empty() && l.square.ground.empty()) continue;
                l.need = need(l);
                size_t home = k;
                if (first) leaves[k] = std::move(l);
                else { home = leaves.size(); leaves.push_back(std::move(l)); }
                first = false;
                heap.push_back(home);
                std::push_heap(heap.begin(), heap.end(), less);
            }
        }
        if (used > zones || used == 0 || must) continue;
        CellList cells;
        for (Leaf& l : leaves) cells.push_back({ l.cell, std::move(l.square.triangles) });
        if (Assemble(track, taken, cells) && track.pieces.size() <= zones) return true;
    }
    return false;
}

// The pieces of a track that stands where it will stay. False when there are
// not zones enough for it even in its largest squares.
bool CutPieces(Track& track, const std::vector<Taken>& taken, int lettersLeft) {
    float root = kRootCell;
    size_t most = 40000;
    bool margin = true;
    for (int attempt = 0; attempt < 4; ++attempt) {
        std::map<std::pair<int, int>, Square> squares;
        const auto at = [&](const Vec3& m) { return std::make_pair((int)std::floor(m.x / root), (int)std::floor(m.y / root)); };
        for (u32 t = 0; t < (u32)track.triangles.size(); ++t) squares[at(MiddleOf(track, t))].triangles.push_back(t);
        // Ground drawn by nothing (it happens) still needs its zone.
        for (u32 g = 0; g < (u32)track.ground.size(); ++g) squares[at(MiddleOf(track.ground[g]))].ground.push_back(g);
        // And one ring of empty ones: the camera hangs behind the car, and
        // over ground no zone claims the game draws next to nothing.
        std::set<std::pair<int, int>> round;
        if (margin)
            for (const auto& [at, list] : squares)
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx)
                        if (!squares.count({ at.first + dx, at.second + dy })) round.insert({ at.first + dx, at.second + dy });

        CellList cells;
        const auto cellOf = [&](const std::pair<int, int>& at) {
            return Cell{ (float)at.first * root, (float)at.second * root, (float)(at.first + 1) * root, (float)(at.second + 1) * root };
        };
        for (auto& [at, list] : squares) Split(track, cellOf(at), std::move(list), most, std::max(kSmallestCell, root / 8.0f), cells);
        for (const auto& at : round) cells.push_back({ cellOf(at), {} });

        if (!Assemble(track, taken, cells)) return false;
        if (track.letters <= lettersLeft) return true;
        if (attempt == 0) most *= 3;
        else if (attempt == 1) root *= 1.5f;
        else margin = false;
    }
    return CutToFit(track, taken, (size_t)std::max(lettersLeft, 0) * kZonesPerLetter);
}

// ---------------------------------------------------------------------------
// Memory: what each piece takes, what each zone loads
// ---------------------------------------------------------------------------

size_t TextureBytes(const Paint& p, u32 limit) {
    if (!p.usable) return 256;
    u32 w = p.width, h = p.height;
    while (w > limit && w > 8) w /= 2;
    while (h > limit && h > 8) h /= 2;
    const size_t base = (size_t)w * h / (p.alpha == Alpha::None ? 2 : 1);
    return base + base / 3 + 256;
}

// Where each texture is stored: with the piece that draws it, or -- for one
// that three or more do -- in a section for the smallest square of the map
// that holds them all.
void ShareTextures(Track& track, u32 limit) {
    std::map<u32, std::vector<size_t>> users;
    for (size_t k = 0; k < track.pieces.size(); ++k) {
        track.pieces[k].own.clear();
        track.pieces[k].shared.clear();
        for (u32 p : track.pieces[k].paints) users[p].push_back(k);
    }
    track.shared.clear();
    constexpr size_t kMost = 6u << 20;      // a larger one is split, so a list can leave part of it out
    std::map<std::tuple<int, int, int>, size_t> open;   // (level, x, y) -> the one being filled
    for (const auto& [paint, pieces] : users) {
        if (pieces.size() <= 2) {
            for (size_t k : pieces) track.pieces[k].own.push_back(paint);
            continue;
        }
        std::tuple<int, int, int> where{ 9, 0, 0 };
        for (int level = 0; level < 2; ++level) {
            const float side = level == 0 ? 1024.0f : 3072.0f;
            std::set<std::pair<int, int>> squares;
            for (size_t k : pieces) {
                const Cell& c = track.pieces[k].cell;
                squares.insert({ (int)std::floor((c.x0 + c.x1) * 0.5f / side), (int)std::floor((c.y0 + c.y1) * 0.5f / side) });
            }
            if (squares.size() == 1) { where = { level, squares.begin()->first, squares.begin()->second }; break; }
        }
        const size_t bytes = TextureBytes(track.paints[paint], limit);
        auto found = open.find(where);
        if (found == open.end() || track.shared[found->second].bytes + bytes > kMost) {
            track.shared.push_back({});
            open[where] = track.shared.size() - 1;
            found = open.find(where);
            track.shared.back().x = (track.pieces[pieces[0]].box.x0 + track.pieces[pieces[0]].box.x1) * 0.5f;
            track.shared.back().y = (track.pieces[pieces[0]].box.y0 + track.pieces[pieces[0]].box.y1) * 0.5f;
        }
        Shared& shared = track.shared[found->second];
        shared.paints.push_back(paint);
        shared.bytes += bytes;
        for (size_t k : pieces) {
            auto& list = track.pieces[k].shared;
            const u32 index = (u32)found->second;
            if (std::find(list.begin(), list.end(), index) == list.end()) list.push_back(index);
        }
    }
}

struct Beside { u32 zone; Cell box; std::vector<u32> list; };   // a zone of the city, and what it loads

struct ListResult { float view = 1e30f; float largest = 0.0f; };

// Every zone's list, nearest first. The pieces themselves are numbered later:
// `sees` holds their indices.
ListResult MakeLists(Track& track, const TrackOptions& options, u32 limit, float ratio, size_t templateBytes) {
    for (Piece& piece : track.pieces) {
        size_t bytes = templateBytes + piece.collision.size() * 40;
        // A vertex about every 0.7 triangles in what tracks are made of.
        bytes += (size_t)((double)piece.triangles.size() * ratio * (6.0 + 0.8 * 24.0));
        for (u32 p : piece.own) bytes += TextureBytes(track.paints[p], limit);
        piece.bytes = bytes;
    }
    for (Shared& shared : track.shared) {
        shared.bytes = templateBytes;
        for (u32 p : shared.paints) shared.bytes += TextureBytes(track.paints[p], limit);
    }
    ListResult result;
    const size_t budget = (size_t)options.budgetMiB << 20;
    std::vector<std::pair<float, size_t>> order;
    for (Piece& piece : track.pieces) {
        order.clear();
        for (size_t k = 0; k < track.pieces.size(); ++k) order.push_back({ Distance(piece.box, track.pieces[k].box), k });
        std::sort(order.begin(), order.end());
        piece.sees.clear();
        std::set<u32> shared;
        size_t bytes = 0;
        piece.view = options.viewDistance;
        for (const auto& [distance, k] : order) {
            const Piece& other = track.pieces[k];
            const bool empty = other.triangles.empty();
            if (empty && distance > kNearRing) continue;
            if (distance > options.viewDistance) break;
            size_t more = other.bytes;
            size_t extra = 0;
            for (u32 s : other.shared) if (!shared.count(s)) { more += track.shared[s].bytes; ++extra; }
            const bool must = distance < 1.0f;               // itself and what touches it: the car may be there next
            if (!must && (piece.sees.size() >= kMaxPieces || piece.sees.size() + shared.size() + extra + 1 > kMaxList ||
                          bytes + more > budget)) {
                piece.view = distance;
                break;
            }
            bytes += more;
            piece.sees.push_back(k);
            shared.insert(other.shared.begin(), other.shared.end());
        }
        if (bytes > budget) piece.view = 0.0f;               // not even its neighbours fit
        result.view = std::min(result.view, piece.triangles.empty() && piece.collision.empty() ? 1e30f : piece.view);
        result.largest = std::max(result.largest, (float)bytes / 1048576.0f);
    }
    return result;
}

// ---------------------------------------------------------------------------
// The textures
// ---------------------------------------------------------------------------

template <class F>
bool Parallel(size_t count, const F& work, const std::function<bool(float)>& progress) {
    std::atomic<size_t> next{ 0 }, done{ 0 };
    std::atomic<bool> stop{ false };
    const unsigned threads = std::clamp(std::thread::hardware_concurrency(), 1u, 16u);
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < threads; ++t)
        pool.emplace_back([&] {
            ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            for (;;) {
                const size_t k = next.fetch_add(1);
                if (k >= count || stop) break;
                work(k);
                ++done;
            }
            ::CoUninitialize();
        });
    while (done < count && !stop) {
        if (!progress(count ? (float)done.load() / (float)count : 1.0f)) stop = true;
        ::Sleep(15);
        // A worker that ran out of work leaves `done` at the count.
    }
    for (std::thread& t : pool) t.join();
    return !stop;
}

std::string TextureName(const Track& track, const Paint& paint) {
    // Its name is only ever looked up by hash: the track, the file, the
    // texture and how its alpha is used, in 19 characters.
    if (paint.texture < 0) {
        char name[24];
        std::snprintf(name, sizeof(name), "K5_COLOR_%06X", (unsigned)(paint.color & 0xFFFFFFu));
        return name;
    }
    const kn5::Model& model = track.models[(size_t)paint.model];
    const std::string whole = track.name + "|" + Utf8(Lower(FileOf(model.path))) + "|" +
                              model.textures[(size_t)paint.texture].name + "|" + std::to_string((int)paint.alpha);
    u64 h = 1469598103934665603ull;
    for (unsigned char c : whole) h = (h ^ c) * 1099511628211ull;
    char name[24];
    std::snprintf(name, sizeof(name), "K5%016llX", (unsigned long long)h);
    return name;
}

void ReadPaint(const Track& track, Paint& paint, u32 limit) {
    if (paint.texture < 0) {
        paint.width = paint.height = 8;
        paint.pixels.assign(64, paint.color);
        paint.usable = true;
        return;
    }
    const kn5::Texture& texture = track.models[(size_t)paint.model].textures[(size_t)paint.texture];
    if (!DecodeImage(texture.bytes, paint.width, paint.height, paint.pixels)) {
        paint.width = paint.height = 8;
        paint.pixels.assign(64, 0xFF9A9A9Au);
        paint.alpha = Alpha::None;
        return;
    }
    if (paint.alpha == Alpha::None) {
        // An opaque material's alpha is gloss, not a hole.
        for (u32& p : paint.pixels) p |= 0xFF000000u;
    } else if (std::none_of(paint.pixels.begin(), paint.pixels.end(), [](u32 p) { return (p >> 24) < 250; })) {
        paint.alpha = Alpha::None;
        for (u32& p : paint.pixels) p |= 0xFF000000u;
    }
    FitTexture(paint.pixels, paint.width, paint.height, limit);
    paint.usable = true;
}

// ---------------------------------------------------------------------------
// The models
// ---------------------------------------------------------------------------

struct BuiltModel {
    std::vector<nfs::SolidVertex> vertices;
    std::vector<u16> indices;
    std::vector<nfs::SolidMaterial> materials;
    std::vector<u32> textures;       // hashes, as the materials number them
};

struct VertexKey {
    float f[5];
    u32 color;
    bool operator==(const VertexKey& o) const { return std::memcmp(this, &o, sizeof(*this)) == 0; }
};
struct VertexHash {
    size_t operator()(const VertexKey& k) const {
        u64 h = 1469598103934665603ull;
        u32 w[6];
        std::memcpy(w, &k, sizeof(w));
        for (u32 v : w) h = (h ^ v) * 1099511628211ull;
        return (size_t)h;
    }
};

// A piece's triangles as models around `pivot`, none above kMaxVertices.
void BuildModels(const Track& track, const Piece& piece, const Vec3& pivot, float ratio, std::vector<BuiltModel>& out,
                 TrackReport& report) {
    std::map<std::pair<int, u32>, std::vector<u32>> groups;      // see-through last, then by paint
    for (u32 t : piece.triangles) {
        const u32 paint = track.triangles[t].paint;
        groups[{ track.paints[paint].alpha == Alpha::None ? 0 : track.paints[paint].alpha == Alpha::CutOut ? 1 : 2, paint }].push_back(t);
    }
    int kind = -1;
    BuiltModel model;
    const auto flush = [&] {
        if (!model.indices.empty()) out.push_back(std::move(model));
        model = {};
    };
    for (auto& [key, list] : groups) {
        if (key.first != kind || model.materials.size() >= kMaxMaterials) flush();
        kind = key.first;
        const u32 hash = track.paints[key.second].built.hash;

        // Its own vertices, each once.
        std::unordered_map<VertexKey, u32, VertexHash> welded;
        std::vector<Vertex> vertices;
        std::vector<u32> indices;
        for (u32 t : list) {
            u32 k[3];
            for (int c = 0; c < 3; ++c) {
                const Vertex& v = track.vertices[track.triangles[t].v[c]];
                const Vec3 p = v.p - pivot;
                const VertexKey vk{ { p.x + 0.0f, p.y + 0.0f, p.z + 0.0f, v.uv.x + 0.0f, v.uv.y + 0.0f }, v.color };
                const auto [at, fresh] = welded.emplace(vk, (u32)vertices.size());
                if (fresh) vertices.push_back({ p, v.uv, v.color });
                k[c] = at->second;
            }
            if (k[0] != k[1] && k[1] != k[2] && k[2] != k[0]) indices.insert(indices.end(), { k[0], k[1], k[2] });
        }
        if (indices.empty()) continue;
        if (ratio < 0.999f && indices.size() > 600) {
            std::vector<u32> fewer(indices.size());
            const size_t kept = meshopt_simplify(fewer.data(), indices.data(), indices.size(), &vertices[0].p.x, vertices.size(),
                                                 sizeof(Vertex), (size_t)((float)indices.size() / 3.0f * ratio) * 3, 0.4f,
                                                 meshopt_SimplifyLockBorder | meshopt_SimplifyErrorAbsolute, nullptr);
            if (kept >= 3) { fewer.resize(kept); indices = std::move(fewer); }
        }
        if (vertices.size() > kMaxVertices) {
            ++report.oversized;
            // Split along the ground, not at random: sorted by a coarse curve,
            // each part is a compact patch the game can cull.
            std::vector<std::pair<u32, u32>> order;
            for (u32 t = 0; t < (u32)(indices.size() / 3); ++t) {
                const Vec3& p = vertices[indices[(size_t)t * 3]].p;
                const u32 x = (u32)std::clamp((p.x + 512.0f) / 4.0f, 0.0f, 255.0f), y = (u32)std::clamp((p.y + 512.0f) / 4.0f, 0.0f, 255.0f);
                u32 z = 0;
                for (int b = 0; b < 8; ++b) z |= ((x >> b) & 1) << (2 * b) | ((y >> b) & 1) << (2 * b + 1);
                order.push_back({ z, t });
            }
            std::sort(order.begin(), order.end());
            std::vector<u32> sorted;
            sorted.reserve(indices.size());
            for (const auto& [z, t] : order) sorted.insert(sorted.end(), indices.begin() + (ptrdiff_t)t * 3, indices.begin() + (ptrdiff_t)t * 3 + 3);
            indices = std::move(sorted);
        }

        // Into the model, starting another whenever a triangle would not fit.
        std::vector<u32> local(vertices.size(), 0xFFFFFFFFu);
        size_t at = 0;
        // A group that would fit a model of its own is not torn over two.
        std::vector<char> used(vertices.size(), 0);
        size_t needs = 0;
        for (u32 i : indices) if (!used[i]) { used[i] = 1; ++needs; }
        if (needs <= kMaxVertices && model.vertices.size() + needs > kMaxVertices) flush();
        while (at < indices.size()) {
            nfs::SolidMaterial material;
            material.firstIndex = (u32)model.indices.size();
            material.textureIndex = (u32)model.textures.size();
            model.textures.push_back(hash);
            for (; at < indices.size(); at += 3) {
                size_t fresh = 0;
                for (int c = 0; c < 3; ++c) fresh += local[indices[at + (size_t)c]] == 0xFFFFFFFFu;
                if (model.vertices.size() + fresh > kMaxVertices) break;
                for (int c = 0; c < 3; ++c) {
                    const u32 v = indices[at + (size_t)c];
                    if (local[v] == 0xFFFFFFFFu) {
                        local[v] = (u32)model.vertices.size();
                        nfs::SolidVertex sv;
                        sv.position = vertices[v].p;
                        sv.normal = { 0.0f, 0.0f, 1.0f };
                        sv.uv = vertices[v].uv;
                        sv.color = vertices[v].color;
                        model.vertices.push_back(sv);
                    }
                    model.indices.push_back((u16)local[v]);
                    material.bounds.Add(vertices[v].p);
                }
            }
            material.indexCount = (u32)model.indices.size() - material.firstIndex;
            if (material.indexCount) model.materials.push_back(material);
            else model.textures.pop_back();
            if (at < indices.size()) {
                flush();
                std::fill(local.begin(), local.end(), 0xFFFFFFFFu);
            }
        }
    }
    flush();
}

// ---------------------------------------------------------------------------
// The sections
// ---------------------------------------------------------------------------

// A shipped section everything new is modelled on. The chunks hold fields
// nobody has decoded, so none is made up: one object, one texture pack and
// one scenery chunk of the game's own are emptied and filled again, which is
// what the editor's other imports do with a whole section.
struct Template {
    const nfs::Section* section = nullptr;
    std::vector<u8> solids;          // the pack's chunk with its list emptied and no object in it
    std::vector<u8> object;          // the object chunk new models are rebuilt from
    u32  objectMod128 = 0, objectHash = 0, stride = 24;
    size_t nameRoom = 0;
    std::vector<u8> keep;            // the smallest object, for sections with no model of their own
    u32  keepMod128 = 0, keepHash = 0;
    std::string keepName;
    std::vector<u8> textures;        // the texture pack's chunk
    u32  texturesMod = 0;
    std::vector<u8> scenery;         // one record, drawn as nothing
    std::vector<std::vector<u8>> others;   // chunks of kinds the editor does not know, as they are
    std::vector<u8> entry;           // its entry in the section table
};

struct Child { u32 id; size_t at, size; };          // header included
std::vector<Child> ChildrenOf(const u8* data, size_t from, size_t to) {
    std::vector<Child> out;
    for (size_t at = from; at + 8 <= to;) {
        const u32 id = Get32(data + at), size = Get32(data + at + 4);
        if (at + 8 + (size_t)size > to) break;
        out.push_back({ id, at, 8 + (size_t)size });
        at += 8 + (size_t)size;
    }
    return out;
}

// The solid pack's chunk without its objects.
std::vector<u8> EmptySolids(ByteSpan whole) {
    std::vector<u8> out(8, 0);
    Set32(out, 0, nfs::kChunkSolidListPack);
    for (const Child& child : ChildrenOf(whole.data, 8, whole.size)) {
        if (child.id != nfs::kChunkSolidListHeader) continue;
        const size_t header = out.size();
        out.insert(out.end(), whole.data + child.at, whole.data + child.at + 8);
        for (const Child& part : ChildrenOf(whole.data, child.at + 8, child.at + child.size)) {
            const size_t at = out.size();
            if (part.id == nfs::kChunkSolidListHashes) {
                out.resize(at + 8);
                Set32(out, at, part.id);
                Set32(out, at + 4, 0);
                continue;
            }
            out.insert(out.end(), whole.data + part.at, whole.data + part.at + part.size);
            if (part.id == nfs::kChunkSolidListPadding && part.size >= 8 + 0x10) Set32(out, at + 8 + 0x0C, 0);   // the object count
        }
        Set32(out, header + 4, (u32)(out.size() - header - 8));
        break;
    }
    Set32(out, 4, (u32)(out.size() - 8));
    return out;
}

// The scenery chunk with one model listed and one record of it that draws
// nothing, no override hooks and nothing hidden from any camera.
std::vector<u8> EmptyScenery(ByteSpan whole, const std::string& name, u32 hash) {
    constexpr size_t kInfo = 68, kRecord = 64, kNode = 36;
    std::vector<u8> out(8, 0);
    Set32(out, 0, nfs::kChunkTrackScenery);
    for (const Child& child : ChildrenOf(whole.data, 8, whole.size)) {
        std::vector<u8> body;
        bool replace = true;
        if (child.id == nfs::kChunkSceneryInfos) {
            body.assign(kInfo, 0);
            std::memcpy(body.data(), name.data(), std::min<size_t>(name.size(), 31));
            Set32(body, 0x20, hash);
            Set32(body, 0x24, hash);
        } else if (child.id == nfs::kChunkSceneryInstances) {
            // Written straight after its header here; AppendScenery lays it on
            // its 16-byte boundary when the section is put together.
            body.assign(kRecord, 0);
        } else if (child.id == nfs::kChunkSceneryGroups) {      // the tree
            body.assign(kNode, 0);
            const u16 one = 1;
            std::memcpy(body.data() + 24, &one, 2);
        } else if (child.id == nfs::kChunkSceneryCullTree) {    // the override hooks
            body.clear();
        } else if (child.id == nfs::kChunkSceneryOverrides) {   // the preculler's masks: one, all clear
            body.assign(128, 0);
        } else {
            replace = false;
        }
        const size_t at = out.size();
        if (!replace) {
            out.insert(out.end(), whole.data + child.at, whole.data + child.at + child.size);
            continue;
        }
        out.resize(at + 8);
        Set32(out, at, child.id);
        Set32(out, at + 4, (u32)body.size());
        out.insert(out.end(), body.begin(), body.end());
    }
    Set32(out, 4, (u32)(out.size() - 8));
    return out;
}

bool KnownChunk(u32 id) {
    return id == 0 || id == nfs::kChunkSolidListPack || id == nfs::kChunkTexturePack || id == nfs::kChunkTrackScenery ||
           id == nfs::kChunkCollisionPack || id == nfs::kChunkFlarePack || id == nfs::kChunkEmitters ||
           id == nfs::kChunkSmackableSpawners;
}

bool FindTemplate(const nfs::World& world, Template& out, std::wstring& error) {
    const ByteSpan stream = world.StreamBytes();
    struct Choice { size_t cost; const nfs::Section* section; };
    std::vector<Choice> choices;
    for (const nfs::Section& s : world.Table().Sections()) {
        const u32 letter = s.number / 100, n = s.number % 100;
        if (letter < 1 || letter > 20 || n < 20 || n > 39 || !s.originalStreamSize) continue;
        if (s.originalStreamOffset + (u64)s.originalStreamSize > stream.size) continue;
        choices.push_back({ s.originalStreamSize, &s });
    }
    std::sort(choices.begin(), choices.end(), [](const Choice& a, const Choice& b) { return a.cost < b.cost; });

    // The best of the small ones: a cut-out texture to model ours on counts,
    // and as few chunks of unknown kinds as there are.
    size_t best = SIZE_MAX, looked = 0;
    for (const Choice& choice : choices) {
        if (looked >= 60 && best != SIZE_MAX) break;
        ++looked;
        const nfs::Section& s = *choice.section;
        const ByteSpan bytes = stream.sub(s.originalStreamOffset, s.originalStreamSize);
        Template t;
        t.section = &s;
        size_t unknown = 0, objectVertices = SIZE_MAX, keepVertices = SIZE_MAX;
        bool collision = false, alpha = false;
        nfs::ChunkReader top(bytes, s.originalStreamOffset);
        nfs::Chunk chunk;
        while (top.Next(chunk)) {
            const ByteSpan whole{ chunk.raw.data - 8, chunk.raw.size + 8 };
            if (chunk.id == nfs::kChunkSolidListPack && t.solids.empty()) {
                nfs::ChunkReader pack = nfs::ChunkReader::Children(chunk);
                nfs::Chunk entry;
                while (pack.Next(entry)) {
                    if (entry.id != nfs::kChunkSolidObject) continue;
                    nfs::SolidObject object;
                    if (!nfs::ParseSolidObject(entry, object) || !(object.vertexStride == 24 || object.vertexStride == 36)) continue;
                    if (object.name.find("SKY") != std::string::npos || object.IsBackdrop() || object.materials.empty() ||
                        object.textureHashes.empty())
                        continue;
                    const nfs::Chunk header = nfs::FindChunk(entry, nfs::kChunkSolidObjectHeader);
                    const size_t room = header.data.size > 0xA4 ? header.data.size - 0xA4 : 0;
                    const u8* from = entry.raw.data - 8;
                    if (object.vertices.size() < keepVertices) {
                        keepVertices = object.vertices.size();
                        t.keep.assign(from, from + entry.raw.size + 8);
                        t.keepMod128 = (u32)(entry.headerOffset % 128);
                        t.keepHash = object.hash;
                        t.keepName = object.name;
                    }
                    // A plain prop with 24-byte vertices and room for a name;
                    // a road or a wall may carry flags ours should not have.
                    const size_t cost = object.vertices.size() + (object.IsTerrain() ? 100000u : 0u) +
                                        (object.vertexStride == 36 ? 50000u : 0u);
                    if (room >= 15 && cost < objectVertices) {
                        objectVertices = cost;
                        t.object.assign(from, from + entry.raw.size + 8);
                        t.objectMod128 = (u32)(entry.headerOffset % 128);
                        t.objectHash = object.hash;
                        t.stride = object.vertexStride;
                        t.nameRoom = room;
                    }
                }
                if (!t.object.empty()) t.solids = EmptySolids(whole);
            } else if (chunk.id == nfs::kChunkTexturePack && t.textures.empty()) {
                nfs::TexturePack pack;
                if (!pack.Parse(chunk) || pack.Textures().empty()) continue;
                // One the tables can be added to, and not a compressed one.
                std::vector<u8> probe;
                std::wstring why;
                NewTexture pixel;
                TextureFromPixels("K5_PROBE", std::vector<u32>(64, 0xFF808080u), 8, 8, pixel);
                if (!RebuildTexturePackChunk(whole, chunk.headerOffset, { pixel }, probe, why, true) || probe.empty()) continue;
                t.textures.assign(whole.data, whole.data + whole.size);
                t.texturesMod = (u32)(chunk.headerOffset % 2048);
                for (const nfs::Texture& texture : pack.Textures()) alpha |= texture.alphaUsage != nfs::AlphaUsage::None;
            } else if (chunk.id == nfs::kChunkTrackScenery) {
                nfs::SceneryChunkInfo info;
                if (t.scenery.empty() && nfs::ReadSceneryChunk(whole, chunk.headerOffset, info) && info.number == s.number)
                    t.scenery.assign(whole.data, whole.data + whole.size);
            } else if (chunk.id == nfs::kChunkCollisionPack) {
                collision = true;
            } else if (!KnownChunk(chunk.id)) {
                ++unknown;
                t.others.push_back(std::vector<u8>(whole.data, whole.data + whole.size));
            }
        }
        if (t.solids.empty() || t.object.empty() || t.keep.empty() || t.textures.empty() || t.scenery.empty()) continue;
        const size_t cost = choice.cost + unknown * 300000 + (alpha ? 0 : 400000) + (collision ? 0 : 100000);
        if (cost >= best) continue;
        best = cost;
        t.scenery = EmptyScenery(ByteSpan{ t.scenery.data(), t.scenery.size() }, t.keepName, t.keepHash);
        t.entry.assign(world.LayoutBytes().data + s.tableEntryOffset, world.LayoutBytes().data + s.tableEntryOffset + 80);
        out = std::move(t);
    }
    if (best == SIZE_MAX) {
        error = L"No section of this region has the models, textures and scenery new ones are modelled on.";
        return false;
    }
    LOG_INFO("tracks: new sections are modelled on %s (%u bytes, %zu chunks of unknown kinds kept)",
             out.section->name.c_str(), out.section->originalStreamSize, out.others.size());
    return true;
}

// One model as an object chunk: the template's object rebuilt around it, then
// named. `mod128` is where in a file it has to land.
bool MakeObject(const Template& t, const BuiltModel& model, const std::string& name, u32 hash, const Mat4& placement,
                std::vector<u8>& chunk, u32& mod128, std::wstring& error) {
    // A stream of one pack with one object in it, at the object's place.
    std::vector<u8> stream(8, 0);
    Set32(stream, 0, nfs::kChunkSolidListPack);
    size_t pad = (t.objectMod128 + 128 - 8) % 128;
    if (pad && pad < 8) pad += 128;
    if (pad) {
        stream.resize(8 + pad, 0);
        Set32(stream, 12, (u32)(pad - 8));
    }
    const size_t objectAt = stream.size();
    stream.insert(stream.end(), t.object.begin(), t.object.end());
    Set32(stream, 4, (u32)(stream.size() - 8));

    ReplacementMesh mesh;
    mesh.stride = t.stride;
    mesh.vertices = model.vertices;
    mesh.indices = model.indices;
    mesh.materials = model.materials;
    mesh.textureHashes = model.textures;
    RebuiltSection rebuilt;
    if (!RebuildSection(stream.data(), stream.size(), 0, (u32)stream.size(), 0xFFFFFFFFu, t.objectHash, mesh, {}, rebuilt, error))
        return false;
    if (rebuilt.bytes.size() < objectAt + 8 || Get32(rebuilt.bytes.data() + objectAt) != nfs::kChunkSolidObject) {
        error = L"A model could not be put together.";
        return false;
    }
    const size_t size = 8 + (size_t)Get32(rebuilt.bytes.data() + objectAt + 4);
    if (objectAt + size > rebuilt.bytes.size()) { error = L"A model could not be put together."; return false; }
    chunk.assign(rebuilt.bytes.begin() + (ptrdiff_t)objectAt, rebuilt.bytes.begin() + (ptrdiff_t)(objectAt + size));
    mod128 = t.objectMod128;

    nfs::Chunk wrapper;
    wrapper.id = nfs::kChunkSolidObject;
    wrapper.headerOffset = mod128;
    wrapper.dataOffset = mod128 + 8;
    wrapper.raw = ByteSpan{ chunk.data() + 8, chunk.size() - 8 };
    wrapper.data = wrapper.raw;
    const nfs::Chunk header = nfs::FindChunk(wrapper, nfs::kChunkSolidObjectHeader);
    if (!header.id || header.data.size <= 0xA4 + name.size()) { error = L"A model has no room for its name."; return false; }
    const size_t at = (size_t)(header.data.data - chunk.data());
    std::memcpy(chunk.data() + at + 0x10, &hash, 4);
    std::memcpy(chunk.data() + at + 0x40, placement.m, 64);
    std::memset(chunk.data() + at + 0xA4, 0, header.data.size - 0xA4);
    std::memcpy(chunk.data() + at + 0xA4, name.data(), name.size());
    return true;
}

struct SectionModel { std::vector<u8> chunk; u32 mod128 = 0, hash = 0; nfs::PlacedInstance placed; };

// A whole section. It will sit on a 2 KiB boundary, so positions in it stand
// for positions in the file wherever only alignment matters.
bool MakeSection(const Template& t, u32 number, const Vec3& centre, const std::vector<SectionModel>& models,
                 const std::vector<NewTexture>& textures, const std::vector<nfs::CollisionPolygon>& polygons,
                 std::vector<u8>& out, std::wstring& error) {
    out.clear();
    const auto begin = [&](u64 modulo) { PadToModulo(out, 0, modulo % 128); };
    const auto append = [&](const std::vector<u8>& chunk) { out.insert(out.end(), chunk.begin(), chunk.end()); };

    // The textures first, as in the game's own.
    {
        std::vector<NewTexture> list = textures;
        if (list.empty()) {
            NewTexture grey;
            TextureFromPixels("K5_COLOR_808080", std::vector<u32>(64, 0xFF808080u), 8, 8, grey);
            list.push_back(std::move(grey));
        }
        begin(t.texturesMod);
        std::vector<u8> chunk;
        // Laid out for where it lands here, not for where it came from: the
        // tables carry the filler they had, only the pixels are aligned.
        if (!RebuildTexturePackChunk(ByteSpan{ t.textures.data(), t.textures.size() }, out.size(), list, chunk, error, true))
            return false;
        append(chunk);
    }
    // The models.
    {
        begin(0);
        const u64 at = out.size();
        std::vector<u8> pack = t.solids;
        const auto add = [&](const std::vector<u8>& chunk, u32 mod128, u32 hash) {
            std::vector<u8> grown;
            if (!AppendSolidObject(ByteSpan{ pack.data(), pack.size() }, at, ByteSpan{ chunk.data(), chunk.size() }, mod128, hash, grown, error))
                return false;
            pack = std::move(grown);
            return true;
        };
        // The one the hidden record names is always there.
        if (!add(t.keep, t.keepMod128, t.keepHash)) return false;
        for (const SectionModel& m : models) if (!add(m.chunk, m.mod128, m.hash)) return false;
        append(pack);
    }
    // Where they stand.
    {
        begin(0);
        const u64 at = out.size();
        std::vector<nfs::PlacedInstance> placed;
        for (const SectionModel& m : models) placed.push_back(m.placed);
        // The hidden record moves to the middle of the section, or the
        // section's box would reach back to where the template stands.
        std::vector<u8> record(64, 0);
        const float box[6] = { centre.x - 0.5f, centre.y - 0.5f, centre.z - 0.5f, centre.x + 0.5f, centre.y + 0.5f, centre.z + 0.5f };
        std::memcpy(record.data(), box, sizeof(box));
        std::memcpy(record.data() + 0x20, &centre, 12);
        std::vector<u8> chunk;
        if (!nfs::AppendScenery(ByteSpan{ t.scenery.data(), t.scenery.size() }, 0, placed, chunk, error, { { 0, record } })) return false;
        // Once more for its real place: the records' filler follows it.
        std::vector<u8> laid;
        if (!nfs::AppendScenery(ByteSpan{ chunk.data(), chunk.size() }, at, {}, laid, error, { { 0, record } })) return false;
        for (const Child& c : ChildrenOf(laid.data(), 8, laid.size()))
            if (c.id == nfs::kChunkSceneryHeader && c.size >= 8 + 0x10) Set32(laid, c.at + 8 + 0x0C, number);
        std::string why;
        if (!nfs::ValidateScenery(ByteSpan{ laid.data(), laid.size() }, at, why)) {
            error = L"The scenery would not be valid: " + Widen(why);
            return false;
        }
        append(laid);
    }
    // The collision.
    {
        begin(0);
        nfs::CollisionPack pack;
        pack.sectionNumber = number;
        pack.polygons = polygons;
        pack.edited = true;
        std::vector<u8> chunk;
        if (!nfs::EncodeCollision(pack, chunk, error)) return false;
        append(chunk);
    }
    for (const std::vector<u8>& other : t.others) { begin(0); append(other); }
    out.resize((out.size() + 2047) / 2048 * 2048, 0);
    return true;
}

// ---------------------------------------------------------------------------
// The city beside
// ---------------------------------------------------------------------------

// Every zone there is besides the track being brought in: the city's, and the
// other tracks' -- the world's own copy of those may be from before this import.
std::vector<Beside> OtherZones(const nfs::World& world, const std::wstring& gameFolder, const std::vector<ImportedTrack>& tracks) {
    std::vector<Beside> out;
    for (const ImportedTrack& track : tracks)
        for (const TrackZone& zone : track.zones) {
            Beside b{ zone.id, BoxOf(zone.ring), zone.list };
            for (const ImportedTrack& other : tracks)
                for (const auto& [id, list] : other.beside) if (id == zone.id) b.list.insert(b.list.end(), list.begin(), list.end());
            out.push_back(std::move(b));
        }
    const nfs::Preculler& vis = world.Visibility();
    for (const nfs::Preculler::Zone& zone : vis.Zones()) {
        if (world.BroughtZone(zone.id) || !vis.IsCollisionZone(zone.id)) continue;
        const std::vector<u32>* list = vis.ListOf(zone.id);
        if (!list) continue;
        out.push_back({ zone.id, { zone.boundsMin.x, zone.boundsMin.y, zone.boundsMax.x, zone.boundsMax.y }, *list });
    }
    if (world.EmptyCity()) {
        // The region file's lists are cut to what is there (ApplyEmptyRegionLists);
        // the world's copy may be the shipped one.
        const std::vector<u32> written = WrittenSections(gameFolder, world.Region());
        const auto there = [&](u32 n) { return (n >= 2400 && n < 2700) || world.Brought(n) || std::find(written.begin(), written.end(), n) != written.end(); };
        out.erase(std::remove_if(out.begin(), out.end(), [&](const Beside& b) { return !there(b.zone + vis.CollisionBase()); }), out.end());
        for (Beside& b : out) b.list.erase(std::remove_if(b.list.begin(), b.list.end(), [&](u32 n) { return !there(n); }), b.list.end());
    }
    return out;
}

std::vector<Taken> TakenZones(const nfs::World& world, const std::vector<ImportedTrack>& tracks) {
    std::vector<Taken> out;
    const nfs::Preculler& vis = world.Visibility();
    for (const nfs::Preculler::Zone& zone : vis.Zones()) {
        const bool track = world.BroughtZone(zone.id) && std::any_of(tracks.begin(), tracks.end(), [&](const ImportedTrack& t) {
            return (int)(zone.id / 100) >= t.firstLetter && (int)(zone.id / 100) < t.firstLetter + t.letters;
        });
        if (track || !vis.IsCollisionZone(zone.id) || !vis.ListOf(zone.id)) continue;
        Taken t;
        for (const Vec3& p : zone.ring) t.ring.push_back({ p.x, p.y });
        t.box = BoxOf(t.ring);
        t.id = zone.id;
        out.push_back(std::move(t));
    }
    for (const ImportedTrack& track : tracks)
        for (const TrackZone& zone : track.zones) out.push_back({ zone.ring, BoxOf(zone.ring), zone.id });
    return out;
}

// In an empty region only the zones with something of its own in them (ground
// or roads the editor baked) are taken; the rest are the hidden city's.
std::vector<Taken> SplitHidden(const nfs::World& world, const std::wstring& gameFolder, std::vector<Taken>& taken,
                               const std::vector<ImportedTrack>& tracks) {
    std::vector<Taken> hidden;
    // A map of this same import may stand in for numbers `world` still has as the city's.
    const auto inTracks = [&](u32 id) {
        for (const ImportedTrack& t : tracks) for (const TrackZone& z : t.zones) if (z.id == id) return true;
        return false;
    };
    if (!world.EmptyCity()) return hidden;
    const std::vector<u32> written = WrittenSections(gameFolder, world.Region());
    const u32 base = world.Visibility().CollisionBase();
    const auto first = std::stable_partition(taken.begin(), taken.end(), [&](const Taken& t) {
        return world.BroughtZone(t.id) || inTracks(t.id) || std::find(written.begin(), written.end(), t.id + base) != written.end();
    });
    hidden.assign(std::make_move_iterator(first), std::make_move_iterator(taken.end()));
    taken.erase(first, taken.end());
    return hidden;
}

} // namespace

// ---------------------------------------------------------------------------
// The description
// ---------------------------------------------------------------------------

std::wstring TracksPath(const std::wstring& modelsFolder, const std::wstring& region) {
    return modelsFolder + L"\\kn5maps-" + region + L".txt";
}

bool HasImportedSections(const std::wstring& modelsFolder, const std::wstring& region) {
    return ::GetFileAttributesW(TracksPath(modelsFolder, region).c_str()) != INVALID_FILE_ATTRIBUTES ||
           ::GetFileAttributesW(ImportsPath(modelsFolder, region).c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool ReadTracks(const std::wstring& modelsFolder, const std::wstring& region, std::vector<ImportedTrack>& out) {
    out.clear();
    std::ifstream in(TracksPath(modelsFolder, region));
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        std::istringstream words(line);
        std::string key;
        if (!(words >> key) || key[0] == '#') continue;
        const auto rest = [&] {
            std::string text;
            std::getline(words, text);
            return text.empty() ? text : text.substr(1);
        };
        if (key == "map") {
            ImportedTrack t;
            words >> t.firstLetter >> t.letters >> t.offset.x >> t.offset.y >> t.offset.z >> t.yawDegrees >> t.scale >> t.brightness;
            t.name = rest();
            if (t.firstLetter < kFirstLetter || t.letters < 1 || t.firstLetter + t.letters - 1 > kLastLetter) return false;
            out.push_back(std::move(t));
            continue;
        }
        if (out.empty()) continue;
        ImportedTrack& t = out.back();
        if (key == "file") t.files.push_back(Widen(rest()));
        else if (key == "heading") words >> t.startHeading;
        else if (key == "box") words >> t.minX >> t.minY >> t.maxX >> t.maxY >> t.startX >> t.startY >> t.startZ;
        else if (key == "holds") words >> t.vertices >> t.triangles >> t.models >> t.textures;
        else if (key == "section") {
            TrackPiece p;
            if (words >> p.number >> p.x >> p.y >> p.radius >> p.order) t.pieces.push_back(p);
        } else if (key == "zone") {
            TrackZone z;
            size_t points = 0;
            words >> z.id >> points;
            for (size_t k = 0; k < points && words; ++k) { Vec2 p; words >> p.x >> p.y; z.ring.push_back(p); }
            u32 n;
            while (words >> n) z.list.push_back(n);
            if (z.id && z.ring.size() == points && points >= 3) t.zones.push_back(std::move(z));
        } else if (key == "beside") {
            u32 id = 0, n;
            words >> id;
            std::vector<u32> list;
            while (words >> n) list.push_back(n);
            if (id) t.beside.push_back({ id, std::move(list) });
        }
    }
    return true;
}

bool WriteTracks(const std::wstring& modelsFolder, const std::wstring& region, const std::vector<ImportedTrack>& list) {
    const std::wstring path = TracksPath(modelsFolder, region);
    if (list.empty()) { ::DeleteFileW(path.c_str()); return true; }
    ::CreateDirectoryW(modelsFolder.c_str(), nullptr);
    std::ofstream out(path, std::ios::trunc);
    if (!out) return false;
    out << "# FRS World Editor: Assetto Corsa tracks brought into this region (src/io/TrackImport.h).\n"
           "# Written by the editor; the sections and zones of the game's region file are made from it.\n";
    char text[256];
    for (const ImportedTrack& t : list) {
        std::snprintf(text, sizeof(text), "map %d %d %.3f %.3f %.3f %.4f %.5f %.3f ", t.firstLetter, t.letters, t.offset.x, t.offset.y,
                      t.offset.z, t.yawDegrees, t.scale, t.brightness);
        out << text << t.name << "\n";
        for (const std::wstring& f : t.files) out << "file " << Utf8(f) << "\n";
        std::snprintf(text, sizeof(text), "box %.1f %.1f %.1f %.1f %.2f %.2f %.2f\n", t.minX, t.minY, t.maxX, t.maxY, t.startX, t.startY, t.startZ);
        out << text;
        std::snprintf(text, sizeof(text), "heading %.2f\n", t.startHeading);
        out << text;
        out << "holds " << t.vertices << " " << t.triangles << " " << t.models << " " << t.textures << "\n";
        for (const TrackPiece& p : t.pieces) {
            std::snprintf(text, sizeof(text), "section %u %.2f %.2f %.2f %u\n", p.number, p.x, p.y, p.radius, p.order);
            out << text;
        }
        for (const TrackZone& z : t.zones) {
            out << "zone " << z.id << " " << z.ring.size();
            for (const Vec2& p : z.ring) { std::snprintf(text, sizeof(text), " %.3f %.3f", p.x, p.y); out << text; }
            for (u32 n : z.list) out << " " << n;
            out << "\n";
        }
        for (const auto& [id, numbers] : t.beside) {
            out << "beside " << id;
            for (u32 n : numbers) out << " " << n;
            out << "\n";
        }
    }
    out.flush();
    return (bool)out;
}

int FirstFreeLetter(const std::wstring& gameFolder, const std::wstring& region, bool forTrack) {
    int next = kFirstLetter;
    std::vector<RegionImport> imports;
    ReadImports(gameFolder + L"\\models", region, imports);
    for (const RegionImport& i : imports) next = std::max(next, i.firstLetter + (int)SourceLetters(gameFolder, i.source).size());
    std::vector<ImportedTrack> tracks;
    ReadTracks(gameFolder + L"\\models", region, tracks);
    for (const ImportedTrack& t : tracks) next = std::max(next, t.firstLetter + t.letters);
    // The letters of a map mod's own sections: taken -- but not by the city an
    // empty region hides, where only a map may stand in for them (a whole
    // region's import keeps clear of them) and only past what was written.
    nfs::CustomRegion custom;
    const bool free = forTrack && nfs::FindCustomRegion(gameFolder, region, custom) && custom.empty;
    for (u32 n : free ? WrittenSections(gameFolder, region) : nfs::OwnPastZ(gameFolder, region))
        if (n >= 2700 && n < 6400) next = std::max(next, (int)(n / 100) + 1);
    return next;
}

// ---------------------------------------------------------------------------
// Files and folders
// ---------------------------------------------------------------------------

std::vector<std::vector<std::wstring>> GroupTrackFiles(const std::vector<std::wstring>& files) {
    std::vector<std::vector<std::wstring>> out;
    std::map<std::wstring, size_t> byFolder;
    std::set<std::wstring> seen;
    for (const std::wstring& file : files) {
        if (!seen.insert(Lower(file)).second) continue;
        const auto [slot, fresh] = byFolder.emplace(Lower(FolderOf(file)), out.size());
        if (fresh) out.push_back({});
        out[slot->second].push_back(file);
    }
    return out;
}

// Assetto Corsa lists what each layout of a track draws in models_<layout>.ini.
std::set<std::wstring> OtherLayoutFiles(const std::wstring& folder) {
    struct Layout { std::set<std::wstring> files; unsigned long long bytes = 0; };
    std::vector<Layout> layouts;
    WIN32_FIND_DATAW found{};
    HANDLE search = ::FindFirstFileW((folder + L"\\models_*.ini").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) return {};
    do {
        Layout layout;
        std::ifstream in(folder + L"\\" + found.cFileName);
        std::string line;
        while (std::getline(in, line)) {
            line = line.substr(0, line.find(';'));
            while (!line.empty() && std::isspace((unsigned char)line.back())) line.pop_back();
            if (line.rfind("FILE=", 0) != 0) continue;
            const std::wstring name = Lower(FileOf(Widen(line.substr(5))));
            WIN32_FILE_ATTRIBUTE_DATA data{};
            if (name.empty() || !::GetFileAttributesExW((folder + L"\\" + name).c_str(), GetFileExInfoStandard, &data)) continue;
            if (layout.files.insert(name).second) layout.bytes += ((unsigned long long)data.nFileSizeHigh << 32) | data.nFileSizeLow;
        }
        if (!layout.files.empty()) layouts.push_back(std::move(layout));
    } while (::FindNextFileW(search, &found));
    ::FindClose(search);
    if (layouts.size() < 2) return {};
    const Layout& most = *std::max_element(layouts.begin(), layouts.end(), [](const Layout& a, const Layout& b) { return a.bytes < b.bytes; });
    std::set<std::wstring> out;
    for (const Layout& l : layouts)
        for (const std::wstring& f : l.files) if (!most.files.count(f)) out.insert(f);
    return out;
}

std::vector<std::wstring> FindTrackFiles(const std::wstring& folder) {
    std::vector<std::wstring> out;
    const std::function<void(const std::wstring&, int)> walk = [&](const std::wstring& at, int depth) {
        WIN32_FIND_DATAW found{};
        HANDLE search = ::FindFirstFileW((at + L"\\*").c_str(), &found);
        if (search == INVALID_HANDLE_VALUE) return;
        std::vector<std::wstring> inside;
        do {
            const std::wstring name = found.cFileName;
            if (name == L"." || name == L"..") continue;
            if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { inside.push_back(at + L"\\" + name); continue; }
            if (name.size() > 4 && Lower(name.substr(name.size() - 4)) == L".kn5") out.push_back(at + L"\\" + name);
        } while (::FindNextFileW(search, &found));
        ::FindClose(search);
        if (depth < 3) for (const std::wstring& d : inside) walk(d, depth + 1);
    };
    walk(folder, 0);
    std::sort(out.begin(), out.end());
    return out;
}

// ---------------------------------------------------------------------------
// The import
// ---------------------------------------------------------------------------

namespace {

std::string TrackName(const std::vector<std::wstring>& files, const std::vector<ImportedTrack>& taken) {
    // One file names the track itself; several are named by their folder.
    std::wstring name = files.size() == 1 ? FileOf(files[0]) : FileOf(FolderOf(files[0]));
    if (files.size() == 1) name = name.substr(0, name.find_last_of(L'.'));
    if (name.empty() || name == L".") name = L"kn5";
    std::string base = Utf8(name), out = base;
    for (int n = 2; std::any_of(taken.begin(), taken.end(), [&](const ImportedTrack& t) { return t.name == out; }); ++n)
        out = base + " (" + std::to_string(n) + ")";
    return out;
}

// The files one map's sections are in.
std::vector<std::wstring> SectionFiles(const std::wstring& region, const std::vector<u32>& numbers) {
    std::vector<std::wstring> out;
    for (u32 n : numbers) {
        out.push_back(SpanKey(region, n) + L".frssection");
        out.push_back(region + L"-" + std::to_wstring(n) + L"-base.original");
    }
    return out;
}

bool MoveOver(const std::wstring& from, const std::wstring& to) {
    return ::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_COPY_ALLOWED) != 0;
}

void DeleteSections(const std::wstring& models, const std::wstring& region, const std::vector<u32>& numbers) {
    for (const std::wstring& file : SectionFiles(region, numbers)) ::DeleteFileW((models + L"\\" + file).c_str());
}

// The region file with the maps as they now are, and for a region the editor
// made the files of its own track: where it starts depends on them.
bool WriteRegion(const std::wstring& gameFolder, const std::wstring& region, std::wstring& message) {
    if (!WriteFogToGame(gameFolder, region, message)) return false;
    nfs::CustomRegion custom;
    return !nfs::FindCustomRegion(gameFolder, region, custom) || SyncRegionFiles(gameFolder, custom, message);
}

// Reads, places, cuts, fits and writes one track. `existing` grows by it.
bool ImportOne(const nfs::World& world, const std::wstring& gameFolder, Track& track, const TrackOptions& options,
               const Template& t, std::vector<ImportedTrack>& existing, int lettersLeft, u64& highest,
               std::vector<u32>& written, const std::function<bool(float, const std::wstring&)>& progress,
               TrackReport& report, std::wstring& error) {
    const std::wstring models = gameFolder + L"\\models", region = world.Region();
    const std::wstring shown = Widen(track.name);
    if (!ReadTrack(track, options, report, error, [&](float f, const std::wstring& file) {
            return progress(f * 0.2f, L"Reading " + file + L"...");
        }))
        return false;

    // ---- where
    if (!progress(0.2f, L"Finding a place for " + shown + L"...")) return false;
    std::vector<Taken> taken = TakenZones(world, existing);
    const std::vector<Taken> hidden = SplitHidden(world, gameFolder, taken, existing);
    if (options.automatic) {
        Vec3 beside = options.beside;
        if (world.EmptyCity()) {
            // Next to what the region has, or in the middle of it when it has nothing.
            beside = {};
            for (const Taken& t : taken) beside += Vec3{ (t.box.x0 + t.box.x1) * 0.5f, (t.box.y0 + t.box.y1) * 0.5f, 0.0f } * (1.0f / (float)taken.size());
        }
        track.offset = FindPlace(track, taken, hidden, beside);
        track.offset.z = FindHeight(world, track, taken);
    } else {
        track.offset = options.offset;
    }
    for (Vertex& v : track.vertices) v.p += track.offset;
    for (GroundTriangle& g : track.ground) for (Vec3& c : g.c) c += track.offset;
    for (GroundWall& w : track.walls) { w.a += track.offset; w.b += track.offset; }
    for (kn5::Spawn& spawn : track.spawns) spawn.position += track.offset;

    // ---- the pieces
    if (!progress(0.23f, L"Cutting " + shown + L" into streaming sections...")) return false;
    if (!CutPieces(track, taken, lettersLeft)) {
        error = shown + (existing.empty() && !world.EmptyCity()
                             ? L": this area has no free ground or streaming sections left for a map of this size. In step 2 choose \"Into a new empty area of their own\"."
                             : L": there are not enough free streaming sections left for it in this area. Bring it into a new empty area, or remove another map first.");
        return false;
    }
    // Numbered in rows, so neighbours are neighbours in the file too.
    std::sort(track.pieces.begin(), track.pieces.end(), [](const Piece& a, const Piece& b) {
        const int ra = (int)std::floor(a.cell.y0 / 512.0f), rb = (int)std::floor(b.cell.y0 / 512.0f);
        return ra != rb ? ra < rb : a.cell.x0 != b.cell.x0 ? a.cell.x0 < b.cell.x0 : a.cell.y0 < b.cell.y0;
    });
    // Whether any of it lies on the city: the zones cannot say where a car is then.
    {
        size_t over = 0;
        for (const GroundTriangle& g : track.ground) {
            const Vec3 m = MiddleOf(g);
            for (const Taken& z : taken)
                if (m.x >= z.box.x0 && m.x <= z.box.x1 && m.y >= z.box.y0 && m.y <= z.box.y1 && InRing(z.ring, m.x, m.y)) { ++over; break; }
        }
        if (over * 200 > track.ground.size())
            report.warnings.push_back(shown + L": part of it lies on ground that is already in use, where the collision of what was there stays in force.");
    }

    // ---- collision, for every piece it reaches into
    if (options.collision) {
        std::unordered_map<u64, std::vector<u32>> around;         // 64 m squares -> pieces
        const auto square = [](int x, int y) { return ((u64)(u32)x << 32) | (u32)y; };
        for (u32 k = 0; k < (u32)track.pieces.size(); ++k) {
            const Cell& b = track.pieces[k].box;
            for (int y = (int)std::floor((b.y0 - kCollisionReach) / 64.0f); y <= (int)std::floor((b.y1 + kCollisionReach) / 64.0f); ++y)
                for (int x = (int)std::floor((b.x0 - kCollisionReach) / 64.0f); x <= (int)std::floor((b.x1 + kCollisionReach) / 64.0f); ++x)
                    around[square(x, y)].push_back(k);
        }
        std::vector<u32> hits;
        const auto put = [&](const nfs::CollisionPolygon& polygon) {
            Cell b{ 1e30f, 1e30f, -1e30f, -1e30f };
            for (const Vec3& c : polygon.corners) {
                b.x0 = std::min(b.x0, c.x); b.y0 = std::min(b.y0, c.y);
                b.x1 = std::max(b.x1, c.x); b.y1 = std::max(b.y1, c.y);
            }
            if (!InPlan(b.x0, b.y0) || !InPlan(b.x1, b.y1)) { ++report.outside; return; }
            hits.clear();
            for (int y = (int)std::floor(b.y0 / 64.0f); y <= (int)std::floor(b.y1 / 64.0f); ++y)
                for (int x = (int)std::floor(b.x0 / 64.0f); x <= (int)std::floor(b.x1 / 64.0f); ++x)
                    if (const auto found = around.find(square(x, y)); found != around.end())
                        hits.insert(hits.end(), found->second.begin(), found->second.end());
            std::sort(hits.begin(), hits.end());
            hits.erase(std::unique(hits.begin(), hits.end()), hits.end());
            for (u32 k : hits)
                if (Touch(track.pieces[k].box, b, kCollisionReach)) track.pieces[k].collision.push_back(polygon);
        };
        for (const GroundTriangle& g : track.ground) {
            // The file keeps a polygon's heights within 127 m of each other.
            const float low = std::min({ g.c[0].z, g.c[1].z, g.c[2].z }), high = std::max({ g.c[0].z, g.c[1].z, g.c[2].z });
            if (high - low > 240.0f) continue;
            put(collision::MakeGround(g.c, 3, g.surface));
        }
        for (const GroundWall& w : track.walls) put(collision::MakeVerticalWall(w.a, w.b, w.height, w.surface));
        for (const Piece& p : track.pieces) report.collision += p.collision.size();
    }

    // ---- the textures it draws with
    std::vector<u32> used;
    for (Piece& piece : track.pieces) {
        for (u32 t2 : piece.triangles) piece.paints.insert(track.triangles[t2].paint);
        used.insert(used.end(), piece.paints.begin(), piece.paints.end());
    }
    std::sort(used.begin(), used.end());
    used.erase(std::unique(used.begin(), used.end()), used.end());
    const u32 most = std::clamp(options.textureLimit, 64u, 2048u);
    if (!Parallel(used.size(), [&](size_t k) { ReadPaint(track, track.paints[used[k]], most); }, [&](float f) {
            return progress(0.27f + f * 0.23f, L"Reading the textures of " + shown + L"...");
        }))
        return false;
    for (u32 p : used) if (!track.paints[p].usable) ++report.badTextures;
    for (kn5::Model& m : track.models) for (kn5::Texture& x : m.textures) { x.bytes.clear(); x.bytes.shrink_to_fit(); }

    // ---- the fit: what every zone loads against the budget
    if (!progress(0.5f, L"Balancing the streaming of " + shown + L"...")) return false;
    const size_t templateBytes = 24 * 1024;
    struct Step { u32 divide; float ratio; };
    static constexpr Step kSteps[] = { { 1, 1.0f }, { 2, 1.0f }, { 2, 0.6f }, { 4, 0.6f }, { 4, 0.35f }, { 8, 0.35f }, { 8, 0.2f } };
    const float wanted = std::min(kLeastView, options.viewDistance);
    u32 limit = most;
    float ratio = 1.0f;
    ListResult fit;
    for (const Step& step : kSteps) {
        limit = std::max(32u, most / step.divide);
        ratio = step.ratio;
        ShareTextures(track, limit);
        fit = MakeLists(track, options, limit, ratio, templateBytes);
        if (fit.view >= wanted) break;
        // More detail given up only while it buys distance: past the count of
        // sections a list holds, smaller textures change nothing.
        TrackOptions free = options;
        free.budgetMiB = 4000;
        Track& probe = track;
        const ListResult open = MakeLists(probe, free, limit, ratio, templateBytes);
        fit = MakeLists(track, options, limit, ratio, templateBytes);
        if (fit.view >= open.view - 1.0f) break;
    }
    report.textureLimit = report.textureLimit ? std::min(report.textureLimit, limit) : limit;
    report.meshRatio = std::min(report.meshRatio, ratio);
    report.viewDistance = report.viewDistance > 0.0f ? std::min(report.viewDistance, std::min(fit.view, options.viewDistance))
                                                     : std::min(fit.view, options.viewDistance);
    report.largestZoneMiB = std::max(report.largestZoneMiB, fit.largest);
    if (fit.view < 1.0f)
        report.warnings.push_back(shown + L": its densest part is more than the streaming budget even with everything reduced.");

    // Letters: enough for the zones and for the shared texture sections.
    track.firstLetter = kLastLetter + 1 - lettersLeft;
    track.letters = std::max(track.letters, (int)((track.shared.size() + kSharedPerLetter - 1) / kSharedPerLetter));
    if (track.letters > lettersLeft) { error = shown + L": there are not enough free streaming sections left for it."; return false; }
    for (size_t k = 0; k < track.pieces.size(); ++k) {
        track.pieces[k].zone = (u32)((track.firstLetter + (int)(k / kZonesPerLetter)) * 100 + 1 + (int)(k % kZonesPerLetter));
        track.pieces[k].section = track.pieces[k].zone + 20;
    }
    for (size_t k = 0; k < track.shared.size(); ++k)
        track.shared[k].section = (u32)((track.firstLetter + (int)(k / kSharedPerLetter)) * 100 + 40 + (int)(k % kSharedPerLetter));

    if (!Parallel(used.size(), [&](size_t k) {
            Paint& paint = track.paints[used[k]];
            FitTexture(paint.pixels, paint.width, paint.height, limit);
            TextureFromPixels(TextureName(track, paint), paint.pixels, paint.width, paint.height, paint.built);
            paint.pixels.clear();
            paint.pixels.shrink_to_fit();
            paint.built.alphaUse = paint.alpha == Alpha::CutOut ? 1 : paint.alpha == Alpha::Blend ? 2 : 0;
            paint.built.alphaBlend = paint.alpha == Alpha::Blend ? 1 : 0;
            paint.built.setAlpha = true;
        }, [&](float f) { return progress(0.52f + f * 0.18f, L"Compressing the textures of " + shown + L"..."); }))
        return false;
    report.textures += used.size();

    // ---- the sections
    ImportedTrack record;
    record.name = track.name;
    record.files = track.files;
    record.firstLetter = track.firstLetter;
    record.letters = track.letters;
    record.offset = track.offset;
    record.yawDegrees = options.yawDegrees;
    record.scale = options.scale;
    record.brightness = options.brightness;
    record.textures = used.size();
    u32 order = 10000;
    const auto write = [&](u32 number, const std::vector<u8>& bytes, const Vec3& centre, float radius) {
        const u64 at = (highest + 4096 + 2047) / 2048 * 2048;
        if (at + bytes.size() > 0xFFFFF000ull) { error = L"The region's stream would pass 4 GiB."; return false; }
        written.push_back(number);
        if (!WriteSpanOverlay(models, region, track.name.substr(0, 40) + " " + SectionName(number), at, false, bytes, SpanKey(region, number))) {
            error = L"A section could not be written to the models folder. Is the disk full?";
            return false;
        }
        highest = at + bytes.size();
        record.pieces.push_back({ number, centre.x, centre.y, radius, order++ });
        return true;
    };
    for (const Shared& shared : track.shared) {                 // first in the file and first to load
        std::vector<NewTexture> textures;
        for (u32 p : shared.paints) textures.push_back(track.paints[p].built);
        std::vector<u8> bytes;
        const Vec3 centre{ shared.x, shared.y, track.offset.z };
        if (!MakeSection(t, shared.section, centre, {}, textures, {}, bytes, error)) return false;
        if (!write(shared.section, bytes, centre, 64.0f)) return false;
    }
    u32 trackHash = 2166136261u;
    for (unsigned char c : track.name) trackHash = (trackHash ^ c) * 16777619u;
    trackHash = (trackHash ^ (trackHash >> 16)) & 0xFFFFu;
    size_t modelNumber = 0;
    bool started = false;
    for (size_t k = 0; k < track.pieces.size(); ++k) {
        Piece& piece = track.pieces[k];
        if (!progress(0.7f + 0.28f * (float)k / (float)track.pieces.size(), L"Writing the sections of " + shown + L"...")) return false;
        Aabb box;
        for (u32 tri : piece.triangles) for (u32 v : track.triangles[tri].v) box.Add(track.vertices[v].p);
        if (!box.Valid()) {
            box.Add({ piece.box.x0, piece.box.y0, track.offset.z });
            box.Add({ piece.box.x1, piece.box.y1, track.offset.z + 1.0f });
        }
        const Vec3 pivot{ (piece.box.x0 + piece.box.x1) * 0.5f, (piece.box.y0 + piece.box.y1) * 0.5f, box.min.z };
        std::vector<BuiltModel> built;
        BuildModels(track, piece, pivot, ratio, built, report);
        std::vector<SectionModel> sectionModels;
        for (const BuiltModel& model : built) {
            SectionModel m;
            char name[24];
            do {
                std::snprintf(name, sizeof(name), "KN5_%04X_%04X", trackHash, (unsigned)(modelNumber++ & 0xFFFF));
                m.hash = TextureNameHash(name);
            } while (world.FindModel(m.hash));
            const Mat4 placement = Mat4::Translation(pivot);
            if (!MakeObject(t, model, name, m.hash, placement, m.chunk, m.mod128, error)) return false;
            Aabb local;
            for (const nfs::SolidVertex& v : model.vertices) local.Add(v.position);
            m.placed.modelHash = m.hash;
            m.placed.modelName = name;
            m.placed.transform = placement;
            m.placed.modelBounds = local;
            m.placed.triangles = (u32)(model.indices.size() / 3);
            m.placed.radius = Length(local.max - local.min) * 0.5f;
            report.writtenVertices += model.vertices.size();
            report.largestModel = std::max(report.largestModel, model.vertices.size());
            record.vertices += model.vertices.size();
            record.triangles += model.indices.size() / 3;
            ++record.models;
            sectionModels.push_back(std::move(m));
        }
        std::vector<NewTexture> textures;
        for (u32 p : piece.own) textures.push_back(track.paints[p].built);
        std::vector<u8> bytes;
        if (!MakeSection(t, piece.section, pivot, sectionModels, textures, piece.collision, bytes, error)) {
            error = shown + L": " + error;
            return false;
        }
        const float dx = piece.box.x1 - piece.box.x0, dy = piece.box.y1 - piece.box.y0;
        if (!write(piece.section, bytes, pivot, std::sqrt(dx * dx + dy * dy) * 0.5f)) return false;
        piece.bytes = bytes.size();
        if (!started) { record.minX = piece.box.x0; record.minY = piece.box.y0; record.maxX = piece.box.x1; record.maxY = piece.box.y1; started = true; }
        record.minX = std::min(record.minX, piece.box.x0); record.minY = std::min(record.minY, piece.box.y0);
        record.maxX = std::max(record.maxX, piece.box.x1); record.maxY = std::max(record.maxY, piece.box.y1);
    }
    report.models += record.models;
    report.sections += record.pieces.size();

    // A point on the road, for the camera: the road triangle nearest the
    // middle of all of them that faces most nearly up.
    {
        Vec3 middle{};
        size_t roads = 0;
        for (const GroundTriangle& g : track.ground)
            if (g.surface == nfs::kSurfaceRoad) { middle += (g.c[0] + g.c[1] + g.c[2]) * (1.0f / 3.0f); ++roads; }
        if (roads) middle = middle * (1.0f / (float)roads);
        else middle = { (record.minX + record.maxX) * 0.5f, (record.minY + record.maxY) * 0.5f, track.offset.z };
        float nearest = 1e30f;
        Vec3 start = middle;
        for (const GroundTriangle& g : track.ground) {
            if (roads && g.surface != nfs::kSurfaceRoad) continue;
            const Vec3 m = MiddleOf(g);
            const float d = (m.x - middle.x) * (m.x - middle.x) + (m.y - middle.y) * (m.y - middle.y);
            if (d < nearest) { nearest = d; start = m; }
        }
        record.startX = start.x;
        record.startY = start.y;
        record.startZ = start.z;
        // Which way the road runs there: the long axis of what lies within 40 m.
        double xx = 0, xy = 0, yy = 0;
        for (const GroundTriangle& g : track.ground) {
            if (roads && g.surface != nfs::kSurfaceRoad) continue;
            const Vec3 m = MiddleOf(g);
            const double dx = m.x - start.x, dy = m.y - start.y;
            if (dx * dx + dy * dy > 1600.0) continue;
            const double area = Length(Cross(g.c[1] - g.c[0], g.c[2] - g.c[0]));
            xx += dx * dx * area; xy += dx * dy * area; yy += dy * dy * area;
        }
        record.startHeading = (float)(0.5 * std::atan2(2.0 * xy, xx - yy) * 57.29577951308232);
        // Assetto Corsa's own start, when the files have one: the front of the
        // grid (AC_START_0), facing the way the grid faces (away from
        // AC_START_1, or the node's axis), dropped onto the solid ground.
        const auto spawnNamed = [&](const char* name) -> const kn5::Spawn* {
            for (const kn5::Spawn& s : track.spawns) if (s.name == name) return &s;
            return nullptr;
        };
        const kn5::Spawn* first = spawnNamed("AC_START_0");
        if (!first) first = spawnNamed("AC_HOTLAP_START_0");
        if (!first) first = spawnNamed("AC_PIT_0");
        if (first) {
            Vec3 forward = first->forward;
            if (const kn5::Spawn* second = first->name == "AC_START_0" ? spawnNamed("AC_START_1") : nullptr) {
                const Vec3 d = first->position - second->position;
                if (d.x * d.x + d.y * d.y > 1.0f) forward = d;
            }
            float best = 1e30f, ground = first->position.z;
            bool found = false;
            for (const GroundTriangle& g : track.ground) {
                const Vec3 &a = g.c[0], &b = g.c[1], &c = g.c[2];
                const float px = first->position.x, py = first->position.y;
                const float det = (b.y - c.y) * (a.x - c.x) + (c.x - b.x) * (a.y - c.y);
                if (std::fabs(det) < 1e-6f) continue;
                const float l1 = ((b.y - c.y) * (px - c.x) + (c.x - b.x) * (py - c.y)) / det;
                const float l2 = ((c.y - a.y) * (px - c.x) + (a.x - c.x) * (py - c.y)) / det;
                const float l3 = 1.0f - l1 - l2;
                if (l1 < -0.001f || l2 < -0.001f || l3 < -0.001f) continue;
                const float z = l1 * a.z + l2 * b.z + l3 * c.z;
                const float d = std::fabs(z - first->position.z);
                if (d < best && d < 6.0f) { best = d; ground = z; found = true; }
            }
            if (found) {
                record.startX = first->position.x;
                record.startY = first->position.y;
                record.startZ = ground;
                record.startHeading = std::atan2(forward.y, forward.x) * 57.29577951f;
                LOG_INFO("tracks: %s starts at %s (%.1f, %.1f, %.1f) heading %.1f", track.name.c_str(), first->name.c_str(),
                         record.startX, record.startY, record.startZ, record.startHeading);
            }
        }
    }

    // ---- the zones, and the city's beside them
    const std::vector<Beside> city = OtherZones(world, gameFolder, existing);
    for (Piece& piece : track.pieces) {
        std::set<u32> shared;
        for (size_t k : piece.sees) shared.insert(track.pieces[k].shared.begin(), track.pieces[k].shared.end());
        piece.list.clear();
        for (u32 s : shared) piece.list.push_back(track.shared[s].section);
        for (size_t k : piece.sees) piece.list.push_back(track.pieces[k].section);
        std::vector<std::pair<float, const Beside*>> close;
        for (const Beside& zone : city) {
            const float d = Distance(piece.box, zone.box);
            if (d <= kBesideReach) close.push_back({ d, &zone });
        }
        std::sort(close.begin(), close.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        const auto add = [&](u32 number) {
            if (piece.list.size() < kMaxList && std::find(piece.list.begin(), piece.list.end(), number) == piece.list.end())
                piece.list.push_back(number);
        };
        for (const auto& [d, zone] : close) add(zone->zone + world.Visibility().CollisionBase());
        // ... with the texture sections those draw from: the game's libraries,
        // another track's shared ones.
        for (const auto& [d, zone] : close)
            for (u32 n : zone->list)
                if ((n >= 2400 && n < 2600) || (IsImportedSection(n) && n % 100 >= 40)) add(n);
        TrackZone z;
        z.id = piece.zone;
        z.ring = piece.ring;
        z.list = piece.list;
        record.zones.push_back(std::move(z));
    }
    const auto trackZone = [&](u32 id) {
        for (const ImportedTrack& other : existing) for (const TrackZone& z : other.zones) if (z.id == id) return true;
        return false;
    };
    for (const Beside& zone : city) {
        std::vector<std::pair<float, size_t>> close;
        for (size_t k = 0; k < track.pieces.size(); ++k) {
            const float d = Distance(zone.box, track.pieces[k].box);
            if (d <= kBesideReach) close.push_back({ d, k });
        }
        if (close.empty()) continue;
        std::sort(close.begin(), close.end());
        // What other tracks already added to this list counts too.
        size_t held = zone.list.size();
        if (!trackZone(zone.zone))              // a track's list has them in already
            for (const ImportedTrack& other : existing)
                for (const auto& [id, list] : other.beside) if (id == zone.zone) held += list.size();
        std::vector<u32> list;
        for (const auto& [d, k] : close) {
            std::vector<u32> more;
            for (u32 s : track.pieces[k].shared)
                if (std::find(list.begin(), list.end(), track.shared[s].section) == list.end()) more.push_back(track.shared[s].section);
            more.push_back(track.pieces[k].section);
            if (held + list.size() + more.size() > 72 || (d >= 1.0f && list.size() + more.size() > 16)) break;   // what touches it comes first
            list.insert(list.end(), more.begin(), more.end());
        }
        if (!list.empty()) record.beside.push_back({ zone.zone, std::move(list) });
    }
    report.zones += record.zones.size();
    LOG_INFO("tracks: %s at (%.0f, %.0f, %.1f): %zu zones, %zu sections (%zu of shared textures), %zu models, %zu vertices, "
             "textures up to %u, %.0f%% of the triangles, sees at least %.0f m, largest zone %.1f MiB",
             track.name.c_str(), track.offset.x, track.offset.y, track.offset.z, record.zones.size(), record.pieces.size(),
             track.shared.size(), record.models, record.vertices, limit, ratio * 100.0f, fit.view, fit.largest);
    existing.push_back(std::move(record));
    ++report.tracks;
    return true;
}

} // namespace

bool ImportTracks(const nfs::World& world, const std::wstring& gameFolder,
                  const std::vector<std::vector<std::wstring>>& groups, const TrackOptions& options,
                  const TrackProgress& progress, TrackReport& report, std::wstring& error) {
    report = TrackReport{};
    const std::wstring models = gameFolder + L"\\models", region = world.Region();
    if (groups.empty()) { error = L"No .kn5 file was chosen."; return false; }
    if (world.StreamBytes().size == 0 || ::GetFileAttributesW(nfs::ShippedTrackFile(gameFolder, region, region + L".BUN").c_str()) == INVALID_FILE_ATTRIBUTES) {
        error = L"Maps can be brought into Underground 2's regions, and the areas made from them, only.";
        return false;
    }
    Template t;
    if (!FindTemplate(world, t, error)) return false;

    std::vector<ImportedTrack> tracks;
    ReadTracks(models, region, tracks);
    const std::vector<ImportedTrack> before = tracks;
    u64 highest = world.StreamBytes().size;
    for (const nfs::Section& s : world.Table().Sections()) highest = std::max<u64>(highest, s.streamOffset + s.streamSize);
    std::vector<SpanOverlayInfo> spans;
    ListSpanOverlays(models, region, spans);
    for (const SpanOverlayInfo& s : spans) if (!s.layoutFile) highest = std::max<u64>(highest, s.fileOffset + s.byteCount);

    std::vector<u32> written;
    const auto undo = [&] {
        DeleteSections(models, region, written);
        WriteTracks(models, region, before);
        std::wstring unused;
        WriteRegion(gameFolder, region, unused);
    };
    int next = FirstFreeLetter(gameFolder, region, true);
    for (size_t g = 0; g < groups.size(); ++g) {
        if (groups[g].empty()) continue;
        Track track;
        track.files = groups[g];
        track.name = TrackName(groups[g], tracks);
        const auto step = [&](float f, const std::wstring& text) {
            std::wstring line = text;
            if (groups.size() > 1) line = L"(" + std::to_wstring(g + 1) + L"/" + std::to_wstring(groups.size()) + L") " + text;
            return !progress || progress(((float)g + f) / (float)groups.size() * 0.98f, line);
        };
        std::wstring why;
        if (!ImportOne(world, gameFolder, track, options, t, tracks, kLastLetter + 1 - next, highest, written, step, report, why)) {
            undo();
            error = why.empty() ? L"The import was stopped; nothing was changed." : why;
            return false;
        }
        next = tracks.back().firstLetter + tracks.back().letters;
    }
    if (progress) progress(0.98f, L"Writing the region's zones...");
    std::wstring message;
    if (!WriteTracks(models, region, tracks)) {
        undo();
        error = L"Could not write " + TracksPath(models, region) + L".";
        return false;
    }
    if (!WriteRegion(gameFolder, region, message)) {
        undo();
        error = message;
        return false;
    }
    if (report.outside)
        report.warnings.push_back(std::to_wstring(report.outside) + L" collision polygons lie too far from the middle of the map, where the game's collision cannot reach: that part is drawn but cannot be driven on.");
    if (report.badTextures)
        report.warnings.push_back(std::to_wstring(report.badTextures) + L" textures could not be read and are grey.");
    if (progress) progress(1.0f, L"Done.");
    return true;
}

bool RemoveTrack(const nfs::World& world, const std::wstring& gameFolder, size_t index, std::wstring& error,
                 RemovedTrack* keep) {
    const std::wstring models = gameFolder + L"\\models", region = world.Region();
    std::vector<ImportedTrack> tracks;
    ReadTracks(models, region, tracks);
    if (index >= tracks.size()) { error = L"That map is not there any more."; return false; }
    const ImportedTrack gone = tracks[index];
    std::vector<u32> numbers;
    for (const TrackPiece& p : gone.pieces) numbers.push_back(p.number);
    if (keep) {
        // Put aside first, whole: with a file that does not move (the game or
        // another program has it), the map stays.
        std::vector<std::wstring> moved;
        for (const std::wstring& file : SectionFiles(region, numbers)) {
            const std::wstring path = models + L"\\" + file;
            if (::GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
            if (MoveOver(path, keep->folder + L"\\" + file)) { moved.push_back(file); continue; }
            for (const std::wstring& back : moved) MoveOver(keep->folder + L"\\" + back, models + L"\\" + back);
            error = L"Could not move " + path + L" aside, so the map was left in.";
            return false;
        }
        keep->region = region;
        keep->index = index;
        keep->track = gone;
        keep->files = std::move(moved);
    }
    tracks.erase(tracks.begin() + (ptrdiff_t)index);
    // The list first: should the files not go, nothing names them any more.
    if (!WriteTracks(models, region, tracks)) {
        if (keep) for (const std::wstring& back : keep->files) MoveOver(keep->folder + L"\\" + back, models + L"\\" + back);
        error = L"Could not write " + TracksPath(models, region) + L".";
        return false;
    }
    DeleteSections(models, region, numbers);
    std::wstring message;
    if (!WriteRegion(gameFolder, region, message)) { error = message; return false; }
    LOG_INFO("tracks: %s taken out of %S, %zu sections", gone.name.c_str(), region.c_str(), numbers.size());
    return true;
}

bool RestoreTrack(const std::wstring& gameFolder, const RemovedTrack& removed, std::wstring& error) {
    const std::wstring models = gameFolder + L"\\models";
    std::vector<ImportedTrack> tracks;
    ReadTracks(models, removed.region, tracks);
    for (const std::wstring& file : removed.files)
        if (::GetFileAttributesW((models + L"\\" + file).c_str()) != INVALID_FILE_ATTRIBUTES) {
            error = L"The map cannot come back: another one has its place now (" + file + L").";
            return false;
        }
    std::vector<std::wstring> moved;
    const auto undo = [&] { for (const std::wstring& back : moved) MoveOver(models + L"\\" + back, removed.folder + L"\\" + back); };
    for (const std::wstring& file : removed.files) {
        if (MoveOver(removed.folder + L"\\" + file, models + L"\\" + file)) { moved.push_back(file); continue; }
        undo();
        error = L"Could not put " + file + L" back into the models folder.";
        return false;
    }
    tracks.insert(tracks.begin() + (ptrdiff_t)std::min(removed.index, tracks.size()), removed.track);
    if (!WriteTracks(models, removed.region, tracks)) {
        undo();
        error = L"Could not write " + TracksPath(models, removed.region) + L".";
        return false;
    }
    LOG_INFO("tracks: %s put back into %S", removed.track.name.c_str(), removed.region.c_str());
    return WriteRegion(gameFolder, removed.region, error);
}

} // namespace io
