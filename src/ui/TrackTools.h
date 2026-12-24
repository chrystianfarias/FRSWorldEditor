#pragma once

#include "io/TrackImport.h"
#include "ui/EditorExtension.h"
#include "ui/UndoRegistry.h"
#include "ui/Viewport.h"

#include <windows.h>

#include <functional>
#include <string>
#include <vector>

namespace nfs { class World; }

struct TrackToolsHost {
    HWND      window = nullptr;
    HMENU     menu = nullptr;
    Viewport* viewport = nullptr;
    std::function<nfs::World*()> world;
    std::function<std::wstring()> gameFolder;
    std::function<void(const std::wstring&)> status;
    std::function<bool()> confirmUnsaved;                       // before the region opens again
    std::function<void(const std::wstring&)> reopenRegion;
    std::function<void()> chooseGame;                           // the setup
    std::function<bool()> gameRunning;
};

// Assetto Corsa tracks brought into the game (io/TrackImport.h), for someone
// who has never done it: one window that takes the files -- picked, a whole
// folder, or dropped on the editor -- lists them, and has one button. All that
// can be set is behind "More settings", and right without being touched.
//
// The import runs on a thread of its own with the window showing how far it
// is; the region opens again by itself, the camera on the new track. The maps
// that are in are listed below, to go to and to take out.
class TrackTools : public EditorExtension, public UndoParticipant {
public:
    explicit TrackTools(TrackToolsHost host) : host_(std::move(host)) {}
    ~TrackTools() override;

    static constexpr int kAddCommand = 45351;

    void OnCreate() override;
    bool OnCommand(int id) override;
    void OnRegionLoaded() override;
    void OnRegionClosed() override { maps_.clear(); }
    void DrawHud(float x, float y, float width, float height) override;
    void Tick(float deltaSeconds) override;

    // Files dropped on the editor. True when there was a .kn5 among them, or
    // a folder with one in it.
    bool Dropped(const std::vector<std::wstring>& paths);
    void Open();
    bool Busy() const { return running_; }
    bool Shown() const { return open_; }
    size_t MapCount() const { return maps_.size(); }

    // ---- UndoParticipant: Ctrl+Z takes the last import out again, and puts
    // a removed map back
    u64 LatestUndoStamp() const override { return undo_.empty() ? 0 : undo_.back().stamp; }
    bool UndoLatest() override;

private:
    struct File { std::wstring path; std::wstring name, folder; unsigned long long size = 0; bool on = true; bool otherLayout = false; };
    struct Work;

    nfs::World* World() const { return host_.world ? host_.world() : nullptr; }
    std::wstring Game() const { return host_.gameFolder ? host_.gameFolder() : L""; }
    void Status(const std::wstring& text) const { if (host_.status) host_.status(text); }
    // The regions there are, with the names of those the editor made.
    void ListAreas();
    void MakeArea();                 // a new empty one, opened, the maps into it
    void PickFiles();
    void PickFolder();
    void AddFiles(const std::vector<std::wstring>& paths);
    void Start();
    void Finish();
    void Remove(size_t index);
    void GoTo(const io::ImportedTrack& map);
    // Why nothing can be brought in now, or empty.
    std::wstring Obstacle() const;
    void ApplyMemoryPatch();         // the 4 GB patch, once agreed to

    void DrawChoose();
    void DrawRunning();
    void DrawResult();
    void DrawMaps();

    TrackToolsHost host_;
    bool open_ = false;
    bool raise_ = false;
    enum class Page { Choose, Running, Result } page_ = Page::Choose;
    std::vector<File> files_;
    std::vector<io::ImportedTrack> maps_;
    io::TrackOptions options_;
    struct Area { std::wstring region; std::string label; };
    std::vector<Area> areas_;
    int  target_ = 0;                // 0 the open region, 1 a new empty area
    char areaName_[32] = {};
    std::wstring startIn_;           // the area being made: the import starts once it is open
    std::wstring openNext_;
    int  place_ = 0;                 // 0 by itself, 1 at the view, 2 by numbers
    int  quality_ = 1;
    float where_[3] = {};

    Work* work_ = nullptr;
    bool running_ = false;
    io::TrackReport report_;
    std::wstring error_;
    size_t firstNew_ = 0;            // of maps_, after an import

    // What the message loop does after the frame: a dialog inside one would
    // draw the next frame within it.
    enum class Later { None, Files, Folder, Start, Remove, GoTo, OpenArea, MemoryPatch } later_ = Later::None;
    size_t laterIndex_ = 0;
    int goToAfter_ = -1;

    struct UndoStep { u64 stamp = 0; std::vector<std::string> names; std::wstring region; bool removal = false; io::RemovedTrack removed; };
    std::vector<UndoStep> undo_;

    // Of the game's memory, read once a second while the window is open.
    unsigned long long memoryAt_ = 0;
    bool memoryReadable_ = false, memoryLarge_ = false;
    unsigned pool_ = 0;
};
