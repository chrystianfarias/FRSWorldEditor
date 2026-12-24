#pragma once

#include "core/Math.h"
#include "core/Types.h"

#include <string>
#include <vector>

// Reads Assetto Corsa's model files (.kn5).
//
// A KN5 is one stream, read from the front with no table of contents:
//
//   "sc6969", u32 version (an extra u32 when it is above 5)
//   textures:  count, then each { i32 active, name, u32 size, the image file }
//   materials: count, then each { name, shader, u8 blend, u8 alpha tested,
//              u32 depth mode (version above 4), properties, samplers }
//   one tree of nodes: { u32 class, name, u32 children, u8 active, body }
//              class 1 = a transform, 2 = a mesh, 3 = a skinned mesh
//
// Strings are a u32 length and that many bytes. The images are whole files --
// DDS mostly, PNG and JPEG besides -- decoded by io/ImageDecode.h.
//
// Axes: metres, Y up, right-handed. The meshes handed out here are already in
// the editor's (and the game's) space, Z up, with every node transform applied:
// game(x, y, z) = kn5(x, -z, y). Triangles are counter-clockwise seen from the
// side their normals point to, whichever way round the file had them.
namespace kn5 {

struct Texture {
    std::string     name;
    std::vector<u8> bytes;      // the image file, as it was packed
};

struct Material {
    std::string name;
    std::string shader;
    bool        alphaBlend = false;
    bool        alphaTest  = false;
    int         texture    = -1;   // the diffuse one, into Model::textures; -1 = none
    float       diffuse    = 1.0f; // ksDiffuse, for materials without a texture
};

struct Mesh {
    std::string       name;
    std::vector<Vec3> positions;
    std::vector<Vec3> normals;
    std::vector<Vec2> uvs;         // v runs down, as in the game
    std::vector<u32>  indices;     // three a triangle
    int               material = -1;
    bool              visible  = true;   // drawn: active, visible and renderable
    // A name that starts with a number ("1ROAD_main") is what makes a mesh
    // solid in Assetto Corsa; the letters after it name the surface.
    bool              physical = false;
    std::string       surface;     // those letters, upper case
};

// An empty node Assetto Corsa places a car at: AC_START_0 (the grid, 0 at
// the front), AC_PIT_0, AC_HOTLAP_START_0, AC_TIME_ATTACK_0. In game axes.
struct Spawn {
    std::string name;
    Vec3        position;
    Vec3        forward;       // the node's own Z axis
};

struct Model {
    std::wstring          path;
    std::vector<Spawn>    spawns;
    u32                   version = 0;
    std::vector<Texture>  textures;
    std::vector<Material> materials;
    std::vector<Mesh>     meshes;

    size_t VertexCount() const;
    size_t TriangleCount() const;
};

// False with a reason a person can act on. A file that ends early, a count
// that cannot be true and an index past its mesh all fail instead of being
// guessed at.
bool Read(const std::wstring& path, Model& out, std::wstring& error);

// The same from bytes already in memory.
bool Parse(const u8* data, size_t size, Model& out, std::wstring& error);

} // namespace kn5
