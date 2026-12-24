// FRS World Loader -- travel gates: drive from one place of the map to another with no menu and no
// loading screen.
//
// The FRS World Editor writes gates to <game>\models\gates-<REGION>.txt (see
// the editor's nfs/Gates.h), one block per gate:
//
//   show on                (only when they are to be seen in the game)
//   gate <id>
//   a <x> <y> <z> <heading degrees> <width> <what is written over it>
//   b <x> <y> <z> <heading degrees> <width> <what is written over it>
//   through                a road joins the ends (a tunnel): the other end is only loaded ahead
//   to <REGION>            (only when b lies in another area, a world of its own)
//   end
//
// A car that drives through one end comes out of the other along that end's
// heading, as fast as it went in. What makes it seamless is the game's own
// streamer: it follows two places at once (the second is the other player's
// in split screen, unused otherwise), and what lies around either is in
// memory. Near a gate the second place is the other end, so the ground, the
// walls and the scenery there are loaded before the car arrives. When a car
// is faster than the disc, the game waits for the rest where the car comes
// out, without a loading screen.
//
// An end in another area is another world: the game has to load it, with its
// loading screen, but nothing has to be picked in a menu.
//
// Written against SPEED2.EXE v1.2; every call is checked before it is taken.

#include "Loader.h"

#include <d3d9.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace frs {

namespace {

// ---- the game (SPEED2.EXE v1.2)

constexpr uintptr_t kPlayer = 0x8900AC;           // +4 the player's car
constexpr uintptr_t kWorld = 0x890080;            // +0x14 cars that race
constexpr uintptr_t kRaceType = 0x89E7B0;         // 0 = free roam
constexpr uintptr_t kRaceTrack = 0x89E7A0;        // the track asked for
constexpr uintptr_t kTrackInfo = 0x883DAC;        // the loaded track; +0x40 its region, +0x8A its number
constexpr uintptr_t kStreamer = 0x88EB00;
constexpr uintptr_t kDevice = 0x870974;
constexpr uintptr_t kView = 0x8734A0, kProjection = 0x8734E0;
constexpr uintptr_t kWorldDrawn = 0x5CB3F8;       // call 0x5CF420: smoke and sparks, last in the world

struct Vec { float x, y, z; };

uintptr_t Car() {
    const uintptr_t player = Peek<uintptr_t>(kPlayer);
    const uintptr_t car = player ? Peek<uintptr_t>(player + 4) : 0;
    return car && !::IsBadReadPtr((void*)car, 0xA00) ? car : 0;
}

// The game's own reset of a car: where, how fast (along the heading), which
// way (65536 = a full turn, counter-clockwise from +X), and whether other cars pass through it for a moment.
void PlaceCar(uintptr_t car, const Vec& at, float headingDegrees, float speed) {
    alignas(16) float place[4] = { at.x, at.y, at.z, 1.0f };
    float turn = std::fmod(headingDegrees, 360.0f);
    if (turn < 0) turn += 360.0f;
    const int angle = (int)(turn * 65536.0f / 360.0f) & 0xFFFF;
    ((void(__thiscall*)(uintptr_t, const float*, float, int, int))0x5FBD60)(car, place, speed, angle, 0);
}

struct Position { int car; float x, y, vx, vy; unsigned char set, pad; short zone, last; };   // stride 0x5C
Position* Second() { return (Position*)(kStreamer + 0xB0 + 0x5C); }

// Each frame the game forgets both places and sets those of its views again
// (0x44EFE0). The other end is put in between: a place set at any other time
// is gone before the streamer looks.
constexpr uintptr_t kForgetCall = 0x44F124, kForget = 0x5D6080;     // thiscall (streamer)
struct { bool on = false; float x = 0, y = 0; bool tunnel = false; float cityX = 0, cityY = 0; } g_other;
// In a tunnel there are two ends, one for each side of the border between the
// city's zones (numbered below 2700) and those of what was brought in. Which
// one is wanted follows from the zone the first place is found in, in the very
// same look: a frame later what the car just left would be thrown out already.
constexpr uintptr_t kZoneCall = 0x5E5328, kFindZone = 0x5E4F20;     // thiscall (streamer, place), the zone in ax
int __fastcall ZoneOfPlace(uintptr_t streamer, int, Position* place) {
    const auto find = (int(__thiscall*)(uintptr_t, Position*))kFindZone;
    static bool brought = false;
    if (place == Second() && g_other.on && g_other.tunnel) {
        place->x = brought ? g_other.cityX : g_other.x;
        place->y = brought ? g_other.cityY : g_other.y;
    }
    const int zone = find(streamer, place);
    if (place != Second()) brought = (short)zone >= 2700;
    return zone;
}
void __fastcall ForgetPlaces(uintptr_t streamer, int) {
    ((void(__thiscall*)(uintptr_t))kForget)(streamer);
    if (!g_other.on) return;
    Position* p = Second();
    p->car = -1;
    p->x = g_other.x; p->y = g_other.y; p->vx = p->vy = 0;
    p->set = 1;
}

bool AllLoaded() {
    return Second()->zone > 0 && Peek<int>(kStreamer + 0x168) == 0 &&
           Peek<int>(kStreamer + 0x24) + Peek<int>(kStreamer + 0x28) == Peek<int>(kStreamer + 0x298);
}


// ---- the gates

struct End { Vec at{}; float heading = 0, width = 8; std::wstring label; bool has = false; };
struct Gate { int id = 0; End a, b; std::string to; bool through = false; };

std::vector<Gate> g_gates;
std::string g_region;
int g_track = 0;          // the region's own track: its area's, or the city's
bool g_installed = false;
bool g_show = false;      // "show on": drawn in the game; else only the editor shows them

std::string RegionNow() {
    const uintptr_t info = Peek<uintptr_t>(kTrackInfo);
    char name[9] = {};
    if (info && !::IsBadReadPtr((void*)info, 0x128)) std::memcpy(name, (void*)(info + 0x40), 8);
    return name;
}

std::wstring Wide(const std::string& t) {
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, t.c_str(), (int)t.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, t.c_str(), (int)t.size(), w.data(), n);
    while (!w.empty() && (w.back() == L'\r' || w.back() == L' ')) w.pop_back();
    return w;
}

int TrackOf(const std::string& region) {
    // The editor's areas carry their track number; the city is entered on its free roam track.
    const Inside inside;
    std::ifstream in((GameFolder() + L"\\models\\regions\\" + Wide(region) + L".frsregion").c_str());
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream words(line);
        std::string key;
        int n = 0;
        if (words >> key && key == "track" && words >> n) return n;
    }
    return region == "L4RA" ? 4000 : 0;
}

std::vector<Gate> ReadGates(const std::string& region) {
    std::vector<Gate> list;
    const Inside inside;
    std::ifstream in((GameFolder() + L"\\models\\gates-" + Wide(region) + L".txt").c_str());
    std::string line;
    Gate gate;
    bool open = false;
    g_show = false;
    while (std::getline(in, line)) {
        std::istringstream words(line);
        std::string key;
        if (!(words >> key)) continue;
        if (key == "show") { std::string on; g_show = (words >> on) && on == "on"; }
        else if (key == "gate") { gate = Gate(); words >> gate.id; open = true; }
        else if (!open) continue;
        else if (key == "a" || key == "b") {
            End e;
            if (words >> e.at.x >> e.at.y >> e.at.z >> e.heading >> e.width) {
                std::string label;
                std::getline(words >> std::ws, label);
                e.label = Wide(label);
                e.width = std::min(40.0f, std::max(3.0f, e.width));
                e.has = true;
                (key == "a" ? gate.a : gate.b) = e;
            }
        } else if (key == "to") words >> gate.to;
        else if (key == "through") gate.through = true;
        else if (key == "end") {
            if (gate.a.has && gate.b.has && (gate.to.empty() || TrackOf(gate.to))) list.push_back(gate);
            open = false;
        }
    }
    return list;
}

// One end the car can drive into here, and where it leads.
struct Way { const End* in; const End* out; const Gate* gate; };
std::vector<Way> Ways() {
    std::vector<Way> ways;
    for (const Gate& g : g_gates) {
        ways.push_back({ &g.a, &g.b, &g });
        if (g.to.empty()) ways.push_back({ &g.b, &g.a, &g });
    }
    return ways;
}

constexpr float kPi = 3.14159265358979f;
constexpr float kPreload = 320.0f;     // how near a gate its other end is loaded
constexpr float kOut = 9.0f;           // how far past the other end the car comes out

Vec Ahead(const End& e, float by) {
    const float a = e.heading * kPi / 180.0f;
    return { e.at.x + std::cos(a) * by, e.at.y + std::sin(a) * by, e.at.z };
}
float Flat(const Vec& p, const Vec& q) { return std::hypot(p.x - q.x, p.y - q.y); }

// Whether the way from p to q goes through the opening of `e`.
bool Crosses(const End& e, const Vec& p, const Vec& q) {
    const float a = e.heading * kPi / 180.0f, c = std::cos(a), s = std::sin(a);
    const float d0 = (p.x - e.at.x) * c + (p.y - e.at.y) * s, d1 = (q.x - e.at.x) * c + (q.y - e.at.y) * s;
    // Only against its heading: a lap that starts at a gate runs through it from behind, and stays on its track.
    if (!(d0 > 0 && d1 <= 0) || Flat(p, q) > 60.0f) return false;     // farther in one step: put there, not driven
    const float t = d0 / (d0 - d1);
    const float x = p.x + (q.x - p.x) * t - e.at.x, y = p.y + (q.y - p.y) * t - e.at.y, z = p.z + (q.z - p.z) * t - e.at.z;
    return std::fabs(-x * s + y * c) <= e.width * 0.5f + 0.4f && z > -3.0f && z < 6.0f;
}

bool g_wasDriving = false;
Vec g_last{};
bool g_haveLast = false;
const Gate* g_loadingFor = nullptr;
DWORD g_quietUntil = 0;

// An end in another area: picked up when that area is up.
struct { bool on = false; std::string region; Vec at{}; float heading = 0, speed = 0; DWORD since = 0; int track = 0; } g_arrive;

void LeaveFor(const Gate& gate, float speed) {
    const int track = TrackOf(gate.to);
    if (!track) { Log("gates: gate %d: no area %s to go to", gate.id, gate.to.c_str()); return; }
    g_arrive.on = true;
    g_arrive.region = gate.to;
    g_arrive.at = Ahead(gate.b, kOut);
    g_arrive.at.z += 0.3f;
    g_arrive.heading = gate.b.heading;
    g_arrive.speed = std::min(speed, 30.0f);
    g_arrive.since = 0;
    Log("gates: gate %d: to %s (track %d)", gate.id, gate.to.c_str(), track);
    // As the game leaves for the next race of a tournament: the track, the race over, the world again.
    *(int*)0x89E7A0 = track;
    ((void(__thiscall*)(void*, int))0x603630)(*(void**)0x8900D8, 0);
    ((void(__thiscall*)(void*))0x5819F0)((void*)0x865480);
}

void Pass(uintptr_t car, const Way& way, float speed) {
    if (!way.gate->to.empty()) { LeaveFor(*way.gate, speed); return; }
    Vec out = Ahead(*way.out, kOut);
    out.z += 0.3f;
    const bool ready = AllLoaded();
    const DWORD t0 = ::GetTickCount();
    PlaceCar(car, out, way.out->heading, speed);
    if (!ready) {
        // Loaded where the car is now, then put down again: the ground was not there the first time.
        ((void(__thiscall*)(uintptr_t))0x5E9650)(kStreamer);
        PlaceCar(car, out, way.out->heading, speed);
    }
    Log("gates: gate %d: to (%.1f, %.1f, %.1f) heading %.0f at %.1f m/s, %s, %lu ms", way.gate->id, out.x, out.y, out.z,
        way.out->heading, speed, ready ? "already loaded" : "loaded on arrival", ::GetTickCount() - t0);
    g_quietUntil = ::GetTickCount() + 700;
    g_haveLast = false;
}

// A race keeps to its course -- also one driven alone, unless it is the free
// run an area of the editor's is entered by, on that area's own track.
bool Racing() {
    const uintptr_t world = Peek<uintptr_t>(kWorld);
    if (world && Peek<int>(world + 0x14) > 1) return true;
    return Peek<int>(kRaceType) != 0 && Peek<int>(kRaceTrack) != g_track;
}

} // namespace

void GatesFrame() {
    if (!g_installed) return;
    const bool driving = InGameplay();
    if (!driving) {
        if (g_wasDriving) { g_loadingFor = nullptr; g_other.on = false; }
        g_wasDriving = false;
        g_haveLast = false;
        g_gates.clear();
        g_arrive.since = 0;
        return;
    }
    if (!g_wasDriving) {
        g_wasDriving = true;
        g_region = RegionNow();
        g_gates = ReadGates(g_region);
        g_track = TrackOf(g_region);
        Log("gates: %s: %zu gates", g_region.c_str(), g_gates.size());
        if (g_arrive.on && g_arrive.region != g_region) g_arrive.on = false;
    }
    const uintptr_t car = Car();
    if (!car) return;
    const DWORD now = ::GetTickCount();
    if (g_arrive.on) {
        if (!g_arrive.since) g_arrive.since = now | 1;
        if (now - g_arrive.since < 1200) return;        // the start has to be over: the game stands still otherwise
        g_arrive.on = false;
        const Vec here{ Peek<float>(car + 0x60), Peek<float>(car + 0x64), Peek<float>(car + 0x68) };
        if (Flat(here, g_arrive.at) > 25.0f) {           // an area is entered where it starts, mostly
            PlaceCar(car, g_arrive.at, g_arrive.heading, 0);
            ((void(__thiscall*)(uintptr_t))0x5E9650)(kStreamer);
            PlaceCar(car, g_arrive.at, g_arrive.heading, 0);
        }
        Log("gates: arrived in %s at (%.1f, %.1f, %.1f)", g_region.c_str(), g_arrive.at.x, g_arrive.at.y, g_arrive.at.z);
        g_quietUntil = now + 1500;
        g_haveLast = false;
        return;
    }
    if (g_gates.empty() || Peek<int>(0x89E7C0) == 2) return;                // split screen uses both places itself
    const Vec at{ Peek<float>(car + 0x60), Peek<float>(car + 0x64), Peek<float>(car + 0x68) };
    const Vec v{ Peek<float>(car + 0x70), Peek<float>(car + 0x74), Peek<float>(car + 0x78) };
    const float speed = std::sqrt(v.x * v.x + v.y * v.y);

    if (Racing()) {
        g_other.on = false;
        g_loadingFor = nullptr;
        g_haveLast = false;
        return;
    }

    const std::vector<Way> ways = Ways();
    const Way* nearest = nullptr;
    float best = kPreload;
    constexpr float kTunnel = 450.0f;      // a tunnel is long: from its middle both ends are far
    for (const Way& w : ways) {
        const float d = Flat(w.in->at, at) - (w.gate->through ? kTunnel - kPreload : 0.0f);
        if (d < best && w.gate->to.empty()) { best = d; nearest = &w; }
    }
    if (nearest) {
        const Gate& g = *nearest->gate;
        const Vec out = g.through ? g.b.at : Ahead(*nearest->out, kOut);
        g_other = { true, out.x, out.y, g.through, g.a.at.x, g.a.at.y };
        if (g_loadingFor != nearest->gate) { g_loadingFor = nearest->gate; Log("gates: gate %d is near: loading its other end", nearest->gate->id); }
    } else if (g_loadingFor) {
        g_other.on = false;
        *(unsigned char*)(kStreamer + 0x288) = 1;   // look again at what is needed
        g_loadingFor = nullptr;
    }
    if (g_haveLast && (int)(now - g_quietUntil) >= 0)
        for (const Way& w : ways)
            if (!w.gate->through && Crosses(*w.in, g_last, at)) { Pass(car, w, speed); return; }
    g_last = at;
    g_haveLast = true;
}

namespace {

// ---- drawn into the world: two pillars, a beam between them, a curtain of light, the name

struct Vertex { float x, y, z; D3DCOLOR c; float u, v; };
constexpr DWORD kFormat = D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1;

struct Label { std::wstring text; IDirect3DTexture9* texture = nullptr; int w = 0, h = 0; };
std::vector<Label> g_labels;
IDirect3DDevice9* g_labelsOf = nullptr;
IDirect3DTexture9* g_glow = nullptr;

IDirect3DTexture9* GlowTexture(IDirect3DDevice9* d) {
    IDirect3DTexture9* t = nullptr;
    if (FAILED(d->CreateTexture(64, 64, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &t, nullptr))) return nullptr;
    D3DLOCKED_RECT r;
    if (FAILED(t->LockRect(0, &r, nullptr, 0))) { t->Release(); return nullptr; }
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) {
            const float u = std::fabs((x + 0.5f) / 32 - 1);   // bright along the middle, soft to both sides
            const float g = std::pow(std::max(0.0f, 1 - u), 2.4f) * 0.75f + std::exp(-u * u * 90) * 0.6f;
            const int k = (int)(std::min(1.0f, g) * 255);
            ((DWORD*)((BYTE*)r.pBits + y * r.Pitch))[x] = D3DCOLOR_ARGB(255, k, k, k);
        }
    t->UnlockRect(0);
    return t;
}

const Label* LabelFor(IDirect3DDevice9* d, const std::wstring& text) {
    for (const Label& l : g_labels) if (l.text == text) return &l;
    Label l;
    l.text = text;
    HDC dc = ::CreateCompatibleDC(nullptr);
    LOGFONTW f = {};
    f.lfHeight = -72; f.lfWeight = 700; f.lfItalic = 1; f.lfCharSet = DEFAULT_CHARSET; f.lfQuality = ANTIALIASED_QUALITY;
    lstrcpyW(f.lfFaceName, L"Arial");
    HFONT font = ::CreateFontIndirectW(&f);
    HGDIOBJ oldFont = ::SelectObject(dc, font);
    SIZE size = {};
    ::GetTextExtentPoint32W(dc, text.c_str(), (int)text.size(), &size);
    l.w = std::min(2048L, size.cx + 32); l.h = std::min(256L, size.cy + 12);
    BITMAPINFO b = {};
    b.bmiHeader = { sizeof(BITMAPINFOHEADER), l.w, -l.h, 1, 32, BI_RGB, 0, 0, 0, 0, 0 };
    void* bits = nullptr;
    HBITMAP bitmap = ::CreateDIBSection(dc, &b, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bitmap) {
        HGDIOBJ oldBitmap = ::SelectObject(dc, bitmap);
        ::SetBkMode(dc, TRANSPARENT);
        ::SetTextColor(dc, 0xFFFFFF);
        ::TextOutW(dc, 12, 6, text.c_str(), (int)text.size());
        ::GdiFlush();
        if (SUCCEEDED(d->CreateTexture(l.w, l.h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &l.texture, nullptr))) {
            D3DLOCKED_RECT r;
            if (SUCCEEDED(l.texture->LockRect(0, &r, nullptr, 0))) {
                for (int y = 0; y < l.h; ++y) {
                    const DWORD* from = (const DWORD*)bits + y * l.w;
                    DWORD* to = (DWORD*)((BYTE*)r.pBits + y * r.Pitch);
                    for (int x = 0; x < l.w; ++x) { const DWORD k = from[x] & 0xFF; to[x] = k << 24 | 0xFFFFFF; }
                }
                l.texture->UnlockRect(0);
            }
        }
        ::SelectObject(dc, oldBitmap);
        ::DeleteObject(bitmap);
    }
    ::SelectObject(dc, oldFont);
    ::DeleteObject(font);
    ::DeleteDC(dc);
    g_labels.push_back(l);
    return &g_labels.back();
}

D3DCOLOR Shade(float r, float g, float b, float by) {
    const auto k = [&](float v) { return (int)std::min(255.0f, std::max(0.0f, v * by * 255)); };
    return D3DCOLOR_ARGB(255, k(r), k(g), k(b));
}

void Quad(std::vector<Vertex>& out, const Vertex& a, const Vertex& b, const Vertex& c, const Vertex& d) {
    for (const Vertex& v : { a, b, c, a, c, d }) out.push_back(v);
}

void DrawGates() {
    if (!g_show || !InGameplay() || g_gates.empty()) return;
    auto* d = Peek<IDirect3DDevice9*>(kDevice);
    if (!d) return;
    const float* m = (const float*)kView;
    const Vec eye{ -(m[12] * m[0] + m[13] * m[1] + m[14] * m[2]), -(m[12] * m[4] + m[13] * m[5] + m[14] * m[6]),
                   -(m[12] * m[8] + m[13] * m[9] + m[14] * m[10]) };
    if (!(std::fabs(eye.x) < 1e6f && std::fabs(eye.y) < 1e6f)) return;
    if (g_labelsOf != d) { g_labels.clear(); g_glow = nullptr; g_labelsOf = d; }   // a new device: the old one's went with it

    struct Seen { const End* e; float distance; };
    std::vector<Seen> seen;
    for (const Way& w : Ways()) {
        const float distance = Flat(w.in->at, eye);
        if (distance < 420.0f && !w.gate->through) seen.push_back({ w.in, distance });
    }
    if (seen.empty()) return;
    std::sort(seen.begin(), seen.end(), [](const Seen& p, const Seen& q) { return p.distance > q.distance; });
    if (!g_glow) g_glow = GlowTexture(d);

    IDirect3DStateBlock9* block = nullptr;
    if (FAILED(d->CreateStateBlock(D3DSBT_ALL, &block))) return;
    D3DMATRIX world = {}, view, projection;
    world._11 = world._22 = world._33 = world._44 = 1;
    std::memcpy(&view, m, sizeof view);
    view._41 = view._42 = view._43 = 0;                  // everything is given from the eye: near the map's edge floats are coarse
    std::memcpy(&projection, (const void*)kProjection, sizeof projection);
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    d->SetFVF(kFormat);
    d->SetTransform(D3DTS_WORLD, &world);
    d->SetTransform(D3DTS_VIEW, &view);
    d->SetTransform(D3DTS_PROJECTION, &projection);
    const DWORD states[][2] = { { D3DRS_ZENABLE, 1 }, { D3DRS_ZWRITEENABLE, 0 }, { D3DRS_ZFUNC, D3DCMP_LESSEQUAL }, { D3DRS_LIGHTING, 0 },
        { D3DRS_CULLMODE, D3DCULL_NONE }, { D3DRS_ALPHATESTENABLE, 0 }, { D3DRS_ALPHABLENDENABLE, 1 }, { D3DRS_BLENDOP, D3DBLENDOP_ADD },
        { D3DRS_SRCBLEND, D3DBLEND_ONE }, { D3DRS_DESTBLEND, D3DBLEND_ONE }, { D3DRS_FOGENABLE, 0 }, { D3DRS_STENCILENABLE, 0 },
        { D3DRS_COLORWRITEENABLE, 7 }, { D3DRS_SRGBWRITEENABLE, 0 }, { D3DRS_DEPTHBIAS, 0 }, { D3DRS_SLOPESCALEDEPTHBIAS, 0 }, { D3DRS_CLIPPING, 1 } };
    for (const auto& s : states) d->SetRenderState((D3DRENDERSTATETYPE)s[0], s[1]);
    const auto stage = [&](DWORD alpha) {
        d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
        d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        d->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
        d->SetTextureStageState(0, D3DTSS_ALPHAOP, alpha);
        d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
        d->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
        d->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
        d->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
        d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        d->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    };
    stage(D3DTOP_MODULATE);
    for (const auto& s : { std::pair<D3DSAMPLERSTATETYPE, DWORD>{ D3DSAMP_MINFILTER, D3DTEXF_LINEAR }, { D3DSAMP_MAGFILTER, D3DTEXF_LINEAR },
                           { D3DSAMP_MIPFILTER, D3DTEXF_NONE }, { D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP }, { D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP }, { D3DSAMP_SRGBTEXTURE, 0 } })
        d->SetSamplerState(0, s.first, s.second);

    const float time = (::GetTickCount() % 600000) / 1000.0f;
    for (const Seen& it : seen) {
        const End& e = *it.e;
        const float a = e.heading * kPi / 180.0f, half = e.width * 0.5f, height = 4.2f;
        const Vec side{ -std::sin(a), std::cos(a), 0 };
        const bool front = (eye.x - e.at.x) * std::cos(a) + (eye.y - e.at.y) * std::sin(a) > 0;   // the side one drives into
        const float fade = std::min(1.0f, (420.0f - it.distance) / 120.0f) * (front ? 1.0f : 0.35f), pulse = 0.85f + 0.15f * std::sin(time * 2.6f);
        const Vec o{ e.at.x - eye.x, e.at.y - eye.y, e.at.z - eye.z };
        const auto point = [&](float along, float up) { return Vec{ o.x + side.x * along, o.y + side.y * along, o.z + up }; };
        std::vector<Vertex> v;
        const D3DCOLOR line = Shade(0.30f, 0.69f, 0.90f, fade * pulse);
        // A strip of light from p to q, always turned to the eye.
        const auto beam = [&](const Vec& p, const Vec& q, float width, D3DCOLOR c0, D3DCOLOR c1) {
            const Vec along{ q.x - p.x, q.y - p.y, q.z - p.z };
            Vec w{ along.y * p.z - along.z * p.y, along.z * p.x - along.x * p.z, along.x * p.y - along.y * p.x };
            const float n = std::sqrt(w.x * w.x + w.y * w.y + w.z * w.z);
            if (n < 1e-4f) return;
            w = { w.x / n * width, w.y / n * width, w.z / n * width };
            Quad(v, { p.x - w.x, p.y - w.y, p.z - w.z, c0, 0, 0.5f }, { p.x + w.x, p.y + w.y, p.z + w.z, c0, 1, 0.5f },
                 { q.x + w.x, q.y + w.y, q.z + w.z, c1, 1, 0.5f }, { q.x - w.x, q.y - w.y, q.z - w.z, c1, 0, 0.5f });
        };
        beam(point(-half, -0.2f), point(-half, height), 0.28f, line, line);
        beam(point(half, -0.2f), point(half, height), 0.28f, line, line);
        beam(point(-half, height), point(half, height), 0.28f, line, line);
        beam(point(-half, 0.05f), point(half, 0.05f), 0.20f, line, line);
        // Lines of light running up between them.
        for (int k = 0; k < 7; ++k) {
            const float up = std::fmod(time * 0.55f + k / 7.0f, 1.0f), s = std::sin(up * kPi);
            const D3DCOLOR c = Shade(0.21f, 0.59f, 0.86f, fade * 0.38f * s);
            beam(point(-half, up * height), point(half, up * height), 0.34f, c, c);
        }
        d->SetTexture(0, g_glow);
        d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, (UINT)v.size() / 3, v.data(), sizeof(Vertex));
        // The curtain, faint, with no texture of its own: the middle of the glow.
        v.clear();
        const D3DCOLOR low = Shade(0.10f, 0.33f, 0.55f, fade * 0.55f), top = Shade(0.02f, 0.08f, 0.16f, fade * 0.5f);
        const Vec p0 = point(-half, 0), p1 = point(half, 0), p2 = point(half, height), p3 = point(-half, height);
        Quad(v, { p0.x, p0.y, p0.z, low, 0.5f, 0.5f }, { p1.x, p1.y, p1.z, low, 0.5f, 0.5f }, { p2.x, p2.y, p2.z, top, 0.5f, 0.5f }, { p3.x, p3.y, p3.z, top, 0.5f, 0.5f });
        d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, v.data(), sizeof(Vertex));
        // Where it leads, over it, facing the eye; it grows with the distance so that it can be read.
        if (e.label.empty() || !front) continue;
        const Label* l = LabelFor(d, e.label);
        if (!l || !l->texture) continue;
        const float tall = 0.95f * std::max(1.0f, it.distance / 45.0f), wide = tall * l->w / l->h;
        const float lift = projection._22 < 0 ? -1.0f : 1.0f;    // the game's view has y downward
        const Vec right{ m[0], m[4], m[8] }, upward{ m[1] * lift, m[5] * lift, m[9] * lift };
        const Vec c{ o.x, o.y, o.z + height + 0.5f + tall * 0.5f };
        const D3DCOLOR white = D3DCOLOR_ARGB((int)(fade * 255), 214, 238, 255);
        const auto corner = [&](float r, float u, float tu, float tv) {
            return Vertex{ c.x + right.x * r + upward.x * u, c.y + right.y * r + upward.y * u, c.z + right.z * r + upward.z * u, white, tu, tv };
        };
        v.clear();
        Quad(v, corner(-wide / 2, tall / 2, 0, 0), corner(wide / 2, tall / 2, 1, 0), corner(wide / 2, -tall / 2, 1, 1), corner(-wide / 2, -tall / 2, 0, 1));
        d->SetTexture(0, l->texture);
        d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, v.data(), sizeof(Vertex));
        d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
        d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
    }
    block->Apply();
    block->Release();
}

constexpr uintptr_t kDrawnBefore = 0x5CF420;

void (__cdecl* g_previousDrawn)() = nullptr;
void __cdecl OnWorldDrawn() {
    if (g_previousDrawn) g_previousDrawn();
    DrawGates();
}

bool RightCode() {
    static const unsigned char place[] = { 0x8B, 0x44, 0x24, 0x0C, 0x8B, 0x54, 0x24, 0x04 };          // 0x5FBD60
    static const unsigned char load[] = { 0x51, 0x83, 0xC8, 0xFF, 0x56, 0x8B, 0xF1, 0xC6, 0x86 };    // 0x5E9650
    return !::IsBadReadPtr((void*)0x5FBD60, 8) && !std::memcmp((void*)0x5FBD60, place, sizeof place) &&
           !::IsBadReadPtr((void*)0x5E9650, 9) && !std::memcmp((void*)0x5E9650, load, sizeof load);
}

} // namespace

void InstallGates() {
    if (!Setting(L"Gates", L"Enabled", 1)) { Log("gates: off ([Gates] Enabled=0)"); return; }
    if (!RightCode()) { Log("gates: the car reset or the section loading is not the expected code; gates stay off"); return; }
    // Both or neither: one without the other would load the wrong place.
    if (!CallGoesTo(kForgetCall, kForget) || !CallGoesTo(kZoneCall, kFindZone)) {
        Log("gates: the streamer's calls are not the expected code; gates stay off");
        return;
    }
    TakeCall(kForgetCall, kForget, (const void*)&ForgetPlaces, "gates");
    TakeCall(kZoneCall, kFindZone, (const void*)&ZoneOfPlace, "gates");
    g_installed = true;
    // The light of gates that are shown: only that is lost without it.
    if (CallGoesTo(kWorldDrawn, kDrawnBefore)) {
        g_previousDrawn = (void(__cdecl*)())kDrawnBefore;
        TakeCall(kWorldDrawn, kDrawnBefore, (const void*)&OnWorldDrawn, "gates");
    } else Log("gates: 0x5CB3F8 is not the expected code; gates are not drawn");
    Log("gates: in");
}

} // namespace frs
