#include "ui/SpawnTools.h"

#include "core/Log.h"
#include "io/RegionCreate.h"
#include "nfs/FreeRoam.h"
#include "nfs/World.h"
#include "render/Camera.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {

constexpr wchar_t kKey[] = L"Software\\FRSWorldEditor", kUseValue[] = L"StartAtStartPoint";

std::wstring Fmt(const wchar_t* format, double a, double b, double c, double d) {
    wchar_t text[256];
    std::swprintf(text, 256, std::wstring(format).c_str(), a, b, c, d);
    return text;
}

} // namespace

void SpawnTools::OnCreate() {
    undo::Register(this);
    DWORD stored = 1, size = sizeof(stored);
    if (::RegGetValueW(HKEY_CURRENT_USER, kKey, kUseValue, RRF_RT_REG_DWORD, nullptr, &stored, &size) == ERROR_SUCCESS) use_ = stored != 0;
    if (host_.viewport) host_.viewport->AddToolFirst(this);
    if (!host_.menu) return;
    HMENU start = ::CreatePopupMenu();
    ::AppendMenuW(start, MF_STRING, kPlaceCommand, L"&Put the Start Point Down (click and drag on the road)\tCtrl+Shift+F");
    ::AppendMenuW(start, MF_STRING, kHereCommand, L"Start Point &Here (middle of the view)");
    ::AppendMenuW(start, MF_STRING, kGoCommand, L"&Go to the Start Point");
    ::AppendMenuW(start, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(start, MF_STRING, kUseCommand, L"&Launch Game and Fast Test Start There (off: where the view is)");
    ::AppendMenuW(start, MF_STRING, kClearCommand, L"&Remove the Start Point");
    // Before Help, the last menu on the bar.
    const int count = ::GetMenuItemCount(host_.menu);
    ::InsertMenuW(host_.menu, count > 0 ? (UINT)(count - 1) : 0, MF_BYPOSITION | MF_POPUP, (UINT_PTR)start, L"&Start");
    if (host_.window) ::DrawMenuBar(host_.window);
}

bool SpawnTools::OnCommand(int id) {
    switch (id) {
    case kPlaceCommand: StartPlacing(); return true;
    case kHereCommand: PlaceAtView(); return true;
    case kGoCommand: GoTo(); return true;
    case kClearCommand: Clear(); return true;
    case kUseCommand: {
        use_ = !use_;
        const DWORD value = use_ ? 1 : 0;
        ::RegSetKeyValueW(HKEY_CURRENT_USER, kKey, kUseValue, REG_DWORD, &value, sizeof(value));
        Status(!use_ ? L"Launch Game and Fast Test start where the view is."
               : has_ ? L"Launch Game and Fast Test start at the start point."
                      : L"Launch Game and Fast Test start at the start point once there is one; until then where the view is.");
        if (host_.menuChecks) host_.menuChecks();
        return true;
    }
    default: return false;
    }
}

void SpawnTools::UpdateMenuChecks(HMENU menu) {
    const bool open = host_.world && host_.world();
    ::EnableMenuItem(menu, kPlaceCommand, MF_BYCOMMAND | (open ? MF_ENABLED : MF_GRAYED));
    ::EnableMenuItem(menu, kHereCommand, MF_BYCOMMAND | (open ? MF_ENABLED : MF_GRAYED));
    ::EnableMenuItem(menu, kGoCommand, MF_BYCOMMAND | (has_ ? MF_ENABLED : MF_GRAYED));
    ::EnableMenuItem(menu, kClearCommand, MF_BYCOMMAND | (has_ ? MF_ENABLED : MF_GRAYED));
    ::CheckMenuItem(menu, kPlaceCommand, MF_BYCOMMAND | (placing_ ? MF_CHECKED : MF_UNCHECKED));
    ::CheckMenuItem(menu, kUseCommand, MF_BYCOMMAND | (use_ ? MF_CHECKED : MF_UNCHECKED));
}

void SpawnTools::OnRegionLoaded() {
    nfs::World* world = host_.world ? host_.world() : nullptr;
    region_ = world ? world->Region() : L"";
    has_ = !region_.empty() && nfs::ReadSpawn(Game(), region_, spawn_);
    placing_ = dragging_ = false;
    undo_.clear();
}

void SpawnTools::StartPlacing() {
    if (!host_.world || !host_.world()) { Status(L"Open an area first."); return; }
    if (host_.activateTool && !host_.activateTool()) return;
    placing_ = true;
    dragging_ = false;
    Status(L"Start point: click on the road where the car should stand, hold and drag the way it should face, let go. Esc stops.");
    if (host_.menuChecks) host_.menuChecks();
}

void SpawnTools::PlaceAtView() {
    if (!host_.world || !host_.world()) { Status(L"Open an area first."); return; }
    Vec3 at;
    if (!host_.viewCentre || !host_.viewCentre(at)) {
        Status(L"Point the middle of the view at the road first.");
        return;
    }
    const float yaw = host_.viewport->GetCamera().Yaw();
    Keep(at, std::fmod(yaw * 180.0f / kPi + 360.0f, 360.0f));
}

void SpawnTools::GoTo() {
    if (!has_ || !host_.viewport) return;
    Camera& camera = host_.viewport->GetCamera();
    const float a = spawn_.heading * kPi / 180.0f;
    const Vec3 back{ -std::cos(a), -std::sin(a), 0.0f };
    camera.SetPosition({ spawn_.x + back.x * 14.0f, spawn_.y + back.y * 14.0f, spawn_.z + 6.0f });
    camera.SetYawPitch(a, -0.3f);
    Status(L"At the start point.");
}

void SpawnTools::Clear() {
    if (region_.empty() || !has_) return;
    const nfs::SpawnPoint was = spawn_;
    if (!Store(false, {})) return;
    undo_.push_back({ undo::NextStamp(), true, was });
    Status(L"Start point removed: the car starts where the view is. Ctrl+Z puts it back.");
}

bool SpawnTools::Store(bool has, const nfs::SpawnPoint& spawn) {
    if (has && !nfs::WriteSpawn(Game(), region_, spawn)) {
        Status(L"The start point could not be written to the models folder.");
        return false;
    }
    if (!has) nfs::ClearSpawn(Game(), region_);
    has_ = has;
    if (has) spawn_ = spawn;
    // A region the editor made: its start grid in the game moves there now.
    nfs::CustomRegion custom;
    std::wstring message;
    if (nfs::FindCustomRegion(Game(), region_, custom) && !io::SyncRegionFiles(Game(), custom, message))
        LOG_WARN("start point: region files not written: %S", message.c_str());
    if (host_.menuChecks) host_.menuChecks();
    return true;
}

bool SpawnTools::UndoLatest() {
    if (undo_.empty() || region_.empty()) return false;
    const UndoStep step = undo_.back();
    if (!Store(step.had, step.was)) return false;
    undo_.pop_back();
    Status(step.had ? L"The start point is back where it was." : L"The start point was taken away again.");
    return true;
}

void SpawnTools::Keep(const Vec3& at, float headingDegrees) {
    nfs::World* world = host_.world ? host_.world() : nullptr;
    if (!world) return;
    // On the collision, which is what the car stands on.
    Vec3 point = at;
    float ground = 0.0f;
    if (nfs::GroundBelow(*world, point.x, point.y, point.z + 2.0f, ground)) point.z = ground;
    else {
        Status(L"There is no collision under that point: the car would fall. Pick a place on the road.");
        return;
    }
    const UndoStep before{ 0, has_, spawn_ };
    if (!Store(true, { point.x, point.y, point.z, std::fmod(headingDegrees + 360.0f, 360.0f) })) return;
    undo_.push_back({ undo::NextStamp(), before.had, before.was });
    LOG_INFO("start point of %S: (%.1f, %.1f, %.1f) heading %.1f", region_.c_str(), spawn_.x, spawn_.y, spawn_.z, spawn_.heading);
    Status(Fmt(use_ ? L"Start point set at (%.0f, %.0f, %.1f), facing %.0f degrees. Fast Test and Launch Game start here."
                    : L"Start point set at (%.0f, %.0f, %.1f), facing %.0f degrees. Tick Start > Launch Game and Fast Test Start There to use it.",
               spawn_.x, spawn_.y, spawn_.z, spawn_.heading));
}

// ---------------------------------------------------------------------------
// The mouse
// ---------------------------------------------------------------------------

bool SpawnTools::MouseDown(int x, int y, WPARAM) {
    if (!placing_) return false;
    Vec3 at;
    if (!host_.groundAt || !host_.groundAt(x, y, at)) {
        Status(L"No ground there: click on the road.");
        return true;
    }
    dragging_ = true;
    dragFrom_ = dragTo_ = at;
    return true;
}

void SpawnTools::MouseMove(int x, int y) {
    if (!placing_) { hover_ = false; return; }
    Vec3 at;
    hover_ = host_.groundAt && host_.groundAt(x, y, at);
    if (hover_) hoverAt_ = at;
    if (dragging_ && hover_) dragTo_ = at;
}

bool SpawnTools::MouseUp(int x, int y, WPARAM) {
    if (!placing_ || !dragging_) return false;
    MouseMove(x, y);
    dragging_ = false;
    const float dx = dragTo_.x - dragFrom_.x, dy = dragTo_.y - dragFrom_.y;
    // A click without a drag faces the way the camera looks.
    const float heading = dx * dx + dy * dy > 1.0f ? std::atan2(dy, dx) * 180.0f / kPi
                                                   : host_.viewport->GetCamera().Yaw() * 180.0f / kPi;
    Keep(dragFrom_, heading);
    placing_ = false;
    if (host_.menuChecks) host_.menuChecks();
    return true;
}

bool SpawnTools::KeyDown(WPARAM key, bool repeat) {
    if (!repeat && key == 'F' && ::GetKeyState(VK_CONTROL) < 0 && ::GetKeyState(VK_SHIFT) < 0) {
        StartPlacing();
        return true;
    }
    if (placing_ && key == VK_ESCAPE) {
        placing_ = dragging_ = false;
        Status(L"Start point: left as it was.");
        if (host_.menuChecks) host_.menuChecks();
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

bool SpawnTools::Project(const Vec3& point, float& sx, float& sy) const {
    if (!host_.viewport) return false;
    const Camera& camera = host_.viewport->GetCamera();
    RECT client{};
    ::GetClientRect(host_.viewport->Handle(), &client);
    const float width = (float)std::max<LONG>(1, client.right), height = (float)std::max<LONG>(1, client.bottom);
    const Vec3 d = point - camera.Position();
    const float z = Dot(d, camera.Forward());
    if (z < 0.5f) return false;
    const float t = std::tan(camera.FieldOfView() * 0.5f);
    const float nx = Dot(d, camera.Right()) / (z * t * (width / height));
    const float ny = Dot(d, camera.Up()) / (z * t);
    sx = (nx + 1.0f) * 0.5f * width;
    sy = (1.0f - ny) * 0.5f * height;
    return std::fabs(nx) < 3.0f && std::fabs(ny) < 3.0f;
}

void SpawnTools::DrawHud(float, float, float, float) {
    if (!host_.viewport || !host_.world || !host_.world()) return;
    if (host_.viewport->GetCamera().HasExplicitView()) return;   // the game or a drive has the view
    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    const ImU32 blue = use_ ? IM_COL32(77, 176, 230, 255) : IM_COL32(140, 150, 160, 255), dark = IM_COL32(10, 18, 30, 230);

    const auto arrow = [&](const Vec3& at, float headingDegrees, ImU32 colour, const char* label) {
        const float a = headingDegrees * kPi / 180.0f;
        const Vec3 f{ std::cos(a), std::sin(a), 0.0f }, s{ -std::sin(a), std::cos(a), 0.0f };
        // A car's footprint (4.5 x 2 m) with a point at its nose, a little over the road.
        const Vec3 lift{ 0.0f, 0.0f, 0.15f };
        const Vec3 corners[5] = { at + lift - f * 2.2f - s * 1.0f, at + lift + f * 1.4f - s * 1.0f, at + lift + f * 2.8f,
                                  at + lift + f * 1.4f + s * 1.0f, at + lift - f * 2.2f + s * 1.0f };
        ImVec2 p[5];
        for (int k = 0; k < 5; ++k)
            if (!Project(corners[k], p[k].x, p[k].y)) return;
        draw->AddConvexPolyFilled(p, 5, (colour & 0x00FFFFFF) | 0x70000000);
        draw->AddPolyline(p, 5, colour, ImDrawFlags_Closed, 2.5f);
        float lx, ly;
        if (label && Project(at + Vec3{ 0, 0, 3.0f }, lx, ly)) {
            const ImVec2 size = ImGui::CalcTextSize(label);
            draw->AddRectFilled(ImVec2(lx - size.x * 0.5f - 6, ly - size.y - 4), ImVec2(lx + size.x * 0.5f + 6, ly + 2), dark, 4.0f);
            draw->AddText(ImVec2(lx - size.x * 0.5f, ly - size.y - 1), colour, label);
        }
    };

    if (has_ && !dragging_) arrow({ spawn_.x, spawn_.y, spawn_.z }, spawn_.heading, blue, "START");
    if (placing_) {
        if (dragging_) {
            const float dx = dragTo_.x - dragFrom_.x, dy = dragTo_.y - dragFrom_.y;
            const float heading = dx * dx + dy * dy > 1.0f ? std::atan2(dy, dx) * 180.0f / kPi
                                                           : host_.viewport->GetCamera().Yaw() * 180.0f / kPi;
            arrow(dragFrom_, heading, IM_COL32(255, 214, 64, 255), "START");
        } else if (hover_) {
            arrow(hoverAt_, host_.viewport->GetCamera().Yaw() * 180.0f / kPi, IM_COL32(255, 214, 64, 200), nullptr);
        }
    }
}
