#include "ui/MinimapTools.h"

#include "core/Log.h"
#include "nfs/CustomRegions.h"
#include "nfs/World.h"
#include "ui/ImGuiLayer.h"

#include "imgui.h"

#include <algorithm>
#include <cstring>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace {

std::string Utf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int size = ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), nullptr, 0, nullptr, nullptr);
    std::string out((size_t)size, '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), out.data(), size, nullptr, nullptr);
    return out;
}

ImVec4 ToImGui(u32 argb) {
    return ImVec4(((argb >> 16) & 0xFF) / 255.0f, ((argb >> 8) & 0xFF) / 255.0f, (argb & 0xFF) / 255.0f, 1.0f);
}

u32 FromImGui(const float c[3]) {
    const auto b = [](float v) { return (u32)std::clamp((int)std::lround(v * 255.0f), 0, 255); };
    return 0xFF000000u | (b(c[0]) << 16) | (b(c[1]) << 8) | b(c[2]);
}

// The city's own framing, which a new area starts with (copied from L4RA):
// nothing of a map area is in it, so the map is fitted instead.
bool CityFrame(const io::TrackMapFrame& f) {
    return std::fabs(f.left + 3425.43f) < 1.0f && std::fabs(f.width - 5633.16f) < 1.0f;
}

std::vector<u8> ReadWhole(const std::wstring& path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<u8>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::wstring MapPath(const std::wstring& game, u16 track) {
    return game + L"\\models\\files\\TRACKS\\TRACKMAP" + std::to_wstring(track) + L".BIN";
}

} // namespace

MinimapTools::~MinimapTools() {
    undo::Unregister(this);
    if (worker_.joinable()) worker_.join();
    ReleasePreview();
}

void MinimapTools::OnCreate() {
    undo::Register(this);
    if (!host_.menu) return;
    if (HMENU world = ::GetSubMenu(host_.menu, 1)) {
        ::AppendMenuW(world, MF_SEPARATOR, 0, nullptr);
        ::AppendMenuW(world, MF_STRING, kOpenCommand, L"Mini&map of the Region...");
    }
}

bool MinimapTools::OnCommand(int id) {
    if (id != kOpenCommand) return false;
    if (open_) open_ = false;
    else Open();
    if (host_.menuChecks) host_.menuChecks();
    return true;
}

void MinimapTools::UpdateMenuChecks(HMENU menu) {
    ::CheckMenuItem(menu, kOpenCommand, MF_BYCOMMAND | (open_ ? MF_CHECKED : MF_UNCHECKED));
}

void MinimapTools::Open() {
    open_ = true;
    nfs::World* world = host_.world ? host_.world() : nullptr;
    if (!world) return;
    if (region_ != world->Region() || !ground_) Reload();
}

void MinimapTools::OnRegionLoaded() {
    ground_.reset();
    track_ = 0;
    region_.clear();
    undo_.clear();
    if (open_) Reload();
}

void MinimapTools::OnRegionClosed() {
    if (worker_.joinable()) worker_.join();
    ground_.reset();
    track_ = 0;
    region_.clear();
    undo_.clear();
    ReleasePreview();
}

void MinimapTools::Reload() {
    nfs::World* world = host_.world ? host_.world() : nullptr;
    track_ = 0;
    ground_.reset();
    supported_ = false;
    if (!world) return;
    region_ = world->Region();
    nfs::CustomRegion custom;
    if (!nfs::FindCustomRegion(Game(), region_, custom) || custom.track == 0) return;
    supported_ = true;
    track_ = custom.track;
    label_ = "(" + std::to_string(custom.track) + ") " + (custom.title.empty() ? Utf8(region_) : custom.title);
    ground_ = std::make_shared<minimap::Ground>(minimap::CollectGround(*world));
    LoadSettings();
    io::TrackMapFrame frame;
    if (io::ReadTrackMapFrame(Game(), track_, frame) && !CityFrame(frame)) frame_ = frame;
    else FitToGround();
    Changed();
}

void MinimapTools::FitToGround() {
    if (!ground_ || ground_->Empty()) return;
    const float zoom = frame_.hudZoom;
    frame_ = minimap::FrameAround(ground_->min, ground_->max);
    frame_.hudZoom = zoom > 0.05f ? zoom : 1.5f;
    Changed();
}

void MinimapTools::StartRender() {
    if (working_ || !ground_ || !track_) return;
    if (worker_.joinable()) worker_.join();
    working_ = true;
    dirty_ = false;
    worker_ = std::thread([this, ground = ground_, frame = frame_, style = style_] {
        std::vector<u32> pixels = minimap::Render(*ground, frame, style);
        {
            std::lock_guard<std::mutex> lock(resultMutex_);
            result_ = std::move(pixels);
            resultReady_ = true;
        }
        working_ = false;
    });
}

void MinimapTools::UploadPreview() {
    std::vector<u32> pixels;
    {
        std::lock_guard<std::mutex> lock(resultMutex_);
        if (!resultReady_) return;
        pixels = result_;
        resultReady_ = false;
    }
    IDirect3DDevice9* device = host_.device ? host_.device() : nullptr;
    if (!device) return;
    if (!preview_ && FAILED(device->CreateTexture(io::kTrackMapSide, io::kTrackMapSide, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED,
                                                  &preview_, nullptr)))
        return;
    D3DLOCKED_RECT locked{};
    if (FAILED(preview_->LockRect(0, &locked, nullptr, 0))) return;
    for (u32 y = 0; y < io::kTrackMapSide; ++y)
        std::memcpy((u8*)locked.pBits + (size_t)y * locked.Pitch, pixels.data() + (size_t)y * io::kTrackMapSide, io::kTrackMapSide * 4);
    preview_->UnlockRect(0);
}

void MinimapTools::ReleasePreview() {
    if (preview_) { preview_->Release(); preview_ = nullptr; }
}

void MinimapTools::Apply() {
    if (!ground_ || !track_) return;
    if (host_.gameRunning && host_.gameRunning()) { Status(L"Close the game first: it is reading the files that would change."); return; }
    UndoStep step{ 0, ReadWhole(MapPath(Game(), track_)), {} };
    nfs::CustomRegion region;
    if (nfs::FindCustomRegion(Game(), region_, region)) step.trackInfo = region.trackInfo;
    io::TrackMapFrame frame = frame_;
    frame.menuLeft = frame.menuTop = frame.menuWidth = 0.0f;
    if (io::WriteTrackMap(Game(), track_, minimap::Render(*ground_, frame, style_), frame, note_)) {
        step.stamp = undo::NextStamp();
        undo_.push_back(std::move(step));
        SaveSettings();
    }
    Status(note_);
}

bool MinimapTools::UndoLatest() {
    if (undo_.empty() || !track_) return false;
    if (host_.gameRunning && host_.gameRunning()) { Status(L"Close the game first: it is reading the files that would change."); return false; }
    const UndoStep& step = undo_.back();
    nfs::CustomRegion region;
    if (!nfs::FindCustomRegion(Game(), region_, region)) return false;
    const std::wstring path = MapPath(Game(), track_);
    if (step.map.empty()) {
        ::DeleteFileW(path.c_str());
    } else {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out.write((const char*)step.map.data(), (std::streamsize)step.map.size())) { Status(L"Could not write " + path); return false; }
    }
    region.trackInfo = step.trackInfo;
    if (!nfs::WriteCustomRegion(Game(), region)) { Status(L"Could not write the region's file."); return false; }
    undo_.pop_back();
    note_ = L"The map before that one is back.";
    if (io::TrackMapFrame frame; io::ReadTrackMapFrame(Game(), track_, frame) && !CityFrame(frame)) { frame_ = frame; Changed(); }
    Status(note_);
    return true;
}

void MinimapTools::LoadSettings() {
    std::ifstream in(Game() + L"\\models\\minimap-" + region_ + L".txt");
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream words(line);
        std::string key;
        words >> key;
        unsigned v = 0;
        if (key == "preset") words >> preset_;
        else if (key == "background" && (words >> std::hex >> v)) style_.background = v | 0xFF000000u;
        else if (key == "ground" && (words >> std::hex >> v)) style_.ground = v | 0xFF000000u;
        else if (key == "road" && (words >> std::hex >> v)) style_.road = v | 0xFF000000u;
        else if (key == "edge" && (words >> std::hex >> v)) style_.edge = v | 0xFF000000u;
        else if (key == "barrier" && (words >> std::hex >> v)) style_.barrier = v | 0xFF000000u;
        else if (key == "show") { int g = 1, b = 0, e = 1; words >> g >> b >> e; style_.showGround = g; style_.showBarriers = b; style_.showEdges = e; }
    }
}

void MinimapTools::SaveSettings() const {
    ::CreateDirectoryW((Game() + L"\\models").c_str(), nullptr);
    std::ofstream out(Game() + L"\\models\\minimap-" + region_ + L".txt", std::ios::trunc);
    char text[512];
    std::snprintf(text, sizeof text,
                  "# FRS World Editor: how the minimap of %s is drawn (ui/MinimapTools.h).\n"
                  "preset %d\nbackground %06X\nground %06X\nroad %06X\nedge %06X\nbarrier %06X\n"
                  "show %d %d %d\n",
                  Utf8(region_).c_str(), preset_, style_.background & 0xFFFFFF, style_.ground & 0xFFFFFF, style_.road & 0xFFFFFF,
                  style_.edge & 0xFFFFFF, style_.barrier & 0xFFFFFF, style_.showGround ? 1 : 0,
                  style_.showBarriers ? 1 : 0, style_.showEdges ? 1 : 0);
    out << text;
}

void MinimapTools::DrawHud(float x, float y, float width, float height) {
    (void)width; (void)height;
    if (!open_) return;
    nfs::World* world = host_.world ? host_.world() : nullptr;
    if (world && region_ != world->Region()) Reload();

    UploadPreview();
    if (dirty_ && !working_ && ::GetTickCount64() - changedAt_ > 120) StartRender();

    const float font = ImGui::GetFontSize();
    ImGui::SetNextWindowPos(ImVec2(x + width - font * 44.0f, y + 12.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(font * 42.0f, font * 31.0f), ImGuiCond_FirstUseEver);
    bool open = true;
    if (!ImGui::Begin(ICON_PH_MAP_TRIFOLD "  Minimap###minimapeditor", &open, ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        if (!open) open_ = false;
        return;
    }
    if (!world || !supported_) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(std::string(world ? "The minimap is drawn for a region the editor made (File > New Region). The city keeps the game's own map."
                                                         : "Open a region first.").c_str());
        ImGui::PopTextWrapPos();
        ImGui::End();
        if (!open) open_ = false;
        return;
    }
    if (!ground_ || ground_->Empty()) {
        ImGui::TextUnformatted("This region has no ground yet: add a map or terrain to it first.");
        ImGui::End();
        if (!open) open_ = false;
        return;
    }

    // ---- the preview, at the left
    const float panel = font * 17.5f;
    const float side = std::clamp(std::min(ImGui::GetContentRegionAvail().x - panel - font * 0.8f, ImGui::GetContentRegionAvail().y - font * 0.5f),
                                  font * 10.0f, 1024.0f);
    ImGui::BeginGroup();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    if (preview_) ImGui::Image((ImTextureID)preview_, ImVec2(side, side));
    else ImGui::Dummy(ImVec2(side, side));
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddRect(origin, ImVec2(origin.x + side, origin.y + side), ImGui::GetColorU32(ImGuiCol_Border));
    if (working_ || dirty_)
        draw->AddText(ImVec2(origin.x + 6, origin.y + 4), IM_COL32(255, 255, 255, 200), "Drawing...");
    // The HUD shows a part of it: the zoom, as a circle round the middle.
    {
        const float r = side * 0.5f / std::max(0.2f, frame_.hudZoom) * 0.5f;
        draw->AddCircle(ImVec2(origin.x + side * 0.5f, origin.y + side * 0.5f), r, IM_COL32(255, 255, 255, 60), 48, 1.0f);
    }
    const bool hovered = ImGui::IsItemHovered();
    const ImGuiIO& io = ImGui::GetIO();
    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) panning_ = true;
    if (panning_) {
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) panning_ = false;
        else if (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f) {
            const float metresPerPixel = frame_.width / side;
            frame_.left -= io.MouseDelta.x * metresPerPixel;
            frame_.top += io.MouseDelta.y * metresPerPixel;
            Changed();
        }
    }
    if (hovered && io.MouseWheel != 0.0f) {
        const float u = std::clamp((io.MousePos.x - origin.x) / side, 0.0f, 1.0f), v = std::clamp((io.MousePos.y - origin.y) / side, 0.0f, 1.0f);
        const float wx = frame_.left + u * frame_.width, wy = frame_.top - v * frame_.width;
        const float next = std::clamp(frame_.width * std::pow(0.85f, io.MouseWheel), 50.0f, 40000.0f);
        frame_.left = wx - u * next;
        frame_.top = wy + v * next;
        frame_.width = next;
        Changed();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) && !panning_)
        ImGui::SetTooltip("%s", "Drag to move the map, turn the wheel to zoom.");
    ImGui::EndGroup();
    ImGui::SameLine();

    // ---- the settings, at the right
    ImGui::BeginChild("##minimapsettings", ImVec2(panel, 0), false);
    ImGui::PushItemWidth(font * 9.5f);
    ImGui::TextDisabled("%s", "Map of");
    ImGui::TextWrapped("%s", label_.c_str());
    ImGui::Spacing();
    ImGui::SeparatorText("Framing");
    if (ImGui::Button(ICON_PH_CORNERS_OUT "  Fit the whole area")) FitToGround();
    float widthKm = frame_.width / 1000.0f;
    if (ImGui::DragFloat("Across (km)", &widthKm, 0.01f, 0.05f, 40.0f, "%.2f")) {
        const float cx = frame_.left + frame_.width * 0.5f, cy = frame_.top - frame_.width * 0.5f;
        frame_.width = std::max(50.0f, widthKm * 1000.0f);
        frame_.left = cx - frame_.width * 0.5f;
        frame_.top = cy + frame_.width * 0.5f;
        Changed();
    }
    if (ImGui::SliderFloat("Zoom while driving", &frame_.hudZoom, 0.5f, 6.0f, "x %.2f")) Changed();
    ImGui::Spacing();
    ImGui::SeparatorText("Look");
    const char* presets[] = { "Underground 2 (blue)", "Green", "Night", "Light", "Custom" };
    std::vector<std::string> names;
    for (const char* p : presets) names.push_back(std::string(p));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo("##preset", names[(size_t)std::clamp(preset_, 0, 4)].c_str())) {
        for (int k = 0; k < 5; ++k)
            if (ImGui::Selectable(names[(size_t)k].c_str(), k == preset_)) {
                preset_ = k;
                minimap::ApplyPreset(k, style_);
                Changed();
            }
        ImGui::EndCombo();
    }
    const auto colour = [&](const char* label, u32& value) {
        ImVec4 c = ToImGui(value);
        float f[3] = { c.x, c.y, c.z };
        if (ImGui::ColorEdit3(std::string(label).c_str(), f, ImGuiColorEditFlags_NoInputs)) {
            value = FromImGui(f);
            preset_ = 4;
            Changed();
        }
    };
    colour("Roads", style_.road);
    ImGui::SameLine(font * 8.5f);
    colour("Road edges", style_.edge);
    colour("Ground", style_.ground);
    ImGui::SameLine(font * 8.5f);
    colour("Background", style_.background);
    colour("Barriers", style_.barrier);
    if (ImGui::Checkbox("Ground beside the roads", &style_.showGround)) Changed();
    if (ImGui::Checkbox("Outline the roads", &style_.showEdges)) Changed();
    if (ImGui::Checkbox("Show the barriers", &style_.showBarriers)) Changed();
    ImGui::Spacing();
    ImGui::Separator();
    const ImVec4 accent = ImGui::GetStyleColorVec4(ImGuiCol_CheckMark);
    ImGui::PushStyleColor(ImGuiCol_Button, accent);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.04f, 0.07f, 0.09f, 1.0f));
    if (ImGui::Button(ICON_PH_FLOPPY_DISK "  Write into the game", ImVec2(-FLT_MIN, 0))) Apply();
    ImGui::PopStyleColor(2);
    if (!note_.empty()) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", Utf8(note_).c_str());
        ImGui::PopTextWrapPos();
    }
    ImGui::PopItemWidth();
    ImGui::EndChild();
    ImGui::End();
    if (!open) open_ = false;
}
