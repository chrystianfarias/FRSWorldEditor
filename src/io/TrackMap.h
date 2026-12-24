#pragma once
// The track's map: TRACKS\TRACKMAP<n>.BIN, the picture the game shows as the
// minimap while driving and in Quick Race, and where it sits in the world.
//
// The picture is one 512x512 DXT3 texture named TRACKMAP<n> (7 levels, alpha
// 0: the HUD masks it). Its place comes only from the track's TrackInfo
// (docs/NFSU2-FORMATS.md, "Track maps"): 0xAC, 0xB0 the world point at its top
// left, 0xB4 how many metres it spans across, 0xB8 a turn (left at 0 here: the
// map is drawn north up), 0xC0 the HUD's zoom; 0x118..0x124 the Quick Race
// window onto it. Every retail L4RA map is framed alike: px = (x - left) /
// width * 512, py = (top - y) / width * 512.
//
// Written for a region the editor made (its .frsregion): the editor's copy in
// models\files\TRACKS, the game's own files untouched.

#include "core/Math.h"
#include "core/Types.h"

#include <string>
#include <vector>

namespace io {

constexpr u32 kTrackMapSide = 512;

struct TrackMapFrame {
    float left = 0.0f, top = 0.0f;   // world point at the picture's top left
    float width = 1000.0f;           // metres across (and down: it is square)
    float hudZoom = 1.5f;            // TrackMapCalibrationZoomIn, retail 1.5
    // The Quick Race window, in pixels of the picture: 0 width = the whole map.
    float menuLeft = 0.0f, menuTop = 0.0f, menuWidth = 0.0f;

    Vec2 ToPixel(float x, float y) const {
        return { (x - left) / width * (float)kTrackMapSide, (top - y) / width * (float)kTrackMapSide };
    }
};

// Between a frame and the fields of a TrackInfo entry (0x128 bytes).
void FrameFromInfo(const std::vector<u8>& info, TrackMapFrame& frame);
void FrameIntoInfo(const TrackMapFrame& frame, std::vector<u8>& info);

// The frame a region's track has now (from its .frsregion). False when the
// track is no region the editor made.
bool ReadTrackMapFrame(const std::wstring& gameFolder, u16 track, TrackMapFrame& out);

// TRACKMAP<track>.BIN holding `bgra` (512 x 512, top row first), built on the
// track's present map or the game's own of 4000. Writes nothing.
bool BuildTrackMap(const std::wstring& gameFolder, u16 track, const std::vector<u32>& bgra, std::vector<u8>& map,
                   std::wstring& message);

// Writes `bgra` as the map of a region the editor made, and `frame` into its
// TrackInfo. The game shows it from its next start.
bool WriteTrackMap(const std::wstring& gameFolder, u16 track, const std::vector<u32>& bgra,
                   const TrackMapFrame& frame, std::wstring& message);

} // namespace io
