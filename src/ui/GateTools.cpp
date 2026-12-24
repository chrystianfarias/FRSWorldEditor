#include "ui/GateTools.h"

#include "core/Log.h"
#include "io/GateAuto.h"
#include "io/RegionCreate.h"
#include "nfs/CustomRegions.h"
#include "nfs/World.h"
#include "render/Camera.h"
#include "ui/ImGuiLayer.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {

std::string Utf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int size = ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), nullptr, 0, nullptr, nullptr);
    std::string out((size_t)std::max(size, 0), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), out.data(), size, nullptr, nullptr);
    return out;
}

std::wstring Widen(const std::string& text) {
    if (text.empty()) return {};
    const int size = ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), (int)text.size(), nullptr, 0);
    std::wstring out((size_t)std::max(size, 0), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), (int)text.size(), out.data(), size);
    return out;
}

float Turned(const Vec3& from, const Vec3& to, float fallback) {
    const float dx = to.x - from.x, dy = to.y - from.y;
    float h = dx * dx + dy * dy > 1.0f ? std::atan2(dy, dx) * 180.0f / kPi : fallback;
    h = std::fmod(h, 360.0f);
    return h < 0 ? h + 360.0f : h;
}

const ImVec4 kGood(0.35f, 0.85f, 0.60f, 1.0f), kWarn(1.0f, 0.76f, 0.35f, 1.0f);

} // namespace

void GateTools::OnCreate() {
    if (host_.viewport) host_.viewport->AddToolFirst(this);
    undo::Register(this);
    if (!host_.menu) return;
    for (int i = 0; i < ::GetMenuItemCount(host_.menu); ++i) {
        wchar_t text[64] = {};
        ::GetMenuStringW(host_.menu, (UINT)i, text, 63, MF_BYPOSITION);
        if (std::wstring(text).find(L"World") == std::wstring::npos) continue;
        if (HMENU world = ::GetSubMenu(host_.menu, i)) ::AppendMenuW(world, MF_STRING, kOpenCommand, L"&Travel Gates...\tCtrl+Shift+O");
        break;
    }
}

bool GateTools::OnCommand(int id) {
    if (id == kOpenCommand) { Open(); return true; }
    if (id == kNewCommand) { Open(); toArea_ = 0; StartTool(Tool::NewA); return true; }
    return false;
}

void GateTools::UpdateMenuChecks(HMENU menu) {
    ::EnableMenuItem(menu, kOpenCommand, MF_BYCOMMAND | (World() ? MF_ENABLED : MF_GRAYED));
}

void GateTools::OnRegionLoaded() {
    nfs::World* world = World();
    nfs::CustomRegion custom;
    region_ = world ? world->Region() : L"";
    selected_ = -1;
    tool_ = Tool::None;
    dragging_ = false;
    toArea_ = 0;
    note_.clear();
    if (!world || world->IsUnderground1() || world->IsWorld()) { file_ = {}; areas_.clear(); return; }
    Sync(false);
    areas_.clear();
    for (const std::wstring& r : nfs::World::AvailableRegions(Game() + L"\\TRACKS")) {
        // The game enters only its city and the editor's areas in free roam.
        if (r != region_ && (r == L"L4RA" || nfs::FindCustomRegion(Game(), r, custom))) areas_.push_back(r);
    }
}

// The gates as what is in the region asks for (io/GateAuto.h), as one step
// that can be undone.
void GateTools::Sync(bool makeMissing) {
    nfs::World* world = World();
    if (!world) return;
    io::GateSync sync = io::SyncGates(*world, Game(), makeMissing);
    file_ = nfs::ReadGates(Game(), region_);
    waiting_ = sync.waiting;
    note_.clear();
    if (sync.changed && (sync.made || sync.removed)) {
        // Taken back, what they were made for stays noted: it is not made
        // again the next time the region opens.
        UndoStep step;
        step.region = region_;
        step.file = std::move(sync.before);
        step.file.made = file_.made;
        Keep(std::move(step));
    }
    if (sync.made) {
        note_ = "Made for what was added: a gate to each place in it. Drive into the gate in the game to go there.";
        Status(std::to_wstring(sync.made) + L" travel gates made (Ctrl+Z takes them back). World > Travel Gates moves them.");
    } else if (sync.removed) {
        Status(std::to_wstring(sync.removed) + L" travel gates removed with what they led to (Ctrl+Z brings them back).");
    } else if (makeMissing) {
        Status(L"There was no place found for a gate: put one down by hand.");
    }
}

void GateTools::OnRegionClosed() {
    file_ = {};
    region_.clear();
    selected_ = -1;
    tool_ = Tool::None;
    dragging_ = false;
}

// ---------------------------------------------------------------------------
// Changing them
// ---------------------------------------------------------------------------

void GateTools::Remember() {
    UndoStep step;
    step.region = region_;
    step.file = file_;
    for (const std::wstring& r : areas_)
        if (::GetFileAttributesW(nfs::GatesPath(Game(), r).c_str()) != INVALID_FILE_ATTRIBUTES)
            step.others.push_back({ r, nfs::ReadGates(Game(), r) });
        else step.others.push_back({ r, {} });
    Keep(std::move(step));
}

void GateTools::Keep(UndoStep step) {
    step.stamp = undo::NextStamp();
    undo_.push_back(std::move(step));
    if (undo_.size() > 60) undo_.erase(undo_.begin());
}

bool GateTools::UndoLatest() {
    if (undo_.empty()) return false;
    UndoStep step = std::move(undo_.back());
    undo_.pop_back();
    for (const auto& [region, file] : step.others) nfs::WriteGates(Game(), region, file);
    nfs::WriteGates(Game(), step.region, step.file);
    if (step.region == region_) file_ = step.file;
    selected_ = -1;
    StopTool();
    Status(L"Travel gate change undone.");
    return true;
}

bool GateTools::Write() {
    if (nfs::WriteGates(Game(), region_, file_)) return true;
    Status(L"The gates could not be written to the models folder.");
    return false;
}

void GateTools::WriteOther(const nfs::Gate& gate, const nfs::Gate* before, bool gone) {
    if (gate.to.empty()) return;
    nfs::GateFile other = nfs::ReadGates(Game(), gate.to);
    const Vec3 at = before ? before->a.at : gate.a.at;
    nfs::Gate* back = nullptr;
    for (nfs::Gate& g : other.gates)
        if (g.to == region_ && std::hypot(g.b.at.x - at.x, g.b.at.y - at.y) < 3.0f) back = &g;
    if (gone) {
        if (back) other.gates.erase(other.gates.begin() + (back - other.gates.data()));
    } else if (back) {
        back->b.at = gate.a.at;
        back->b.heading = gate.a.heading;
    } else {
        // The way back stands a little behind where the car comes out: entered
        // against its heading, so nobody is sent back on arrival.
        nfs::Gate g;
        g.id = other.FreeId();
        g.a = gate.b;
        const float a = g.a.heading * kPi / 180.0f;
        g.a.at = g.a.at - Vec3{ std::cos(a), std::sin(a), 0 } * 10.0f;
        g.a.label = io::AreaLabel(Game(), region_);
        g.b = gate.a;
        g.b.label.clear();
        g.to = region_;
        other.gates.push_back(g);
    }
    nfs::WriteGates(Game(), gate.to, other);
}

void GateTools::Remove(size_t index) {
    if (index >= file_.gates.size()) return;
    Remember();
    const nfs::Gate gate = file_.gates[index];
    WriteOther(gate, nullptr, true);
    file_.gates.erase(file_.gates.begin() + (ptrdiff_t)index);
    selected_ = -1;
    if (Write()) Status(L"Travel gate removed. Ctrl+Z brings it back.");
}

void GateTools::GoTo(const nfs::GateEnd& end) {
    if (!host_.viewport) return;
    // In front of it, looking at the side a car drives into.
    Camera& camera = host_.viewport->GetCamera();
    const float a = end.heading * kPi / 180.0f;
    camera.SetPosition({ end.at.x + std::cos(a) * 26.0f, end.at.y + std::sin(a) * 26.0f, end.at.z + 7.0f });
    camera.SetYawPitch(a + kPi, -0.18f);
}

// ---------------------------------------------------------------------------
// Putting them down
// ---------------------------------------------------------------------------

void GateTools::StartTool(Tool tool) {
    if (!World()) { Status(L"Open an area first."); return; }
    if (host_.activateTool && !host_.activateTool()) return;
    tool_ = tool;
    dragging_ = false;
    if (tool == Tool::NewA) fresh_ = {};
    Status(tool == Tool::NewB ? L"Now the other end: move the view there, click on the ground and drag the way the car should come out. Esc stops."
                              : L"Travel gate: click on the ground and drag the way a car should come out of it. Esc stops.");
    if (host_.menuChecks) host_.menuChecks();
}

void GateTools::StopTool() {
    tool_ = Tool::None;
    dragging_ = false;
    if (host_.menuChecks) host_.menuChecks();
}

void GateTools::Put(const Vec3& at, float heading) {
    nfs::World* world = World();
    if (!world) return;
    nfs::GateEnd end;
    end.at = at;
    end.heading = heading;
    if (!io::GateOnGround(*world, end)) {
        Status(L"There is no collision under that point: the car would fall. Pick a place on the road.");
        return;
    }
    end.in = io::PlaceKey(Game(), region_, end.at);
    const auto named = [&](const std::string& in) {
        const size_t colon = in.find(':');
        if (colon == std::string::npos) return io::AreaLabel(Game(), region_);
        return in.rfind("map:", 0) == 0 ? in.substr(colon + 1) : io::AreaLabel(Game(), Widen(in.substr(colon + 1)));
    };
    if (tool_ == Tool::NewA) {
        fresh_.a = end;
        const std::wstring to = toArea_ > 0 && (size_t)toArea_ <= areas_.size() ? areas_[(size_t)toArea_ - 1] : L"";
        if (to.empty()) { StartTool(Tool::NewB); return; }
        if (!io::AreaEntrance(Game(), to, fresh_.b)) {
            Status(L"That area has no start point yet. Open it and put its start point down first.");
            StopTool();
            return;
        }
        fresh_.to = to;
        fresh_.a.label = io::AreaLabel(Game(), to);
        fresh_.b.label = io::AreaLabel(Game(), region_);
    } else if (tool_ == Tool::NewB) {
        if (std::hypot(end.at.x - fresh_.a.at.x, end.at.y - fresh_.a.at.y) < 40.0f) {
            Status(L"That is too close to the first end: put it at least 40 m away.");
            return;
        }
        fresh_.b = end;
        fresh_.a.label = named(end.in);
        fresh_.b.label = named(fresh_.a.in);
    }
    Remember();
    if (tool_ == Tool::NewA || tool_ == Tool::NewB) {
        fresh_.id = file_.FreeId();
        file_.gates.push_back(fresh_);
        selected_ = (int)file_.gates.size() - 1;
        WriteOther(fresh_, nullptr, false);
        if (Write()) Status(L"Travel gate made. Drive into it in the game and you are at the other end.");
    } else if (selected_ >= 0 && (size_t)selected_ < file_.gates.size()) {
        nfs::Gate& gate = file_.gates[(size_t)selected_];
        const nfs::Gate before = gate;
        nfs::GateEnd& e = tool_ == Tool::MoveA ? gate.a : gate.b;
        end.label = e.label;
        end.width = e.width;
        e = end;
        if (tool_ == Tool::MoveA) WriteOther(gate, &before, false);
        if (Write()) Status(L"Travel gate moved.");
    }
    StopTool();
}

bool GateTools::MouseDown(int x, int y, WPARAM) {
    if (tool_ == Tool::None) return false;
    Vec3 at;
    if (!host_.groundAt || !host_.groundAt(x, y, at)) { Status(L"No ground there: click on the road."); return true; }
    dragging_ = true;
    dragFrom_ = dragTo_ = at;
    return true;
}

void GateTools::MouseMove(int x, int y) {
    if (tool_ == Tool::None) { hover_ = false; return; }
    Vec3 at;
    hover_ = host_.groundAt && host_.groundAt(x, y, at);
    if (hover_) hoverAt_ = at;
    if (dragging_ && hover_) dragTo_ = at;
}

bool GateTools::MouseUp(int x, int y, WPARAM) {
    if (tool_ == Tool::None || !dragging_) return false;
    MouseMove(x, y);
    dragging_ = false;
    // Without a drag it faces the view, so that the side to drive into is the one seen.
    Put(dragFrom_, Turned(dragFrom_, dragTo_, host_.viewport->GetCamera().Yaw() * 180.0f / kPi + 180.0f));
    return true;
}

bool GateTools::KeyDown(WPARAM key, bool repeat) {
    if (!repeat && key == 'O' && ::GetKeyState(VK_CONTROL) < 0 && ::GetKeyState(VK_SHIFT) < 0 && World()) {
        Open();
        return true;
    }
    if (tool_ != Tool::None && key == VK_ESCAPE) {
        StopTool();
        Status(L"Travel gate: nothing changed.");
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

bool GateTools::Project(const Vec3& point, float& sx, float& sy) const {
    const Camera& camera = host_.viewport->GetCamera();
    RECT client{};
    ::GetClientRect(host_.viewport->Handle(), &client);
    const float width = (float)std::max<LONG>(1, client.right), height = (float)std::max<LONG>(1, client.bottom);
    const Vec3 d = point - camera.Position();
    const float z = Dot(d, camera.Forward());
    if (z < 0.5f) return false;
    const float t = std::tan(camera.FieldOfView() * 0.5f);
    const float nx = Dot(d, camera.Right()) / (z * t * (width / height)), ny = Dot(d, camera.Up()) / (z * t);
    sx = (nx + 1.0f) * 0.5f * width;
    sy = (1.0f - ny) * 0.5f * height;
    return std::fabs(nx) < 3.0f && std::fabs(ny) < 3.0f;
}

void GateTools::DrawEnd(const nfs::GateEnd& e, unsigned colour, const std::string& label) const {
    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    const float a = e.heading * kPi / 180.0f, half = e.width * 0.5f;
    const Vec3 f{ std::cos(a), std::sin(a), 0 }, s{ -std::sin(a), std::cos(a), 0 }, up{ 0, 0, 4.2f };
    const float distance = Length(e.at - host_.viewport->GetCamera().Position());
    if (distance > 1500.0f) return;
    ImVec2 p[4];
    const Vec3 corners[4] = { e.at - s * half, e.at + s * half, e.at + s * half + up, e.at - s * half + up };
    for (int k = 0; k < 4; ++k)
        if (!Project(corners[k], p[k].x, p[k].y)) return;
    draw->AddConvexPolyFilled(p, 4, (colour & 0x00FFFFFF) | 0x38000000);
    draw->AddPolyline(p, 4, colour, ImDrawFlags_Closed, distance < 300.0f ? 3.0f : 1.5f);
    // The way a car comes out.
    const Vec3 low{ 0, 0, 0.2f };
    const Vec3 arrow[3] = { e.at + low + f * 7.0f, e.at + low + f * 4.0f + s * 1.6f, e.at + low + f * 4.0f - s * 1.6f };
    ImVec2 q[4];
    bool seen = Project(e.at + low, q[3].x, q[3].y);
    for (int k = 0; k < 3; ++k) seen &= Project(arrow[k], q[k].x, q[k].y);
    if (seen && distance < 300.0f) {
        draw->AddLine(q[3], ImVec2((q[1].x + q[2].x) * 0.5f, (q[1].y + q[2].y) * 0.5f), colour, 3.0f);
        draw->AddTriangleFilled(q[0], q[1], q[2], colour);
    }
    float lx, ly;
    if (!label.empty() && Project(e.at + Vec3{ 0, 0, 5.0f }, lx, ly)) {
        const ImVec2 size = ImGui::CalcTextSize(label.c_str());
        draw->AddRectFilled(ImVec2(lx - size.x * 0.5f - 6, ly - size.y - 4), ImVec2(lx + size.x * 0.5f + 6, ly + 2), IM_COL32(10, 18, 30, 230), 4.0f);
        draw->AddText(ImVec2(lx - size.x * 0.5f, ly - size.y - 1), colour, label.c_str());
    }
}

void GateTools::DrawHud(float x, float y, float width, float height) {
    if (!host_.viewport || !World()) return;
    if (!host_.viewport->GetCamera().HasExplicitView()) {
        const ImU32 blue = IM_COL32(77, 176, 230, 255), yellow = IM_COL32(255, 214, 64, 255);
        for (size_t k = 0; k < file_.gates.size(); ++k) {
            const nfs::Gate& g = file_.gates[k];
            const ImU32 colour = open_ && (int)k == selected_ ? yellow : blue;
            DrawEnd(g.a, colour, g.a.label);
            if (g.to.empty()) DrawEnd(g.b, colour, g.b.label);
        }
        if (tool_ == Tool::NewB) DrawEnd(fresh_.a, yellow, "1");
        if (tool_ != Tool::None && (dragging_ || hover_)) {
            nfs::GateEnd e;
            const float yaw = host_.viewport->GetCamera().Yaw() * 180.0f / kPi + 180.0f;
            e.at = dragging_ ? dragFrom_ : hoverAt_;
            e.heading = dragging_ ? Turned(dragFrom_, dragTo_, yaw) : yaw;
            if (selected_ >= 0 && (size_t)selected_ < file_.gates.size() && (tool_ == Tool::MoveA || tool_ == Tool::MoveB))
                e.width = (tool_ == Tool::MoveA ? file_.gates[(size_t)selected_].a : file_.gates[(size_t)selected_].b).width;
            DrawEnd(e, yellow, tool_ == Tool::NewB ? "2" : tool_ == Tool::NewA ? "1" : "");
        }
    }
    if (open_) DrawWindow(x, y, width, height);
}

void GateTools::DrawWindow(float x, float y, float width, float height) {
    const float font = ImGui::GetFontSize();
    const float wide = std::min(font * 31.0f, ImGui::GetMainViewport()->Size.x - 40.0f);
    ImGui::SetNextWindowSizeConstraints(ImVec2(wide, 0), ImVec2(wide, std::max(200.0f, height - 24.0f)));
    ImGui::SetNextWindowPos(ImVec2(x + width - 12.0f, y + 12.0f), ImGuiCond_Appearing, ImVec2(1.0f, 0.0f));
    if (raise_) { ImGui::SetNextWindowFocus(); raise_ = false; }
    const bool shown = ImGui::Begin(ICON_PH_ARROWS_LEFT_RIGHT "  Travel gates###gates", &open_,
                                    ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize);
    if (!shown) { ImGui::End(); return; }
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("Drive into one end in the game and you come out of the other, at the same speed, with no menu and no loading screen.");
    ImGui::PopTextWrapPos();
    if (!note_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, kGood);
        ImGui::TextWrapped(ICON_PH_CHECK_CIRCLE "  %s", note_.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::Spacing();

    int remove = -1;
    if (file_.gates.empty()) ImGui::TextDisabled("There is no gate in this area yet.");
    else {
        const float rows = std::min((float)file_.gates.size(), 7.0f);
        if (ImGui::BeginChild("##list", ImVec2(0, rows * (ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y) + 6.0f))) {
            for (size_t k = 0; k < file_.gates.size(); ++k) {
                const nfs::Gate& g = file_.gates[k];
                ImGui::PushID((int)k);
                std::string text = std::string(g.to.empty() ? ICON_PH_ARROWS_LEFT_RIGHT : ICON_PH_GLOBE_HEMISPHERE_WEST) + "  " +
                                   (g.b.label.empty() ? "?" : g.b.label) + "  -  " + (g.a.label.empty() ? "?" : g.a.label);
                if (ImGui::Selectable(text.c_str(), selected_ == (int)k, ImGuiSelectableFlags_AllowDoubleClick, ImVec2(0, ImGui::GetFrameHeight()))) {
                    selected_ = (int)k;
                    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) GoTo(g.a);
                }
                ImGui::PopID();
            }
        }
        ImGui::EndChild();
    }

    if (selected_ >= 0 && (size_t)selected_ < file_.gates.size()) {
        nfs::Gate& gate = file_.gates[(size_t)selected_];
        ImGui::SeparatorText("The gate picked");
        if (gate.through) ImGui::TextWrapped("A tunnel joins these two: the car drives through it, and the game loads the far side ahead. Without this the far side is missing.");
        for (int k = 0; k < 2; ++k) {
            nfs::GateEnd& e = k ? gate.b : gate.a;
            ImGui::PushID(k);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(k ? "2." : "1.");
            ImGui::SameLine();
            if (k && !gate.to.empty()) {
                ImGui::TextWrapped("%s", std::string("In another area: the game changes areas with its own loading screen, and the car starts there.").c_str());
            } else {
                char label[64] = {};
                std::strncpy(label, e.label.c_str(), sizeof label - 1);
                ImGui::SetNextItemWidth(font * 9.5f);
                if (ImGui::InputTextWithHint("##label", std::string("Written over it").c_str(), label, sizeof label, ImGuiInputTextFlags_EnterReturnsTrue) ||
                    ImGui::IsItemDeactivatedAfterEdit()) {
                    if (e.label != label) { Remember(); e.label = label; Write(); }
                }
                ImGui::SameLine();
                if (ImGui::Button(ICON_PH_NAVIGATION_ARROW "  Go there")) GoTo(e);
                ImGui::SameLine();
                ImGui::BeginDisabled(gate.through);
                if (ImGui::Button(ICON_PH_ARROWS_OUT_CARDINAL "  Move it")) StartTool(k ? Tool::MoveB : Tool::MoveA);
                ImGui::EndDisabled();
                ImGui::SetNextItemWidth(font * 9.5f);
                static float before = 0;
                float w = e.width;
                if (ImGui::SliderFloat("Width", &w, 4.0f, 30.0f, "%.0f m", ImGuiSliderFlags_AlwaysClamp)) e.width = w;
                if (ImGui::IsItemActivated()) { before = w; e.width = before; Remember(); e.width = w; }
                if (ImGui::IsItemDeactivatedAfterEdit()) Write();
            }
            ImGui::PopID();
        }
        if (ImGui::Button(ICON_PH_TRASH "  Remove this gate")) remove = selected_;
    }

    ImGui::SeparatorText("A new gate");
    if (!areas_.empty()) {
        const auto name = [&](int k) { return k == 0 ? std::string("Another place in this area") : io::AreaLabel(Game(), areas_[(size_t)k - 1]) + "  (" + Utf8(areas_[(size_t)k - 1]) + ")"; };
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Leads to");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##to", name(toArea_).c_str())) {
            for (int k = 0; k <= (int)areas_.size(); ++k)
                if (ImGui::Selectable(name(k).c_str(), k == toArea_)) toArea_ = k;
            ImGui::EndCombo();
        }
        if (toArea_ > 0) ImGui::TextWrapped("%s", std::string("In another area: the game changes areas with its own loading screen, and the car starts there.").c_str());
    }
    if (tool_ == Tool::None) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_CheckMark));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.42f, 0.76f, 0.95f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.04f, 0.07f, 0.09f, 1.0f));
        if (ImGui::Button(ICON_PH_PLUS_CIRCLE "  Put a gate down", ImVec2(-FLT_MIN, ImGui::GetFrameHeight() * 1.3f))) StartTool(Tool::NewA);
        ImGui::PopStyleColor(3);
    } else {
        ImGui::PushStyleColor(ImGuiCol_Text, kWarn);
        ImGui::TextWrapped("%s", std::string(tool_ == Tool::NewB ? "Now the other end: move the view there, click on the ground and drag the way the car should come out."
                                                                         : "Click on the ground and drag the way a car should come out of it.").c_str());
        ImGui::PopStyleColor();
        if (ImGui::Button(ICON_PH_X "  Cancel", ImVec2(-FLT_MIN, 0))) StopTool();
    }
    ImGui::Spacing();
    bool makeNow = false;
    if (waiting_ > 0) {
        ImGui::TextWrapped("%d added maps or regions have no gate.", waiting_);
        makeNow = ImGui::Button(ICON_PH_PLUS_CIRCLE "  Make their gates");
    }
    bool automatic = file_.automatic;
    if (ImGui::Checkbox("Make gates without asking when a map or a region is added", &automatic)) {
        Remember();
        file_.automatic = automatic;
        Write();
    }
    bool show = file_.show;
    if (ImGui::Checkbox("Show the gates in the game (a blue light)", &show)) {
        Remember();
        file_.show = show;
        Write();
    }
    ImGui::End();
    if (remove >= 0) Remove((size_t)remove);
    if (makeNow) { selected_ = -1; Sync(true); }
}
