#pragma once

// Platform-independent interface to the interpolation engine. The macOS implementation is
// platform/mac/EngineMac.mm; the Windows one will live in platform/win.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace sixtyfps {

struct WindowInfo {
    uint64_t id = 0;
    std::string app;
    std::string title;
    int width = 0, height = 0; // points
};

// Normal app windows that are on screen and big enough to hold video, front to back.
std::vector<WindowInfo> ListWindows();

// Screen-capture permission (macOS Screen Recording; always true on Windows).
bool HasCapturePermission();
void RequestCapturePermission(); // shows the system prompt / opens Settings on first call

enum class MotionQuality {
    Auto,        // pick from window size
    Balanced,    // 640x384 motion field
    Performance, // 480x288 motion field
};

struct EngineOptions {
    bool interpolate = true;
    MotionQuality quality = MotionQuality::Auto;
    bool legacyCapture = false; // force the pre-ScreenCaptureKit path (debug)
    bool capturable = false;    // let screenshots include the overlay (debug)
};

struct EngineStats { // counters for the period since the previous takeStats()
    int sourceFrames = 0;
    double detectedFps = 0;
    int outputFrames = 0;
    int distinctFrames = 0;
    double motionMs = 0;
    int late = 0;
    int skipped = 0;
    bool overlayVisible = false;
    bool interpolating = false;
};

class Engine {
public:
    static std::unique_ptr<Engine> Create();
    virtual ~Engine() = default;

    // Start interpolating `windowId`. Must be called on the main (UI) thread.
    virtual bool start(uint64_t windowId, const EngineOptions& options, std::string* error) = 0;
    virtual void stop() = 0;
    virtual bool running() const = 0;

    virtual void setInterpolation(bool on) = 0;
    virtual bool interpolation() const = 0;

    virtual WindowInfo target() const = 0;
    virtual std::string description() const = 0; // capture backend, resolutions
    virtual EngineStats takeStats() = 0;

    // Called on the main thread when the target window closes (the engine stops itself).
    virtual void setOnTargetClosed(std::function<void()> callback) = 0;

    // Debug: save the next 12 output frames as PNGs in `dir`.
    virtual void dumpFrames(const std::string& dir) = 0;
};

// System-wide hotkey (default Ctrl+Option+F). Callback runs on the main thread.
class GlobalHotkey {
public:
    static std::unique_ptr<GlobalHotkey> Create();
    virtual ~GlobalHotkey() = default;
    virtual bool registerToggle(std::function<void()> callback) = 0;
    virtual std::string description() const = 0;
};

} // namespace sixtyfps
