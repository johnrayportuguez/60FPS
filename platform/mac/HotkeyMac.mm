// Global Ctrl+Option+F hotkey via Carbon RegisterEventHotKey: works on macOS 10.15+ and,
// unlike event taps, needs no Accessibility permission.

#import <Carbon/Carbon.h>

#include "Engine.h"

namespace sixtyfps {

class HotkeyMac final : public GlobalHotkey {
public:
    ~HotkeyMac() override
    {
        if (ref_)
            UnregisterEventHotKey(ref_);
        if (handler_)
            RemoveEventHandler(handler_);
    }

    bool registerToggle(std::function<void()> callback) override
    {
        callback_ = std::move(callback);
        EventTypeSpec spec = {kEventClassKeyboard, kEventHotKeyPressed};
        if (InstallApplicationEventHandler(&HotkeyMac::onEvent, 1, &spec, this, &handler_) != noErr)
            return false;
        EventHotKeyID hkid = {'SFPS', 1};
        return RegisterEventHotKey(kVK_ANSI_F, controlKey | optionKey, hkid, GetApplicationEventTarget(), 0, &ref_) == noErr;
    }

    std::string description() const override { return "⌃⌥F"; }

private:
    static OSStatus onEvent(EventHandlerCallRef, EventRef, void* self)
    {
        auto* h = static_cast<HotkeyMac*>(self);
        if (h->callback_)
            h->callback_(); // Carbon delivers application events on the main thread
        return noErr;
    }

    std::function<void()> callback_;
    EventHotKeyRef ref_ = nullptr;
    EventHandlerRef handler_ = nullptr;
};

std::unique_ptr<GlobalHotkey> GlobalHotkey::Create() { return std::make_unique<HotkeyMac>(); }

} // namespace sixtyfps
