#include "io/Minimap.h"

#include "nfs/Collision.h"
#include "nfs/World.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace minimap {

namespace {

bool IsRoad(u8 surface) {
    if (surface == nfs::kSurfaceRoad) return true;
    const char* name = nfs::SurfaceName(surface);
    if (!name) return false;
    std::string text = name;
    for (char& c : text) c = (char)std::toupper((unsigned char)c);
    return text.find("ROAD") != std::string::npos || text.find("ASPHALT") != std::string::npos ||
           text.find("CONCRETE") != std::string::npos || text.find("STREET") != std::string::npos;
}

// ARGB -> the four bytes BGRA as a little-endian u32 holds them: the same value.
struct Canvas {
    int side;
    std::vector<u32> pixels;
    explicit Canvas(int s, u32 fill) : side(s), pixels((size_t)s * s, fill) {}

    void Triangle(Vec2 a, Vec2 b, Vec2 c, u32 color) {
        const float minX = std::floor(std::min({ a.x, b.x, c.x })), maxX = std::ceil(std::max({ a.x, b.x, c.x }));
        const float minY = std::floor(std::min({ a.y, b.y, c.y })), maxY = std::ceil(std::max({ a.y, b.y, c.y }));
        if (maxX < 0 || maxY < 0 || minX >= side || minY >= side) return;
        const int x0 = std::max(0, (int)minX), x1 = std::min(side - 1, (int)maxX);
        const int y0 = std::max(0, (int)minY), y1 = std::min(side - 1, (int)maxY);
        const float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
        if (std::fabs(area) < 1e-6f) return;
        const float s = area > 0 ? 1.0f : -1.0f;
        for (int y = y0; y <= y1; ++y) {
            const float py = (float)y + 0.5f;
            for (int x = x0; x <= x1; ++x) {
                const float px = (float)x + 0.5f;
                const float w0 = ((b.x - a.x) * (py - a.y) - (b.y - a.y) * (px - a.x)) * s;
                const float w1 = ((c.x - b.x) * (py - b.y) - (c.y - b.y) * (px - b.x)) * s;
                const float w2 = ((a.x - c.x) * (py - c.y) - (a.y - c.y) * (px - c.x)) * s;
                if (w0 >= 0 && w1 >= 0 && w2 >= 0) pixels[(size_t)y * side + x] = color;
            }
        }
    }

    // A thick line: a quad and round ends.
    void Line(Vec2 a, Vec2 b, float width, u32 color) {
        const Vec2 d{ b.x - a.x, b.y - a.y };
        const float length = std::sqrt(d.x * d.x + d.y * d.y);
        const float h = width * 0.5f;
        if (length > 1e-4f) {
            const Vec2 n{ -d.y / length * h, d.x / length * h };
            const Vec2 p0{ a.x + n.x, a.y + n.y }, p1{ b.x + n.x, b.y + n.y }, p2{ b.x - n.x, b.y - n.y }, p3{ a.x - n.x, a.y - n.y };
            Triangle(p0, p1, p2, color);
            Triangle(p0, p2, p3, color);
        }
        Dot(a, h, color);
        Dot(b, h, color);
    }

    void Dot(Vec2 c, float r, u32 color) {
        const int x0 = std::max(0, (int)std::floor(c.x - r)), x1 = std::min(side - 1, (int)std::ceil(c.x + r));
        const int y0 = std::max(0, (int)std::floor(c.y - r)), y1 = std::min(side - 1, (int)std::ceil(c.y + r));
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                const float dx = (float)x + 0.5f - c.x, dy = (float)y + 0.5f - c.y;
                if (dx * dx + dy * dy <= r * r) pixels[(size_t)y * side + x] = color;
            }
    }
};

u32 Average4(u32 a, u32 b, u32 c, u32 d) {
    u32 out = 0;
    for (int k = 0; k < 4; ++k) {
        const u32 sum = ((a >> (8 * k)) & 0xFF) + ((b >> (8 * k)) & 0xFF) + ((c >> (8 * k)) & 0xFF) + ((d >> (8 * k)) & 0xFF);
        out |= ((sum + 2) / 4) << (8 * k);
    }
    return out;
}

} // namespace

Ground CollectGround(nfs::World& world) {
    Ground ground;
    const bool empty = world.EmptyCity();
    for (const nfs::Section& section : world.Table().Sections()) {
        if (empty && !world.Brought(section.number)) continue;
        const nfs::LoadedSection* loaded = world.LoadSection(section);
        if (!loaded) continue;
        for (const nfs::CollisionPack& pack : loaded->collision) {
            for (const nfs::CollisionPolygon& p : pack.polygons) {
                if (p.raceGroup != 0) continue;              // race-only barriers come and go
                if (p.barrier) {
                    ground.barriers.push_back({ { p.corners[0].x, p.corners[0].y }, { p.corners[2].x, p.corners[2].y } });
                    continue;
                }
                if (p.Vertical()) continue;
                const bool road = IsRoad(p.surface);
                const auto add = [&](const Vec3& a, const Vec3& b, const Vec3& c) {
                    Ground::Triangle t{ { { a.x, a.y }, { b.x, b.y }, { c.x, c.y } }, road };
                    for (const Vec2& v : t.c) {
                        ground.min.x = std::min(ground.min.x, v.x); ground.min.y = std::min(ground.min.y, v.y);
                        ground.max.x = std::max(ground.max.x, v.x); ground.max.y = std::max(ground.max.y, v.y);
                    }
                    ground.triangles.push_back(t);
                };
                add(p.corners[0], p.corners[1], p.corners[2]);
                if (p.quad) add(p.corners[0], p.corners[2], p.corners[3]);
            }
        }
    }
    return ground;
}

void ApplyPreset(int preset, Style& style) {
    switch (preset) {
    case 0: style.background = 0xFF0E1A24; style.ground = 0xFF223442; style.road = 0xFFC9D6DF; style.edge = 0xFF6F8796;
            style.barrier = 0xFF4C6575; style.route = 0xFFF2C230; break;
    case 1: style.background = 0xFF0B140B; style.ground = 0xFF1C2E17; style.road = 0xFF8FE01A; style.edge = 0xFF4F7A12;
            style.barrier = 0xFF3B5A22; style.route = 0xFFFFFFFF; break;
    case 2: style.background = 0xFF05060A; style.ground = 0xFF14161F; style.road = 0xFF8C93A8; style.edge = 0xFF3A3F52;
            style.barrier = 0xFF2A2E3C; style.route = 0xFF39C6FF; break;
    case 3: style.background = 0xFFE9EDF0; style.ground = 0xFFCAD3D9; style.road = 0xFF39434B; style.edge = 0xFF6C7880;
            style.barrier = 0xFF9AA6AE; style.route = 0xFFE0402A; break;
    default: break;
    }
}

std::vector<u32> Render(const Ground& ground, const io::TrackMapFrame& frame, const Style& style,
                        const std::vector<Vec2>& route, bool loop) {
    // Drawn at twice the size and halved: smooth edges.
    constexpr int kScale = 2;
    const int side = (int)io::kTrackMapSide * kScale;
    Canvas canvas(side, style.background);
    const auto at = [&](Vec2 world) {
        const Vec2 p = frame.ToPixel(world.x, world.y);
        return Vec2{ p.x * kScale, p.y * kScale };
    };
    if (style.showGround)
        for (const auto& t : ground.triangles)
            if (!t.road) canvas.Triangle(at(t.c[0]), at(t.c[1]), at(t.c[2]), style.ground);
    // The road's outline: the road drawn a little wider in the edge colour
    // first, then the road itself over it.
    const float pixelsPerMetre = (float)side / std::max(1.0f, frame.width);
    if (style.showEdges) {
        const float grow = std::max(1.2f, 1.6f * kScale);
        for (const auto& t : ground.triangles) {
            if (!t.road) continue;
            const Vec2 a = at(t.c[0]), b = at(t.c[1]), c = at(t.c[2]);
            canvas.Line(a, b, grow, style.edge);
            canvas.Line(b, c, grow, style.edge);
            canvas.Line(c, a, grow, style.edge);
        }
    }
    for (const auto& t : ground.triangles)
        if (t.road) canvas.Triangle(at(t.c[0]), at(t.c[1]), at(t.c[2]), style.road);
    // A road narrower than a pixel or two would vanish at this scale: drawn as
    // a line at least that wide.
    if (pixelsPerMetre < 0.35f * kScale)
        for (const auto& t : ground.triangles)
            if (t.road) canvas.Line(at(t.c[0]), at(t.c[1]), 1.3f * kScale, style.road);
    if (style.showBarriers)
        for (const auto& [a, b] : ground.barriers) canvas.Line(at(a), at(b), 1.0f * kScale, style.barrier);
    if (route.size() >= 2) {
        const float w = style.routeWidth * kScale;
        for (size_t k = 0; k + 1 < route.size(); ++k) canvas.Line(at(route[k]), at(route[k + 1]), w, style.route);
        if (loop) canvas.Line(at(route.back()), at(route.front()), w, style.route);
    }
    std::vector<u32> out((size_t)io::kTrackMapSide * io::kTrackMapSide);
    for (u32 y = 0; y < io::kTrackMapSide; ++y)
        for (u32 x = 0; x < io::kTrackMapSide; ++x) {
            const size_t s = (size_t)(y * 2) * side + x * 2;
            out[(size_t)y * io::kTrackMapSide + x] =
                0xFF000000u | (Average4(canvas.pixels[s], canvas.pixels[s + 1], canvas.pixels[s + side], canvas.pixels[s + side + 1]) & 0x00FFFFFFu);
        }
    return out;
}

io::TrackMapFrame FrameAround(Vec2 min, Vec2 max, float margin) {
    io::TrackMapFrame frame;
    const float w = std::max(max.x - min.x, max.y - min.y);
    const float side = std::max(50.0f, w * (1.0f + 2.0f * margin));
    const Vec2 centre{ (min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f };
    frame.left = centre.x - side * 0.5f;
    frame.top = centre.y + side * 0.5f;
    frame.width = side;
    return frame;
}

} // namespace minimap
