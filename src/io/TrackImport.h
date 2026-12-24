#pragma once

#include "core/Math.h"
#include "core/Types.h"

#include <functional>
#include <set>
#include <string>
#include <vector>

namespace nfs { class World; }

namespace io {

// Whole Assetto Corsa tracks (.kn5) brought into a region of the game as
// streaming sections of their own.
//
// A track is far too large for one model (the index buffers are 16 bit) and
// for the memory the game streams into, so it is taken apart the way the
// game's own city is:
//
//   - the ground is cut into square pieces, smaller where there is more in
//     them. Each piece is a section -- its models, its collision, its
//     textures -- numbered past the game's letters (2700 and up, as
//     io/RegionImport's; loader/src/Limits.cpp opens them), and a visibility
//     zone over exactly that piece of ground;
//   - no model has more than kMaxVertices vertices: what is larger is split,
//     nothing is thrown away for it;
//   - a texture many pieces draw with goes into a section of its own that is
//     loaded with any of them, instead of into every one;
//   - each zone's list loads what lies around it, nearest first, up to the
//     view distance and the memory budget. When not even the surroundings
//     fit, textures are halved and then the meshes thinned until they do;
//   - zones never overlap the city's or another track's, and cover the ground
//     round the track, so driving from one to the other crosses from list to
//     list: the game streams ahead and shows no loading screen;
//   - the city's zones beside the track load its nearest pieces, and the
//     track's zones beside the city the city's.
//
// <models>\kn5maps-<REGION>.txt describes the result: which files, where, and
// every section and zone. The region file the game reads is made from it
// (ApplyImports), so it is all the state there is besides the section files.

constexpr size_t kMaxVertices = 65000;   // a model's vertices

struct TrackPiece {                 // one section
    u32   number = 0;
    float x = 0, y = 0, radius = 0;
    u32   order = 0;
};
struct TrackZone {
    u32 id = 0;
    std::vector<Vec2> ring;
    std::vector<u32>  list;         // section numbers it loads
};
struct ImportedTrack {
    std::string name;               // UTF-8, as shown
    std::vector<std::wstring> files;
    int   firstLetter = 0, letters = 0;
    Vec3  offset;
    float yawDegrees = 0.0f, scale = 1.0f, brightness = 1.0f;
    float minX = 0, minY = 0, maxX = 0, maxY = 0;   // where it lies
    float startX = 0, startY = 0, startZ = 0;       // a point on its ground
    float startHeading = 0;                         // along the road there, degrees from +X
    size_t vertices = 0, triangles = 0, models = 0, textures = 0;
    std::vector<TrackPiece> pieces;
    std::vector<TrackZone>  zones;
    std::vector<std::pair<u32, std::vector<u32>>> beside;   // the city's zones, and what each loads of it
};

std::wstring TracksPath(const std::wstring& modelsFolder, const std::wstring& region);
bool ReadTracks(const std::wstring& modelsFolder, const std::wstring& region, std::vector<ImportedTrack>& out);
bool WriteTracks(const std::wstring& modelsFolder, const std::wstring& region, const std::vector<ImportedTrack>& list);
// Whether the region holds anything the served region file has to be read for.
bool HasImportedSections(const std::wstring& modelsFolder, const std::wstring& region);

struct TrackOptions {
    float scale = 1.0f;
    float yawDegrees = 0.0f;
    float brightness = 1.0f;        // of the baked light, 1 = the texture as it is
    float viewDistance = 700.0f;
    u32   textureLimit = 512;       // the largest side of a texture
    u32   budgetMiB = 64;           // what one zone may load of the tracks
    bool  collision = true;
    // Where the solid meshes leave holes (a road edge with nothing past it, a
    // car park drawn but never made solid), what is drawn facing up there is
    // made solid too, so a car does not fall through the picture.
    bool  fillGaps = true;
    // Where: beside the city, as near `beside` as there is room; or exactly there.
    bool  automatic = true;
    Vec3  offset;
    Vec3  beside;
};

struct TrackReport {
    size_t tracks = 0, files = 0;
    size_t vertices = 0, triangles = 0;    // as they came
    size_t models = 0, writtenVertices = 0;
    size_t oversized = 0;                  // meshes joined or drawn with one texture past kMaxVertices, split
    size_t largestModel = 0;               // vertices of the largest model written
    size_t sections = 0, zones = 0, textures = 0, collision = 0;
    size_t outside = 0;                    // collision polygons past the game's range, left out
    size_t badTextures = 0;
    size_t overlays = 0;                   // meshes lifted off what they lie on (groove, decals)
    size_t duplicates = 0;                 // triangles drawn twice in one place, left out
    u32    textureLimit = 0;               // what the budget left of it
    float  meshRatio = 1.0f;               // triangles kept, 1 = all
    float  viewDistance = 0.0f;            // the nearest any zone sees
    float  largestZoneMiB = 0.0f;
    std::vector<std::wstring> warnings;
};

// Progress: 0..1 and what is being done. Returning false stops the import;
// nothing it wrote stays.
using TrackProgress = std::function<bool(float, const std::wstring&)>;

// The files as tracks: those of one folder are one track (Assetto Corsa keeps
// a track in several files with one origin), those of different folders are
// different ones.
std::vector<std::vector<std::wstring>> GroupTrackFiles(const std::vector<std::wstring>& files);
// Every .kn5 of a folder and the folders in it, up to three deep. A car's or
// a collider's is left out by the caller's choice, not here.
std::vector<std::wstring> FindTrackFiles(const std::wstring& folder);
// The files of a track's folder (names, lower case) that only layouts other
// than its largest draw: two layouts' roads and barriers lie in each other.
std::set<std::wstring> OtherLayoutFiles(const std::wstring& folder);

// Brings every group in, all or nothing. `world` is the open region: one of
// the game's own or one the editor made (io/RegionCreate.h). In an empty one a
// map may lie anywhere nothing of the region's own does, the hidden city's
// place included. The region must be opened again afterwards.
bool ImportTracks(const nfs::World& world, const std::wstring& gameFolder,
                  const std::vector<std::vector<std::wstring>>& groups, const TrackOptions& options,
                  const TrackProgress& progress, TrackReport& report, std::wstring& error);

// A map taken out, with what it takes to put it back: its section files lie in
// `folder`, which the caller made and clears.
struct RemovedTrack {
    std::wstring folder, region;
    size_t index = 0;
    ImportedTrack track;
    std::vector<std::wstring> files;
};

// Takes one out again: its sections and everything that names them. With
// `keep` (its folder set) the files are moved there instead of deleted.
bool RemoveTrack(const nfs::World& world, const std::wstring& gameFolder, size_t index, std::wstring& error,
                 RemovedTrack* keep = nullptr);
bool RestoreTrack(const std::wstring& gameFolder, const RemovedTrack& removed, std::wstring& error);

// The first section letter nothing imported uses yet (27..64).
int FirstFreeLetter(const std::wstring& gameFolder, const std::wstring& region, bool forTrack = false);

// Whether a section number is an imported one's.
inline bool IsImportedSection(u32 number) { return number >= 2700 && number < 6400; }

} // namespace io
