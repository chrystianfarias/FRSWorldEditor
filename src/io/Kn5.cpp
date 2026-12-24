#include "io/Kn5.h"

#include "core/Log.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace kn5 {

namespace {

constexpr int kMaxDepth = 256;            // of the node tree: more is a damaged file

// Reads from the front and remembers the first thing that did not fit.
struct Reader {
    const u8* data;
    size_t    size;
    size_t    at = 0;
    bool      ok = true;

    size_t Left() const { return size - at; }

    bool Take(void* out, size_t bytes) {
        if (!ok || bytes > Left()) { ok = false; std::memset(out, 0, bytes); return false; }
        std::memcpy(out, data + at, bytes);
        at += bytes;
        return true;
    }
    bool Skip(size_t bytes) {
        if (!ok || bytes > Left()) { ok = false; return false; }
        at += bytes;
        return true;
    }
    template <class T> T Get() { T v{}; Take(&v, sizeof(T)); return v; }

    std::string Text() {
        const u32 length = Get<u32>();
        if (!ok || length > Left() || length > 4096) { ok = false; return {}; }
        std::string out((const char*)data + at, length);
        at += length;
        return out;
    }

    // A count of things that each take at least `least` bytes.
    u32 Count(size_t least) {
        const u32 n = Get<u32>();
        if (!ok || (least && n > Left() / least)) { ok = false; return 0; }
        return n;
    }
};

std::string Upper(std::string text) {
    for (char& c : text) c = (char)::toupper((unsigned char)c);
    return text;
}

// "1ROAD_main" -> physical, "ROAD". "0..." and names without a number are not.
void ReadPhysicalName(Mesh& mesh) {
    const std::string& name = mesh.name;
    size_t digits = 0;
    bool nonZero = false;
    while (digits < name.size() && name[digits] >= '0' && name[digits] <= '9') {
        nonZero |= name[digits] != '0';
        ++digits;
    }
    if (!digits || !nonZero || digits >= name.size()) return;
    size_t end = digits;
    while (end < name.size() && ((name[end] >= 'a' && name[end] <= 'z') || (name[end] >= 'A' && name[end] <= 'Z')))
        ++end;
    if (end == digits) return;
    mesh.physical = true;
    mesh.surface = Upper(name.substr(digits, end - digits));
}

Vec3 ToGame(const Vec3& v) { return { v.x, -v.z, v.y }; }

bool Finite(const Vec3& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::fabs(v.x) < 1e6f &&
           std::fabs(v.y) < 1e6f && std::fabs(v.z) < 1e6f;
}

// Which way round a mesh is stored differs between exporters. Its normals
// say which side is the outside, so every mesh is turned to agree with them
// as a whole: one triangle with a smoothed normal does not decide alone.
void FixWinding(Mesh& mesh) {
    double agree = 0.0;
    for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
        const u32 a = mesh.indices[t], b = mesh.indices[t + 1], c = mesh.indices[t + 2];
        const Vec3 face = Cross(mesh.positions[b] - mesh.positions[a], mesh.positions[c] - mesh.positions[a]);
        agree += Dot(face, mesh.normals[a] + mesh.normals[b] + mesh.normals[c]);
    }
    if (agree >= 0.0) return;
    for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3) std::swap(mesh.indices[t + 1], mesh.indices[t + 2]);
}

bool ReadMesh(Reader& in, bool skinned, const Mat4& world, bool active, Model& model, std::string name) {
    in.Get<u8>();                                       // casts shadows
    const bool visible = in.Get<u8>() != 0;
    in.Get<u8>();                                       // transparent: the material says it too
    if (skinned) {
        const u32 bones = in.Count(4 + 64);
        for (u32 b = 0; b < bones && in.ok; ++b) { in.Text(); in.Skip(64); }
    }

    const size_t stride = skinned ? 76 : 44;
    const u32 vertices = in.Count(stride);
    if (!in.ok) return false;

    Mesh mesh;
    mesh.name = std::move(name);
    mesh.positions.resize(vertices);
    mesh.normals.resize(vertices);
    mesh.uvs.resize(vertices);
    bool finite = true;
    for (u32 v = 0; v < vertices; ++v) {
        float f[8];
        std::memcpy(f, in.data + in.at + (size_t)v * stride, sizeof(f));
        const Vec3 p = ToGame(world.TransformPoint({ f[0], f[1], f[2] }));
        const Vec3 n = ToGame(world.TransformDirection({ f[3], f[4], f[5] }));
        finite = finite && Finite(p);
        mesh.positions[v] = p;
        mesh.normals[v] = Finite(n) && Length(n) > 1e-6f ? Normalize(n) : Vec3{ 0.0f, 0.0f, 1.0f };
        mesh.uvs[v] = { std::isfinite(f[6]) ? f[6] : 0.0f, std::isfinite(f[7]) ? f[7] : 0.0f };
    }
    in.Skip((size_t)vertices * stride);

    const u32 indices = in.Count(2);
    if (!in.ok) return false;
    mesh.indices.resize(indices / 3 * 3);
    size_t kept = 0;
    for (size_t t = 0; t + 2 < indices; t += 3) {
        u16 k[3];
        std::memcpy(k, in.data + in.at + t * 2, 6);
        if (k[0] >= vertices || k[1] >= vertices || k[2] >= vertices) continue;   // names no vertex: no triangle
        if (k[0] == k[1] || k[1] == k[2] || k[2] == k[0]) continue;
        mesh.indices[kept++] = k[0];
        mesh.indices[kept++] = k[1];
        mesh.indices[kept++] = k[2];
    }
    mesh.indices.resize(kept);
    in.Skip((size_t)indices * 2);

    mesh.material = (int)in.Get<u32>();
    in.Get<u32>();                                      // layer
    const float from = in.Get<float>();                 // drawn from this distance
    in.Get<float>();                                    // ... to this one
    bool renderable = true;
    if (!skinned) {
        in.Skip(16);                                    // bounding sphere
        renderable = in.Get<u8>() != 0;
    }
    if (!in.ok) return false;

    if (mesh.material < 0 || (size_t)mesh.material >= model.materials.size()) mesh.material = -1;
    // A mesh that starts at a distance is the far copy of one already there.
    mesh.visible = active && visible && renderable && !(from > 1.0f);
    ReadPhysicalName(mesh);
    if (!finite) {
        LOG_WARN("kn5: mesh '%s' has positions that are not numbers; left out", mesh.name.c_str());
        return true;
    }
    if (mesh.indices.empty()) return true;
    FixWinding(mesh);
    model.meshes.push_back(std::move(mesh));
    return true;
}

bool ReadNode(Reader& in, const Mat4& parent, bool parentActive, Model& model, int depth) {
    if (depth > kMaxDepth) { in.ok = false; return false; }
    const u32 kind = in.Get<u32>();
    std::string name = in.Text();
    const u32 children = in.Count(13);
    const bool active = in.Get<u8>() != 0 && parentActive;
    if (!in.ok) return false;

    Mat4 world = parent;
    if (kind == 1) {
        Mat4 local;
        in.Take(local.m, sizeof(local.m));              // rows, translation in the last
        world = local * parent;
        if (name.rfind("AC_START_", 0) == 0 || name.rfind("AC_PIT_", 0) == 0 || name.rfind("AC_HOTLAP_START", 0) == 0 ||
            name.rfind("AC_TIME_ATTACK", 0) == 0) {
            Spawn spawn;
            spawn.name = name;
            spawn.position = ToGame(world.TransformPoint({ 0.0f, 0.0f, 0.0f }));
            spawn.forward = ToGame(world.TransformDirection({ 0.0f, 0.0f, 1.0f }));
            if (Finite(spawn.position) && Finite(spawn.forward)) model.spawns.push_back(std::move(spawn));
        }
    } else if (kind == 2 || kind == 3) {
        if (!ReadMesh(in, kind == 3, parent, active, model, std::move(name))) return false;
    } else {
        in.ok = false;
        return false;
    }
    for (u32 c = 0; c < children; ++c)
        if (!ReadNode(in, world, active, model, depth + 1)) return false;
    return in.ok;
}

bool Ends(const std::string& text, const char* with) {
    const size_t n = std::strlen(with);
    return text.size() >= n && text.compare(text.size() - n, n, with) == 0;
}

} // namespace

size_t Model::VertexCount() const {
    size_t n = 0;
    for (const Mesh& m : meshes) n += m.positions.size();
    return n;
}

size_t Model::TriangleCount() const {
    size_t n = 0;
    for (const Mesh& m : meshes) n += m.indices.size() / 3;
    return n;
}

bool Parse(const u8* data, size_t size, Model& out, std::wstring& error) {
    const std::wstring path = out.path;
    out = Model{};
    out.path = path;
    Reader in{ data, size };

    char magic[6] = {};
    in.Take(magic, 6);
    if (!in.ok || std::memcmp(magic, "sc6969", 6) != 0) {
        error = L"This is not an Assetto Corsa .kn5 file, or it is encrypted.";
        return false;
    }
    out.version = in.Get<u32>();
    if (out.version > 5) in.Get<u32>();
    if (!in.ok || out.version < 1 || out.version > 16) {
        error = L"This .kn5 is of a version the editor does not know.";
        return false;
    }

    const u32 textures = in.Count(4);
    for (u32 t = 0; t < textures && in.ok; ++t) {
        in.Get<i32>();                                  // whether it is in use
        Texture texture;
        texture.name = in.Text();
        const u32 bytes = in.Count(1);
        if (!in.ok) break;
        texture.bytes.assign(data + in.at, data + in.at + bytes);
        in.Skip(bytes);
        out.textures.push_back(std::move(texture));
    }
    if (!in.ok) { error = L"The .kn5 ends in the middle of its textures: the file is damaged or protected."; return false; }

    const u32 materials = in.Count(8);
    for (u32 m = 0; m < materials && in.ok; ++m) {
        Material material;
        material.name = in.Text();
        material.shader = in.Text();
        material.alphaBlend = in.Get<u8>() == 1;
        material.alphaTest = in.Get<u8>() != 0;
        if (out.version > 4) in.Get<u32>();             // depth mode
        const u32 properties = in.Count(4 + 4 + 36);
        for (u32 p = 0; p < properties && in.ok; ++p) {
            const std::string name = in.Text();
            const float value = in.Get<float>();
            in.Skip(36);                                // its 2, 3 and 4 float forms
            if (name == "ksDiffuse" && std::isfinite(value)) material.diffuse = value;
        }
        std::string diffuse, any;
        const u32 samplers = in.Count(4 + 4 + 4);
        for (u32 s = 0; s < samplers && in.ok; ++s) {
            const std::string slot = in.Text();
            in.Get<u32>();
            const std::string texture = in.Text();
            if (slot == "txDiffuse") diffuse = texture;
            const std::string upper = Upper(slot);
            if (any.empty() && upper.find("NORMAL") == std::string::npos && upper.find("MAPS") == std::string::npos &&
                upper.find("DETAIL") == std::string::npos && upper.find("MASK") == std::string::npos)
                any = texture;
        }
        const std::string& wanted = diffuse.empty() ? any : diffuse;
        for (size_t t = 0; t < out.textures.size() && !wanted.empty(); ++t)
            if (out.textures[t].name == wanted) { material.texture = (int)t; break; }
        // Foliage and fences cut their shape out of the texture whatever the
        // two flags say: their shaders do it.
        if (material.shader == "ksTree" || material.shader == "ksGrass" || Ends(material.shader, "_AT") ||
            material.shader.find("_AT_") != std::string::npos)
            material.alphaTest = true;
        out.materials.push_back(std::move(material));
    }
    if (!in.ok) { error = L"The .kn5 ends in the middle of its materials: the file is damaged or protected."; return false; }

    if (!ReadNode(in, Mat4::Identity(), true, out, 0)) {
        error = L"The .kn5 ends in the middle of its meshes: the file is damaged or protected.";
        return false;
    }
    if (out.meshes.empty()) { error = L"The .kn5 holds no meshes."; return false; }
    return true;
}

bool Read(const std::wstring& path, Model& out, std::wstring& error) {
    HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) { error = L"The file could not be opened."; return false; }
    LARGE_INTEGER size{};
    ::GetFileSizeEx(file, &size);
    HANDLE mapping = size.QuadPart > 0 ? ::CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr) : nullptr;
    const void* view = mapping ? ::MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0) : nullptr;
    bool ok = false;
    if (view) {
        out.path = path;
        ok = Parse((const u8*)view, (size_t)size.QuadPart, out, error);
        ::UnmapViewOfFile(view);
    } else {
        error = L"The file could not be read.";
    }
    if (mapping) ::CloseHandle(mapping);
    ::CloseHandle(file);
    if (ok)
        LOG_INFO("kn5: %S: version %u, %zu textures, %zu materials, %zu meshes, %zu vertices, %zu triangles",
                 path.c_str(), out.version, out.textures.size(), out.materials.size(), out.meshes.size(),
                 out.VertexCount(), out.TriangleCount());
    return ok;
}

} // namespace kn5
