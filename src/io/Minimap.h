#pragma once
// Draws a track's map picture (io/TrackMap.h) from what the car drives on:
// the region's collision -- roads, the rest of the ground, the barriers --
// and a race's route over it. Pure: no files, no game.

#include "core/Math.h"
#include "core/Types.h"
#include "io/TrackMap.h"

#include <vector>

namespace nfs { class World; }

namespace minimap {

struct Ground {
    struct Triangle { Vec2 c[3]; bool road; };
    std::vector<Triangle> triangles;
    std::vector<std::pair<Vec2, Vec2>> barriers;
    Vec2 min{ 1e30f, 1e30f }, max{ -1e30f, -1e30f };   // of the triangles
    bool Empty() const { return triangles.empty(); }
};

// Every ground polygon and barrier of the region's own sections (for an area
// made for maps: what was brought in). Loads the sections it needs.
Ground CollectGround(nfs::World& world);

struct Style {
    u32 background = 0xFF0E1A24;   // ARGB
    u32 ground     = 0xFF223442;
    u32 road       = 0xFFC9D6DF;
    u32 edge       = 0xFF6F8796;   // a thin line along the road's outline
    u32 barrier    = 0xFF4C6575;
    u32 route      = 0xFFF2C230;
    bool showGround = true;
    bool showBarriers = false;
    bool showEdges = true;
    float routeWidth = 5.0f;       // pixels of the 512
};

// The colour sets offered by name: 0 NFSU2 (dark blue), 1 green, 2 night,
// 3 light. Anything else leaves `style` as it is.
void ApplyPreset(int preset, Style& style);

// The 512x512 picture, BGRA (the ARGB colours as stored in memory), top row
// first. `route` (world x, y) is drawn over it when it has two points or more;
// `loop` closes it.
std::vector<u32> Render(const Ground& ground, const io::TrackMapFrame& frame, const Style& style,
                        const std::vector<Vec2>& route = {}, bool loop = false);

// A frame that holds the box (a margin around it), square, north up.
io::TrackMapFrame FrameAround(Vec2 min, Vec2 max, float margin = 0.06f);

} // namespace minimap
