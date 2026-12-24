#include "ui/TrackTools.h"

#include "core/Log.h"
#include "io/GameMemory.h"
#include "io/RegionCreate.h"
#include "nfs/CustomRegions.h"
#include "nfs/World.h"
#include "ui/ImGuiLayer.h"

#include "imgui.h"

#include <shlobj.h>

#include <algorithm>
#include <map>
#include <set>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <memory>
#include <mutex>
#include <thread>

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

bool IsKn5(const std::wstring& path) {
    return path.size() > 4 && ::lstrcmpiW(path.c_str() + path.size() - 4, L".kn5") == 0;
}

const ImVec4 kGood(0.35f, 0.85f, 0.60f, 1.0f), kWarn(1.0f, 0.76f, 0.35f, 1.0f), kBad(1.0f, 0.45f, 0.42f, 1.0f);

// The one button a page is about: wide, and in the accent colour.
bool MainButton(const char* label, float width, bool enabled = true) {
    const ImVec4 accent = ImGui::GetStyleColorVec4(ImGuiCol_CheckMark);
    ImGui::PushStyleColor(ImGuiCol_Button, accent);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(std::min(1.0f, accent.x + 0.08f), std::min(1.0f, accent.y + 0.08f), std::min(1.0f, accent.z + 0.08f), 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(accent.x * 0.85f, accent.y * 0.85f, accent.z * 0.85f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.04f, 0.07f, 0.09f, 1.0f));
    ImGui::PushFont(ImGuiLayer::BoldFont());
    ImGui::BeginDisabled(!enabled);
    const bool pressed = ImGui::Button(label, ImVec2(width, ImGui::GetFrameHeight() * 1.45f));
    ImGui::EndDisabled();
    ImGui::PopFont();
    ImGui::PopStyleColor(4);
    return pressed;
}

void Hint(const char* text) {
    ImGui::SameLine();
    ImGui::TextDisabled(ICON_PH_QUESTION);
    if (ImGui::BeginItemTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

std::string Megabytes(unsigned long long bytes) {
    char text[32];
    std::snprintf(text, sizeof(text), "%.1f MB", (double)bytes / 1048576.0);
    return text;
}

// Where a removed map's files wait for Ctrl+Z, until the editor closes.
std::wstring NewFolder() {
    wchar_t temp[MAX_PATH] = {};
    ::GetTempPathW(MAX_PATH, temp);
    static unsigned made = 0;
    const std::wstring folder = std::wstring(temp) + L"FRSWorldEditor-removed-" + std::to_wstring(::GetCurrentProcessId()) + L"-" + std::to_wstring(++made);
    return ::CreateDirectoryW(folder.c_str(), nullptr) ? folder : std::wstring();
}

void DropFolder(const std::wstring& folder) {
    if (folder.empty()) return;
    WIN32_FIND_DATAW found{};
    HANDLE search = ::FindFirstFileW((folder + L"\\*.frs*").c_str(), &found);
    if (search != INVALID_HANDLE_VALUE) {
        do ::DeleteFileW((folder + L"\\" + found.cFileName).c_str());
        while (::FindNextFileW(search, &found));
        ::FindClose(search);
    }
    ::RemoveDirectoryW(folder.c_str());
}

// Letters without their accents: what the game's font has.
std::string Plain(const std::string& text) {
    const std::wstring wide = Widen(text);
    std::vector<wchar_t> apart(wide.size() * 4 + 1);
    const int count = wide.empty() ? 0 : ::FoldStringW(MAP_COMPOSITE, wide.c_str(), (int)wide.size(), apart.data(), (int)apart.size());
    std::string out;
    for (int k = 0; k < count; ++k) {
        const wchar_t c = apart[(size_t)k];
        if (c >= 0x300 && c < 0x370) continue;                   // the accent on its own
        out += c == 0x131 ? 'i' : c >= 32 && c < 127 ? (char)c : '_';
    }
    return out;
}

} // namespace

// The import under way. It reads the open world; nothing changes that while
// it runs (the window is modal and the region stays open).
struct TrackTools::Work {
    std::thread thread;
    std::atomic<bool> stop{ false }, done{ false };
    std::mutex mutex;
    float progress = 0.0f;
    std::wstring text;
    // Set before `done`.
    bool ok = false;
    io::TrackReport report;
    std::wstring error;
};

TrackTools::~TrackTools() {
    undo::Unregister(this);
    if (work_) {
        work_->stop = true;
        if (work_->thread.joinable()) work_->thread.join();
        delete work_;
    }
    for (const UndoStep& step : undo_)
        if (step.removal) DropFolder(step.removed.folder);
}

void TrackTools::OnCreate() {
    undo::Register(this);
    if (!host_.menu) return;
    // World: beside what else is brought into the region.
    if (HMENU world = ::GetSubMenu(host_.menu, 1)) {
        ::AppendMenuW(world, MF_SEPARATOR, 0, nullptr);
        ::AppendMenuW(world, MF_STRING, kAddCommand, L"Add Assetto Corsa &Maps (.kn5)...");
    }
}

bool TrackTools::OnCommand(int id) {
    if (id != kAddCommand) return false;
    Open();
    return true;
}

void TrackTools::Open() {
    open_ = true;
    raise_ = true;
    if (!running_) page_ = Page::Choose;
}

void TrackTools::OnRegionLoaded() {
    maps_.clear();
    nfs::World* open = World();
    if (open) io::ReadTracks(Game() + L"\\models", open->Region(), maps_);
    ListAreas();
    if (open && !startIn_.empty() && open->Region() == startIn_) {
        startIn_.clear();
        later_ = Later::Start;
        return;
    }
    if (goToAfter_ >= 0 && (size_t)goToAfter_ < maps_.size()) {
        laterIndex_ = (size_t)goToAfter_;
        later_ = Later::GoTo;
    }
    goToAfter_ = -1;
}

void TrackTools::ListAreas() {
    areas_.clear();
    if (Game().empty()) return;
    for (const std::wstring& region : nfs::World::AvailableRegions(Game() + L"\\TRACKS")) {
        Area area;
        area.region = region;
        area.label = Utf8(region);
        nfs::CustomRegion custom;
        if (nfs::FindCustomRegion(Game(), region, custom)) area.label += "  -  " + custom.title;
        else if (region == L"L4RA") area.label += "  -  " + std::string("the city");
        areas_.push_back(std::move(area));
    }
}

bool TrackTools::Dropped(const std::vector<std::wstring>& paths) {
    std::vector<std::wstring> found;
    for (const std::wstring& path : paths) {
        const DWORD attributes = ::GetFileAttributesW(path.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) continue;
        if (attributes & FILE_ATTRIBUTE_DIRECTORY) {
            const std::vector<std::wstring> inside = io::FindTrackFiles(path);
            found.insert(found.end(), inside.begin(), inside.end());
        } else if (IsKn5(path)) {
            found.push_back(path);
        }
    }
    if (found.empty() || running_) return false;
    Open();
    AddFiles(found);
    return true;
}

void TrackTools::AddFiles(const std::vector<std::wstring>& paths) {
    std::map<std::wstring, std::set<std::wstring>> layouts;
    for (const std::wstring& path : paths) {
        if (!IsKn5(path)) continue;
        if (std::any_of(files_.begin(), files_.end(), [&](const File& f) { return ::lstrcmpiW(f.path.c_str(), path.c_str()) == 0; })) continue;
        File file;
        file.path = path;
        const size_t slash = path.find_last_of(L"\\/");
        file.name = path.substr(slash == std::wstring::npos ? 0 : slash + 1);
        const std::wstring folder = slash == std::wstring::npos ? L"" : path.substr(0, slash);
        const size_t before = folder.find_last_of(L"\\/");
        file.folder = folder.substr(before == std::wstring::npos ? 0 : before + 1);
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
            file.size = ((unsigned long long)data.nFileSizeHigh << 32) | data.nFileSizeLow;
        // What is in a track's folder but no part of it: the collider of a
        // car, the crew's cars and the helicopter Assetto Corsa adds to some.
        std::wstring lower = file.name;
        for (wchar_t& c : lower) c = (wchar_t)std::towlower(c);
        if (const auto fresh = layouts.try_emplace(folder); fresh.second) fresh.first->second = io::OtherLayoutFiles(folder);
        file.otherLayout = layouts[folder].count(lower) != 0;
        file.on = lower != L"collider.kn5" && lower.find(L"_lod_") == std::wstring::npos && !file.otherLayout;
        files_.push_back(std::move(file));
    }
}

std::wstring TrackTools::Obstacle() const {
    nfs::World* world = World();
    if (Game().empty()) return L"First show the editor where your game is.";
    if (target_ == 1) {
        if (::GetFileAttributesW((Game() + L"\\TRACKS\\STREAML4RA.BUN").c_str()) == INVALID_FILE_ATTRIBUTES)
            return L"New areas are made from Underground 2's own files, and TRACKS\\STREAML4RA.BUN is not in this game.";
    } else {
        if (!world) return L"Open an area first.";
        if (world->IsUnderground1() || world->IsWorld() ||
            ::GetFileAttributesW(nfs::ShippedTrackFile(Game(), world->Region(), L"STREAM" + world->Region() + L".BUN").c_str()) == INVALID_FILE_ATTRIBUTES)
            return L"Maps can be added to Underground 2's areas only.";
    }
    if (host_.gameRunning && host_.gameRunning()) return L"Close the game first: it is reading the files that would change.";
    return L"";
}

// ---------------------------------------------------------------------------
// After the frame
// ---------------------------------------------------------------------------

void TrackTools::Tick(float) {
    if (running_ && work_ && work_->done) Finish();
    const Later later = later_;
    later_ = Later::None;
    switch (later) {
        case Later::Files: PickFiles(); break;
        case Later::Folder: PickFolder(); break;
        case Later::Start: Start(); break;
        case Later::Remove: Remove(laterIndex_); break;
        case Later::GoTo: if (laterIndex_ < maps_.size()) GoTo(maps_[laterIndex_]); break;
        case Later::MemoryPatch: ApplyMemoryPatch(); break;
        case Later::OpenArea: if (host_.reopenRegion) host_.reopenRegion(openNext_); break;
        case Later::None: break;
    }
}

void TrackTools::ApplyMemoryPatch() {
    // The one place the editor changes a file of the game's own: only when
    // asked for, and said plainly first.
    const std::wstring question =
        L"This changes the game's own program:\n\n" + Game() + L"\\SPEED2.EXE\n\n"
        L"One flag in its header is set (\"large address aware\"), so that the game may use 4 GB of memory instead of 2. "
        L"Nothing else in it changes. A copy of the file as it is now is kept beside it as SPEED2.EXE.frs-backup; to go back, "
        L"delete SPEED2.EXE and give the copy its name.\n\nApply the 4 GB patch?";
    if (::MessageBoxW(host_.window, question.c_str(), L"4 GB patch", MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES) return;
    std::wstring message;
    if (host_.gameRunning && host_.gameRunning()) message = L"Close the game first: its program cannot change while it runs.";
    const bool ok = message.empty() && io::MakeGameLargeAddressAware(Game(), message);
    memoryAt_ = 0;
    Status(message);
    if (!ok) ::MessageBoxW(host_.window, message.c_str(), L"4 GB patch", MB_ICONWARNING | MB_OK);
}

void TrackTools::MakeArea() {
    if (host_.confirmUnsaved && !host_.confirmUnsaved()) return;
    io::NewRegion request;
    request.source = L"L4RA";
    request.title = areaName_;
    if (request.title.empty())                       // the first map's folder or file names it
        for (const File& f : files_)
            if (f.on) { request.title = Utf8(f.folder.empty() ? f.name.substr(0, f.name.find_last_of(L'.')) : f.folder); break; }
    // It is shown in the game, whose letters are plain ones, 31 at most.
    request.title = Plain(request.title);
    if (request.title.size() > 31) request.title.resize(31);
    request.empty = true;
    request.preset = -1;
    nfs::CustomRegion made;
    std::wstring message;
    if (!io::CreateRegion(Game(), request, made, message)) {
        report_ = {};
        error_ = message.empty() ? L"The new area could not be made." : message;
        page_ = Page::Result;
        return;
    }
    target_ = 0;
    areaName_[0] = 0;
    startIn_ = made.name;
    if (host_.reopenRegion) host_.reopenRegion(made.name);
    if (nfs::World* world = World(); !world || world->Region() != made.name) startIn_.clear();
}

namespace {
std::vector<std::wstring> Ask(HWND owner, bool folder, const wchar_t* title) {
    std::vector<std::wstring> out;
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) return out;
    DWORD flags = 0;
    dialog->GetOptions(&flags);
    dialog->SetOptions(flags | FOS_FORCEFILESYSTEM | (folder ? FOS_PICKFOLDERS : FOS_ALLOWMULTISELECT | FOS_FILEMUSTEXIST));
    dialog->SetTitle(title);
    if (!folder) {
        const COMDLG_FILTERSPEC types[] = { { L"Assetto Corsa models (*.kn5)", L"*.kn5" } };
        dialog->SetFileTypes(1, types);
    }
    IShellItemArray* items = nullptr;
    if (SUCCEEDED(dialog->Show(owner)) && SUCCEEDED(dialog->GetResults(&items))) {
        DWORD count = 0;
        items->GetCount(&count);
        for (DWORD k = 0; k < count; ++k) {
            IShellItem* item = nullptr;
            if (FAILED(items->GetItemAt(k, &item))) continue;
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) { out.push_back(path); ::CoTaskMemFree(path); }
            item->Release();
        }
        items->Release();
    }
    dialog->Release();
    return out;
}
} // namespace

void TrackTools::PickFiles() {
    AddFiles(Ask(host_.window, false, L"Choose the map files (hold Ctrl to pick several)"));
}

void TrackTools::PickFolder() {
    for (const std::wstring& folder : Ask(host_.window, true, L"Choose a folder with .kn5 files in it")) {
        const std::vector<std::wstring> found = io::FindTrackFiles(folder);
        if (found.empty())
            ::MessageBoxW(host_.window, L"There is no .kn5 file in that folder.", L"Add maps", MB_ICONINFORMATION | MB_OK);
        AddFiles(found);
    }
}

void TrackTools::Start() {
    nfs::World* world = World();
    if (running_ || !Obstacle().empty()) return;
    if (target_ == 1) { MakeArea(); return; }
    if (!world) return;
    if (host_.confirmUnsaved && !host_.confirmUnsaved()) return;
    std::vector<std::wstring> chosen;
    for (const File& f : files_) if (f.on) chosen.push_back(f.path);
    if (chosen.empty()) return;

    io::TrackOptions options = options_;
    options.automatic = place_ == 0;
    const Vec3 eye = host_.viewport->GetCamera().Position();
    options.beside = { eye.x, eye.y, 0.0f };
    if (place_ == 1) options.beside = eye;
    if (place_ == 2) options.offset = { where_[0], where_[1], where_[2] };
    static constexpr u32 kSides[] = { 256, 512, 1024 };
    options.textureLimit = kSides[quality_];
    // What one zone may load: a share of the streaming pool this game will
    // really have, so the zone the car is in and the next one fit together.
    options.budgetMiB = io::ZoneBudgetMiB(Game(), quality_);
    LOG_INFO("tracks: zone budget %u MiB of a %u MiB streaming pool (quality %d)", options.budgetMiB,
             io::StreamingPoolMiB(Game()), quality_);

    delete work_;
    work_ = new Work;
    running_ = true;
    page_ = Page::Running;
    error_.clear();
    firstNew_ = maps_.size();
    const std::wstring game = Game();
    const auto groups = io::GroupTrackFiles(chosen);
    work_->thread = std::thread([work = work_, world, game, groups, options] {
        ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        try {
            work->ok = io::ImportTracks(*world, game, groups, options, [work](float f, const std::wstring& text) {
                std::lock_guard<std::mutex> lock(work->mutex);
                work->progress = f;
                work->text = text;
                return !work->stop;
            }, work->report, work->error);
        } catch (const std::bad_alloc&) {
            work->ok = false;
            work->error = L"There is not enough memory for these maps at once. Add fewer at a time.";
        } catch (const std::exception& e) {
            work->ok = false;
            work->error = L"Something went wrong: " + Widen(e.what());
        }
        ::CoUninitialize();
        work->done = true;
    });
}

void TrackTools::Finish() {
    if (work_->thread.joinable()) work_->thread.join();
    running_ = false;
    page_ = Page::Result;
    report_ = work_->report;
    error_ = work_->ok ? L"" : (work_->error.empty() ? L"The maps could not be added." : work_->error);
    const bool ok = work_->ok;
    delete work_;
    work_ = nullptr;
    open_ = true;
    raise_ = true;
    if (!ok) { Status(error_); return; }

    nfs::World* world = World();
    std::vector<io::ImportedTrack> now;
    if (world) io::ReadTracks(Game() + L"\\models", world->Region(), now);
    UndoStep step;
    step.stamp = undo::NextStamp();
    step.region = world ? world->Region() : L"";
    for (size_t k = firstNew_; k < now.size(); ++k) step.names.push_back(now[k].name);
    undo_.push_back(std::move(step));
    files_.clear();
    goToAfter_ = (int)firstNew_;
    Status(std::to_wstring(report_.tracks) + L" maps added. Ctrl+Z takes them out again.");
    if (world && host_.reopenRegion) host_.reopenRegion(world->Region());
}

void TrackTools::Remove(size_t index) {
    nfs::World* world = World();
    if (!world || index >= maps_.size() || running_) return;
    if (host_.gameRunning && host_.gameRunning()) { Status(L"Close the game first: it is reading the files that would change."); return; }
    const std::wstring question = L"Remove the map \"" + Widen(maps_[index].name) + L"\" from the game?\n\nThe .kn5 files on your disk are not touched. What you placed on the map goes with it. Ctrl+Z brings it back until the editor closes.";
    if (::MessageBoxW(host_.window, question.c_str(), L"Remove map", MB_ICONQUESTION | MB_YESNO) != IDYES) return;
    if (host_.confirmUnsaved && !host_.confirmUnsaved()) return;
    std::wstring why;
    UndoStep step;
    step.removal = true;
    step.region = world->Region();
    step.removed.folder = NewFolder();
    if (step.removed.folder.empty()) {
        ::MessageBoxW(host_.window, L"The map's files could not be put aside: the temporary folder cannot be written.", L"Remove map", MB_ICONWARNING | MB_OK);
        return;
    }
    const bool whole = io::RemoveTrack(*world, Game(), index, why, &step.removed);
    if (step.removed.track.pieces.empty()) {           // nothing was taken out
        DropFolder(step.removed.folder);
        ::MessageBoxW(host_.window, why.c_str(), L"Remove map", MB_ICONWARNING | MB_OK);
        return;
    }
    step.stamp = undo::NextStamp();
    undo_.push_back(std::move(step));
    if (!whole) ::MessageBoxW(host_.window, why.c_str(), L"Remove map", MB_ICONWARNING | MB_OK);
    page_ = Page::Choose;
    Status(L"Map removed. Ctrl+Z puts it back.");
    if (host_.reopenRegion) host_.reopenRegion(world->Region());
}

bool TrackTools::UndoLatest() {
    nfs::World* world = World();
    if (undo_.empty() || !world || running_) return false;
    const UndoStep step = undo_.back();
    if (step.region != world->Region()) {
        Status(L"The last change of maps was in " + step.region + L": open it to take that back.");
        return false;
    }
    if (host_.gameRunning && host_.gameRunning()) { Status(L"Close the game first: it is reading the files that would change."); return false; }
    if (host_.confirmUnsaved && !host_.confirmUnsaved()) return false;
    std::wstring why;
    if (step.removal) {
        if (!io::RestoreTrack(Game(), step.removed, why)) { Status(why); return false; }
        DropFolder(step.removed.folder);
        undo_.pop_back();
        page_ = Page::Choose;
        Status(L"The map is back.");
        if (host_.reopenRegion) host_.reopenRegion(world->Region());
        return true;
    }
    std::vector<io::ImportedTrack> now;
    io::ReadTracks(Game() + L"\\models", world->Region(), now);
    for (size_t k = now.size(); k-- > 0;)
        if (std::find(step.names.begin(), step.names.end(), now[k].name) != step.names.end() &&
            !io::RemoveTrack(*world, Game(), k, why)) {
            Status(why);
            return false;
        }
    undo_.pop_back();
    page_ = Page::Choose;       // "the maps are in the game" is no longer so
    Status(L"The added maps were taken out again.");
    if (host_.reopenRegion) host_.reopenRegion(world->Region());
    return true;
}

void TrackTools::GoTo(const io::ImportedTrack& map) {
    // Behind and above a point on its road, looking at the middle of it.
    const float mx = (map.minX + map.maxX) * 0.5f, my = (map.minY + map.maxY) * 0.5f;
    float dx = mx - map.startX, dy = my - map.startY;
    const float length = std::hypot(dx, dy);
    if (length < 1.0f) { dx = 0.7f; dy = 0.7f; } else { dx /= length; dy /= length; }
    Camera& camera = host_.viewport->GetCamera();
    camera.SetPosition({ map.startX - dx * 60.0f, map.startY - dy * 60.0f, map.startZ + 28.0f });
    camera.SetYawPitch(std::atan2(dy, dx), -0.32f);
    Status(L"At the map " + Widen(map.name) + L".");
}

// ---------------------------------------------------------------------------
// The window
// ---------------------------------------------------------------------------

void TrackTools::DrawHud(float x, float y, float width, float height) {
    if (!open_) return;
    const float wide = std::min(ImGui::GetFontSize() * 38.0f, ImGui::GetMainViewport()->Size.x - 40.0f);
    ImGui::SetNextWindowSize(ImVec2(wide, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints(ImVec2(wide, 0), ImVec2(wide, ImGui::GetMainViewport()->Size.y - 60.0f));
    ImGui::SetNextWindowPos(ImVec2(x + width * 0.5f, y + height * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (raise_) { ImGui::SetNextWindowFocus(); raise_ = false; }
    bool keep = true;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(ImGui::GetFontSize() * 1.2f, ImGui::GetFontSize()));
    if (running_) {
        // Over everything else: the import reads the region that is open, so
        // nothing in the editor may change it meanwhile.
        ImGui::OpenPopup("###addrunning");
        const bool shown = ImGui::BeginPopupModal(ICON_PH_MAP_TRIFOLD "  Add maps###addrunning", nullptr,
                                                  ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize);
        ImGui::PopStyleVar();
        if (shown) { DrawRunning(); ImGui::EndPopup(); }
        return;
    }
    const bool visible = ImGui::Begin(ICON_PH_MAP_TRIFOLD "  Add maps###addmaps", &keep,
                                      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings |
                                          ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleVar();
    // Opened settings make it taller: up it goes, so the button stays in view.
    const ImGuiViewport* screen = ImGui::GetMainViewport();
    const ImVec2 at = ImGui::GetWindowPos();
    const float lowest = screen->Pos.y + screen->Size.y - ImGui::GetWindowHeight() - 12.0f;
    if (at.y > lowest && !ImGui::IsMouseDragging(ImGuiMouseButton_Left))
        ImGui::SetWindowPos(ImVec2(at.x, std::max(screen->Pos.y + 30.0f, lowest)));
    if (visible) {
        switch (page_) {
            case Page::Choose: DrawChoose(); break;
            case Page::Running: DrawRunning(); break;
            case Page::Result: DrawResult(); break;
        }
    }
    ImGui::End();
    if (!keep) open_ = false;
}

void TrackTools::DrawChoose() {
    const float font = ImGui::GetFontSize();
    ImGui::PushFont(ImGuiLayer::BoldFont());
    ImGui::TextUnformatted("Bring Assetto Corsa maps into the game");
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("Choose the .kn5 files, press the button, done. The editor splits what is too large, fits the memory and sets up the streaming by itself.");
    ImGui::PopStyleColor();
    ImGui::Spacing();

    const std::wstring obstacle = Obstacle();
    if (!obstacle.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, kWarn);
        ImGui::TextWrapped(ICON_PH_WARNING "  %s", Utf8(obstacle).c_str());
        ImGui::PopStyleColor();
        if (Game().empty() && host_.chooseGame && ImGui::Button(ICON_PH_FOLDER_OPEN "  Show the game's folder...")) host_.chooseGame();
        ImGui::Spacing();
    }

    // ---- 1, the files
    ImGui::SeparatorText("1. The files");
    const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
    if (ImGui::Button(ICON_PH_FILE_PLUS "  Choose files...", ImVec2(half, font * 2.4f))) later_ = Later::Files;
    ImGui::SameLine();
    if (ImGui::Button(ICON_PH_FOLDER_OPEN "  Choose a folder (everything in it)...", ImVec2(half, font * 2.4f))) later_ = Later::Folder;

    size_t chosen = 0;
    unsigned long long bytes = 0;
    for (const File& f : files_) if (f.on) { ++chosen; bytes += f.size; }
    if (files_.empty()) {
        // Where files can be dropped, though the whole editor takes them.
        const ImVec2 at = ImGui::GetCursorScreenPos(), size(ImGui::GetContentRegionAvail().x, font * 5.0f);
        ImGui::InvisibleButton("##drop", size);
        if (ImGui::IsItemClicked()) later_ = Later::Files;
        ImDrawList* draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(at, ImVec2(at.x + size.x, at.y + size.y), ImGui::GetColorU32(ImGuiCol_FrameBg, 0.55f), 8.0f);
        draw->AddRect(at, ImVec2(at.x + size.x, at.y + size.y), ImGui::GetColorU32(ImGui::IsItemHovered() ? ImGuiCol_CheckMark : ImGuiCol_Border), 8.0f, 0, 1.5f);
        const std::string text = std::string("... or drag .kn5 files or folders from Windows and drop them here");
        const ImVec2 words = ImGui::CalcTextSize(text.c_str());
        const ImVec2 icon = ImGui::CalcTextSize(ICON_PH_DOWNLOAD_SIMPLE);
        draw->AddText(ImVec2(at.x + (size.x - icon.x) * 0.5f, at.y + font * 1.1f), ImGui::GetColorU32(ImGuiCol_CheckMark), ICON_PH_DOWNLOAD_SIMPLE);
        draw->AddText(ImVec2(at.x + (size.x - words.x) * 0.5f, at.y + font * 2.7f), ImGui::GetColorU32(ImGuiCol_TextDisabled), text.c_str());
    } else {
        const float rows = std::min((float)files_.size() + 1.4f, 8.5f);
        if (ImGui::BeginTable("##files", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit,
                              ImVec2(0, rows * (ImGui::GetFrameHeight() + 4.0f)))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("File", ImGuiTableColumnFlags_WidthStretch, 1.6f);
            ImGui::TableSetupColumn("Map (folder)", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("Size");
            ImGui::TableSetupColumn("##x");
            ImGui::TableHeadersRow();
            size_t drop = SIZE_MAX;
            for (size_t k = 0; k < files_.size(); ++k) {
                File& f = files_[k];
                ImGui::PushID((int)k);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Checkbox("##on", &f.on);
                ImGui::SameLine();
                ImGui::TextUnformatted(Utf8(f.name).c_str());
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", Utf8(f.path).c_str());
                if (f.otherLayout && !f.on) {
                    ImGui::PushTextWrapPos(0.0f);
                    ImGui::TextDisabled("Left out: it belongs to another layout of this track. Tick it to add it as well.");
                    ImGui::PopTextWrapPos();
                } else if (f.otherLayout && f.on) {
                    ImGui::PushTextWrapPos(0.0f);
                    ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.3f, 1.0f), "%s",
                                       "Another layout of this track: its roads lie on top of the other layout's and flicker in the game. Leave it out unless you need it.");
                    ImGui::PopTextWrapPos();
                }
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%s", Utf8(f.folder).c_str());
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%s", Megabytes(f.size).c_str());
                ImGui::TableNextColumn();
                if (ImGui::SmallButton(ICON_PH_X)) drop = k;
                ImGui::PopID();
            }
            if (drop != SIZE_MAX) files_.erase(files_.begin() + (ptrdiff_t)drop);
            ImGui::EndTable();
        }
        if (ImGui::SmallButton(ICON_PH_TRASH "  Clear the list")) files_.clear();
        ImGui::SameLine();
        ImGui::TextDisabled("Files in one folder become one map; other folders become maps of their own.");
    }
    ImGui::Spacing();

    // ---- 2, the city, an area made before, or a new one
    ImGui::SeparatorText("2. Where they go");
    nfs::World* open = World();
#ifndef FRS_NO_REGIONS
    ImGui::RadioButton("Into the open area", &target_, 0);
#endif
    std::string here = std::string("none is open");
    for (const Area& area : areas_) if (open && area.region == open->Region()) here = area.label;
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo("##area", here.c_str())) {
        for (const Area& area : areas_)
            if (ImGui::Selectable(area.label.c_str(), open && area.region == open->Region()) && !(open && area.region == open->Region())) {
                target_ = 0;
                openNext_ = area.region;
                later_ = Later::OpenArea;
            }
        ImGui::EndCombo();
    }
#ifndef FRS_NO_REGIONS   // CMake FRS_WITH_REGIONS: off in the release build
    ImGui::RadioButton("Into a new empty area of their own", &target_, 1);
    Hint("An area apart from the city, with nothing in it but your maps. It gets a track number of its own, shows in Quick Race > Free Run, and Launch game starts right in it. The city stays as it is.");
    if (target_ == 1) {
        ImGui::Indent(font * 1.6f);
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##areaname", "Name of the area (you can leave it empty)", areaName_, sizeof(areaName_));
        ImGui::Unindent(font * 1.6f);
    }
#endif
    ImGui::Spacing();

    // ---- 3, what almost nobody has to touch
    ImGui::SeparatorText("3. Settings (you can leave these alone)");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Quality");
    ImGui::SameLine(font * 7.0f);
    ImGui::RadioButton("Low", &quality_, 0);
    ImGui::SameLine();
    ImGui::RadioButton("Balanced (recommended)", &quality_, 1);
    ImGui::SameLine();
    ImGui::RadioButton("High", &quality_, 2);
    Hint("How sharp the textures are and how much of the map is in memory at once. Balanced suits any computer the game runs on. High needs the 4 GB patch on SPEED2.EXE.");
    if (!Game().empty()) {
        if (const unsigned long long now = ::GetTickCount64(); !memoryAt_ || now - memoryAt_ > 1000) {
            memoryAt_ = now;
            memoryLarge_ = io::GameIsLargeAddressAware(Game(), &memoryReadable_);
            pool_ = io::StreamingPoolMiB(Game());
        }
        if (memoryReadable_ && !memoryLarge_) {
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.35f, 1.0f), "Streaming memory: %u MB (no 4 GB patch). Big maps stream in smaller pieces.", pool_);
            if (ImGui::Button(ICON_PH_LIGHTNING "  Apply the 4 GB patch to SPEED2.EXE...")) later_ = Later::MemoryPatch;
            Hint("Lets the game use 4 GB of memory instead of 2, and doubles what it streams of a map at once. A copy of the original is kept (SPEED2.EXE.frs-backup). It asks before it changes anything. Do it before adding big maps.");
        } else if (memoryReadable_) {
            ImGui::TextDisabled("Streaming memory: %u MB (4 GB patch on)", pool_);
        }
    }
    ImGui::Spacing();

    // ---- go
    char label[96];
    if (chosen > 1) std::snprintf(label, sizeof(label), ICON_PH_CHECK_CIRCLE "  Add all %zu files###go", chosen);
    else std::snprintf(label, sizeof(label), ICON_PH_CHECK_CIRCLE "  Add to the game###go");
    if (MainButton(label, -FLT_MIN, chosen > 0 && obstacle.empty())) later_ = Later::Start;
    if (chosen) {
        if (chosen == 1) ImGui::TextDisabled("1 file, %s", Megabytes(bytes).c_str());
        else ImGui::TextDisabled("%zu files, %s in all", chosen, Megabytes(bytes).c_str());
    }
    // Under the button, so that the button never leaves the screen.
    if (ImGui::TreeNodeEx("More settings", ImGuiTreeNodeFlags_SpanAvailWidth)) {
        ImGui::SetNextItemWidth(font * 13.0f);
        ImGui::SliderFloat("Brightness", &options_.brightness, 0.3f, 1.8f, "x %.2f", ImGuiSliderFlags_AlwaysClamp);
        Hint("The game is played at night, so a map made for daylight can look too bright. Lower this to darken it.");
        ImGui::SetNextItemWidth(font * 13.0f);
        ImGui::SliderFloat("View distance", &options_.viewDistance, 300.0f, 1200.0f, "%.0f m", ImGuiSliderFlags_AlwaysClamp);
        Hint("How far ahead the map is loaded. The memory decides in the end: where a map is dense, less is shown.");
        ImGui::SetNextItemWidth(font * 13.0f);
        ImGui::DragFloat("Size", &options_.scale, 0.005f, 0.05f, 20.0f, "x %.3f", ImGuiSliderFlags_AlwaysClamp);
        Hint("1 is the real size. Assetto Corsa and the game both count in metres.");
        ImGui::SetNextItemWidth(font * 13.0f);
        ImGui::SliderFloat("Turn", &options_.yawDegrees, 0.0f, 359.0f, "%.0f degrees", ImGuiSliderFlags_AlwaysClamp);
        ImGui::Checkbox("Make it solid (road, walls and ground a car drives on)", &options_.collision);
        ImGui::BeginDisabled(!options_.collision);
        ImGui::Checkbox("Fill the holes of the solid ground from what is drawn (a car does not fall through)", &options_.fillGaps);
        ImGui::EndDisabled();
        ImGui::TextUnformatted("Where it goes");
        ImGui::RadioButton("The free place nearest to what is there", &place_, 0);
        Hint("In the city's area: next to the city, with a gap you can bridge with a road, its height matched to the streets. In an empty area: in the middle, and further maps beside the first.");
        ImGui::RadioButton("At these coordinates", &place_, 2);
        if (place_ == 2) {
            ImGui::SetNextItemWidth(font * 18.0f);
            ImGui::InputFloat3("X, Y, height", where_, "%.1f");
            ImGui::TextDisabled("Keep it off the city: where the two overlap, the city's ground stays in force.");
        }
        ImGui::TreePop();
    }
    DrawMaps();
}

void TrackTools::DrawRunning() {
    float progress = 0.0f;
    std::wstring text;
    if (work_) {
        std::lock_guard<std::mutex> lock(work_->mutex);
        progress = work_->progress;
        text = work_->text;
    }
    ImGui::PushFont(ImGuiLayer::BoldFont());
    ImGui::TextUnformatted("Adding the maps...");
    ImGui::PopFont();
    ImGui::Spacing();
    char percent[16];
    std::snprintf(percent, sizeof(percent), "%d%%", (int)(progress * 100.0f));
    ImGui::ProgressBar(progress, ImVec2(-FLT_MIN, ImGui::GetFrameHeight()), percent);
    ImGui::TextWrapped("%s", Utf8(text).c_str());
    ImGui::Spacing();
    ImGui::TextDisabled("You can leave this open and do something else. Nothing changes in the game until it is finished.");
    ImGui::Spacing();
    const bool stopping = work_ && work_->stop;
    ImGui::BeginDisabled(stopping);
    if (ImGui::Button(stopping ? "Stopping..." : ICON_PH_STOP "  Stop", ImVec2(ImGui::GetFontSize() * 9.0f, 0)) && work_) work_->stop = true;
    ImGui::EndDisabled();
}

void TrackTools::DrawResult() {
    if (!error_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, kBad);
        ImGui::PushFont(ImGuiLayer::BoldFont());
        ImGui::TextUnformatted(ICON_PH_X_CIRCLE "  The maps were not added");
        ImGui::PopFont();
        ImGui::PopStyleColor();
        ImGui::TextWrapped("%s", Utf8(error_).c_str());
        ImGui::TextDisabled("Your game's own files were not changed.");
        ImGui::Spacing();
        if (MainButton(ICON_PH_ARROW_COUNTER_CLOCKWISE "  Back", -FLT_MIN)) page_ = Page::Choose;
        return;
    }
    ImGui::PushStyleColor(ImGuiCol_Text, kGood);
    ImGui::PushFont(ImGuiLayer::BoldFont());
    ImGui::TextUnformatted(ICON_PH_CHECK_CIRCLE "  Done! The maps are in the game");
    ImGui::PopFont();
    ImGui::PopStyleColor();
    ImGui::Spacing();
    const auto line = [](const char* icon, const std::string& text) {
        ImGui::TextDisabled("%s", icon);
        ImGui::SameLine();
        ImGui::TextWrapped("%s", text.c_str());
    };
    char text[256];
    if (report_.files == 1) std::snprintf(text, sizeof(text), "1 map from 1 file");
    else if (report_.tracks == 1) std::snprintf(text, sizeof(text), "1 map from %zu files", report_.files);
    else std::snprintf(text, sizeof(text), "%zu maps from %zu files", report_.tracks, report_.files);
    line(ICON_PH_MAP_TRIFOLD, text);
    std::snprintf(text, sizeof(text), "%zu vertices in %zu models; the largest has %zu (the limit is 65000)", report_.writtenVertices,
                  report_.models, report_.largestModel);
    line(ICON_PH_POLYGON, text);
    if (report_.oversized) {
        std::snprintf(text, sizeof(text), "%zu parts were over the limit and were split by themselves, with nothing lost", report_.oversized);
        line(ICON_PH_CHECK_CIRCLE, text);
    }
    std::snprintf(text, sizeof(text), "%zu streaming zones set up: the maps load as you drive, with no loading screen", report_.zones);
    line(ICON_PH_ROAD_HORIZON, text);
    if (report_.meshRatio < 0.99f) {
        std::snprintf(text, sizeof(text), "To fit the memory, %.0f%% of the triangles were kept and textures are at most %u pixels", report_.meshRatio * 100.0f, report_.textureLimit);
        line(ICON_PH_INFO, text);
    }
    for (const std::wstring& warning : report_.warnings) {
        ImGui::PushStyleColor(ImGuiCol_Text, kWarn);
        ImGui::TextWrapped(ICON_PH_WARNING "  %s", Utf8(warning).c_str());
        ImGui::PopStyleColor();
    }
    ImGui::Spacing();
    ImGui::TextWrapped("What now? Look around with the right mouse button held and W A S D. To drive there, move the view over the road and press \"Launch game\" at the top: your car starts where the view is, or at the start point if you put one down (Start menu).");
    ImGui::Spacing();
    if (MainButton(ICON_PH_CHECK_CIRCLE "  Close and look at it", -FLT_MIN)) open_ = false;
    if (ImGui::Button(ICON_PH_FILE_PLUS "  Add more maps", ImVec2(-FLT_MIN, 0))) page_ = Page::Choose;
    DrawMaps();
}

void TrackTools::DrawMaps() {
    if (maps_.empty()) return;
    ImGui::Spacing();
    char title[64];
    std::snprintf(title, sizeof(title), "Maps in the game (%zu)###maps", maps_.size());
    ImGui::SeparatorText(title);
    const float rows = std::min((float)maps_.size(), 5.0f);
    if (!ImGui::BeginTable("##maps", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit,
                           ImVec2(0, rows * (ImGui::GetFrameHeight() + 8.0f) + 4.0f)))
        return;
    ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("go");
    ImGui::TableSetupColumn("remove");
    for (size_t k = 0; k < maps_.size(); ++k) {
        ImGui::PushID((int)k);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::Text(ICON_PH_FLAG_CHECKERED "  %s", maps_[k].name.c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("%.1f x %.1f km", (maps_[k].maxX - maps_[k].minX) / 1000.0f, (maps_[k].maxY - maps_[k].minY) / 1000.0f);
        ImGui::TableNextColumn();
        if (ImGui::Button(ICON_PH_NAVIGATION_ARROW "  Go there")) { laterIndex_ = k; later_ = Later::GoTo; }
        ImGui::TableNextColumn();
        if (ImGui::Button(ICON_PH_TRASH "  Remove")) { laterIndex_ = k; later_ = Later::Remove; }
        ImGui::PopID();
    }
    ImGui::EndTable();
}
