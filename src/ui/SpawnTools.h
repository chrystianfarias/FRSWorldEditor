#pragma once

#include "core/Math.h"
#include "nfs/CustomRegions.h"
#include "ui/EditorExtension.h"
#include "ui/UndoRegistry.h"
#include "ui/Viewport.h"

#include <windows.h>

#include <functional>
#include <string>
#include <vector>

namespace nfs { class World; }

struct SpawnToolsHost {
    HWND      window = nullptr;
    HMENU     menu = nullptr;
    Viewport* viewport = nullptr;
    std::function<nfs::World*()> world;
    std::function<std::wstring()> gameFolder;
    std::function<void(const std::wstring&)> status;
    std::function<void()> menuChecks;
    // The ground under a pixel of the view (client coordinates), and under its middle.
    std::function<bool(int x, int y, Vec3&)> groundAt;
    std::function<bool(Vec3&)> viewCentre;
    // The tool takes the view's mouse while it is on (MainWindow::ActivateViewportTool).
    std::function<bool()> activateTool;
};

// The car's start point, put down by hand (nfs::SpawnPoint).
//
// Start > Put the Start Point Down: click on the road where the car should
// stand and, holding the button, drag the way it should face; let go to keep
// it. Start Point Here does the same at the middle of the view, facing the way
// the camera looks. The point is drawn as an arrow wherever it is on screen,
// and it is used by:
//   - Fast Test, which starts there (Shift: from the view instead), and
//   - Launch Game, which puts the car there -- both only while Start > Launch
//     Game and Fast Test Start There is ticked; without it, from the view,
//   - a region the editor made, whose start grid in the game moves there
//     (Quick Race > Free Run starts on it too).
class SpawnTools : public EditorExtension, public ViewportTool, public UndoParticipant {
public:
    explicit SpawnTools(SpawnToolsHost host) : host_(std::move(host)) {}
    ~SpawnTools() override { undo::Unregister(this); }

    static constexpr int kPlaceCommand = 45321, kHereCommand = 45322, kGoCommand = 45323, kClearCommand = 45324, kUseCommand = 45325;

    // The open region's start point, when one was put down and is to be used.
    bool InUse(nfs::SpawnPoint& out) const { if (has_ && use_) out = spawn_; return has_ && use_; }
    bool Placing() const { return placing_; }

    // ---- EditorExtension
    void OnCreate() override;
    bool OnCommand(int id) override;
    void UpdateMenuChecks(HMENU menu) override;
    void OnRegionLoaded() override;
    void OnRegionClosed() override { has_ = false; placing_ = false; dragging_ = false; region_.clear(); undo_.clear(); }
    void DrawHud(float x, float y, float width, float height) override;
    bool ToolActive() const override { return placing_; }
    void CloseTools() override { placing_ = false; dragging_ = false; }

    // ---- ViewportTool
    bool MouseDown(int x, int y, WPARAM keys) override;
    void MouseMove(int x, int y) override;
    bool MouseUp(int x, int y, WPARAM keys) override;
    bool DraggingPointer() const override { return dragging_; }
    void CancelPointerDrag() override { dragging_ = false; }
    bool KeyDown(WPARAM key, bool repeat) override;

    // ---- UndoParticipant
    u64 LatestUndoStamp() const override { return undo_.empty() ? 0 : undo_.back().stamp; }
    bool UndoLatest() override;

    void StartPlacing();
    void PlaceAtView();
    void GoTo();
    void Clear();

private:
    void Keep(const Vec3& at, float headingDegrees);
    // Makes `spawn` (or none) the region's point: file, start grid, menu.
    bool Store(bool has, const nfs::SpawnPoint& spawn);
    std::wstring Game() const { return host_.gameFolder ? host_.gameFolder() : L""; }
    void Status(const std::wstring& text) const { if (host_.status) host_.status(text); }
    // A world point on the view's client area; false when it is behind the camera.
    bool Project(const Vec3& point, float& sx, float& sy) const;

    SpawnToolsHost host_;
    std::wstring region_;
    nfs::SpawnPoint spawn_;
    bool has_ = false;
    bool use_ = true;                // Launch Game and Fast Test start at it

    struct UndoStep { u64 stamp; bool had; nfs::SpawnPoint was; };
    std::vector<UndoStep> undo_;     // of the open region

    bool placing_ = false, dragging_ = false;
    Vec3 dragFrom_{}, dragTo_{};
    bool hover_ = false;
    Vec3 hoverAt_{};
};
