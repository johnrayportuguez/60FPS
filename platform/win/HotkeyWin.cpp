// Global hotkey (Ctrl+Alt+F) via RegisterHotKey on a message-only window owned by the main
// thread, so WM_HOTKEY is dispatched by the app's (Qt's) event loop on the main thread.
#include <windows.h>

#include "Engine.h"

namespace sixtyfps {

namespace {

class HotkeyWin final : public GlobalHotkey {
public:
    ~HotkeyWin() override
    {
        if (hwnd_) {
            UnregisterHotKey(hwnd_, kId);
            DestroyWindow(hwnd_);
        }
    }

    bool registerToggle(std::function<void()> callback) override
    {
        callback_ = std::move(callback);
        if (!hwnd_) {
            WNDCLASSW wc{};
            wc.lpfnWndProc = &HotkeyWin::Proc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"SixtyFPSHotkey";
            RegisterClassW(&wc);
            hwnd_ = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
            if (!hwnd_)
                return false;
            SetWindowLongPtrW(hwnd_, GWLP_USERDATA, (LONG_PTR)this);
        }
        return RegisterHotKey(hwnd_, kId, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'F') != 0;
    }

    std::string description() const override { return "Ctrl+Alt+F"; }

private:
    static LRESULT CALLBACK Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
    {
        if (msg == WM_HOTKEY && wp == kId) {
            auto* self = reinterpret_cast<HotkeyWin*>(GetWindowLongPtrW(h, GWLP_USERDATA));
            if (self && self->callback_)
                self->callback_();
            return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }

    static constexpr int kId = 0x6F60;
    HWND hwnd_ = nullptr;
    std::function<void()> callback_;
};

} // namespace

std::unique_ptr<GlobalHotkey> GlobalHotkey::Create()
{
    return std::make_unique<HotkeyWin>();
}

} // namespace sixtyfps
