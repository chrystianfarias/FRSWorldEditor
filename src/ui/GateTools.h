#pragma once

#include "core/Math.h"
#include "nfs/Gates.h"
#include "ui/EditorExtension.h"
#include "ui/UndoRegistry.h"
#include "ui/Viewport.h"

#include <windows.h>

#include <functional>
#include <string>
#include <vector>

namespace nfs { class World; }

struct GateToolsHost {
    HWND      window = nullptr;
    HMENU     menu = nullptr;
    Viewport* viewport = nullptr;
    std::function<nfs::World*()> world;
    std::function<std::wstring()> gameFolder;
    std::function<void(const std::wstring&)> status;
    std::function<void()> menuChecks;
    std::function<bool(int x, int y, Vec3&)> groundAt;
    std::function<bool()> activateTool;
};

// Travel gates (nfs/Gates.h): World > Travel Gates.
//
// A gate has two ends. Drive into one in the game and the car comes out of
// the other at the same speed, with no menu and no loading screen. What is
// brought into an area -- a region of the game, an Assetto Corsa map -- can get
// its gates by itself (io/GateAuto.h; off until asked for); here they are listed,
// moved, renamed and taken out, and new ones put down: click on the ground and
// drag the way the car should come out, first for one end, then the other.
class GateTools : public EditorExtension, public ViewportTool, public UndoParticipant {
public:
    explicit GateTools(GateToolsHost host) : host_(std::move(host)) {}
    ~GateTools() override { undo::Unregister(this); }

    static constexpr int kOpenCommand = 45341, kNewCommand = 45342;

    void Open() { open_ = raise_ = true; }
    size_t Count() const { return file_.gates.size(); }
    // The steps made after `stamp` go: a larger step takes them back itself.
    void ForgetSince(u64 stamp) {
        while (!undo_.empty() && undo_.back().stamp > stamp) undo_.pop_back();
    }

    // ---- EditorExtension
    void OnCreate() override;
    bool OnCommand(int id) override;
    void UpdateMenuChecks(HMENU menu) override;
    void OnRegionLoaded() override;
    void OnRegionClosed() override;
    void DrawHud(float x, float y, float width, float height) override;
    bool ToolActive() const override { return tool_ != Tool::None; }
    void CloseTools() override { tool_ = Tool::None; dragging_ = false; }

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

private:
    enum class Tool { None, NewA, NewB, MoveA, MoveB };

    nfs::World* World() const { return host_.world ? host_.world() : nullptr; }
    std::wstring Game() const { return host_.gameFolder ? host_.gameFolder() : L""; }
    void Status(const std::wstring& text) const { if (host_.status) host_.status(text); }

    void StartTool(Tool tool);
    void StopTool();
    void Put(const Vec3& at, float heading);
    void Remember();
    bool Write();
    void GoTo(const nfs::GateEnd& end);
    void Remove(size_t index);
    // A gate to another area writes the way back into that area's file, and
    // keeps it with this end as it moves.
    void WriteOther(const nfs::Gate& gate, const nfs::Gate* before, bool gone);
    void Sync(bool makeMissing);

    bool Project(const Vec3& point, float& sx, float& sy) const;
    void DrawEnd(const nfs::GateEnd& end, unsigned colour, const std::string& label) const;
    void DrawWindow(float x, float y, float width, float height);

    GateToolsHost host_;
    std::wstring region_;
    nfs::GateFile file_;
    bool open_ = false, raise_ = false;
    int  selected_ = -1;

    Tool tool_ = Tool::None;
    nfs::Gate fresh_;                    // the one being put down
    std::vector<std::wstring> areas_;    // where a new one may lead besides this area
    int  toArea_ = 0;                    // 0 this one
    bool dragging_ = false, hover_ = false;
    Vec3 dragFrom_, dragTo_, hoverAt_;
    std::string note_;
    int waiting_ = 0;                    // what was added and has no gate

    struct UndoStep { u64 stamp = 0; std::wstring region; nfs::GateFile file; std::vector<std::pair<std::wstring, nfs::GateFile>> others; };
    void Keep(UndoStep step);
    std::vector<UndoStep> undo_;
};
