#pragma once
// The minimap editor: World > Minimap of the Region.
//
// For a region the editor made: draws the picture the game shows as the
// minimap (io/Minimap.h) from the region's own roads and ground, lets it be
// framed on a preview -- drag to move it, the wheel to zoom -- and coloured
// from a few sets or by hand, and writes it with its place in the world into
// the models folder (io/TrackMap.h). Ctrl+Z puts the map before it back.

#include "io/Minimap.h"
#include "io/TrackMap.h"
#include "ui/EditorExtension.h"
#include "ui/UndoRegistry.h"

#include <windows.h>
#include <d3d9.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace nfs { class World; }

struct MinimapToolsHost {
    HWND  window = nullptr;
    HMENU menu = nullptr;
    std::function<nfs::World*()> world;
    std::function<std::wstring()> gameFolder;
    std::function<void(const std::wstring&)> status;
    std::function<void()> menuChecks;
    std::function<IDirect3DDevice9*()> device;
    std::function<bool()> gameRunning;
};

class MinimapTools : public EditorExtension, public UndoParticipant {
public:
    explicit MinimapTools(MinimapToolsHost host) : host_(std::move(host)) {}
    ~MinimapTools() override;

    static constexpr int kOpenCommand = 45341;

    void Open();
    bool Shown() const { return open_; }

    void OnCreate() override;
    bool OnCommand(int id) override;
    void UpdateMenuChecks(HMENU menu) override;
    void OnRegionLoaded() override;
    void OnRegionClosed() override;
    void DrawHud(float x, float y, float width, float height) override;

    // ---- UndoParticipant
    u64 LatestUndoStamp() const override { return undo_.empty() ? 0 : undo_.back().stamp; }
    bool UndoLatest() override;

private:
    void Reload();
    void LoadSettings();
    void SaveSettings() const;
    void Changed() { dirty_ = true; changedAt_ = ::GetTickCount64(); }
    void StartRender();
    void UploadPreview();
    void ReleasePreview();
    void Apply();
    void FitToGround();
    std::wstring Game() const { return host_.gameFolder ? host_.gameFolder() : L""; }
    void Status(const std::wstring& text) const { if (host_.status) host_.status(text); }

    MinimapToolsHost host_;
    bool open_ = false;
    std::wstring region_;
    bool supported_ = false;              // an area the editor made
    std::shared_ptr<const minimap::Ground> ground_;
    u16 track_ = 0;
    std::string label_;
    io::TrackMapFrame frame_;
    minimap::Style style_;
    int preset_ = 0;
    std::wstring note_;

    bool dirty_ = true;
    unsigned long long changedAt_ = 0;
    std::thread worker_;
    std::atomic<bool> working_{ false };
    std::mutex resultMutex_;
    std::vector<u32> result_;
    bool resultReady_ = false;
    IDirect3DTexture9* preview_ = nullptr;
    bool panning_ = false;

    // What a write replaced: the picture's file and the region's record.
    struct UndoStep { u64 stamp; std::vector<u8> map, trackInfo; };
    std::vector<UndoStep> undo_;         // of the open region
};
