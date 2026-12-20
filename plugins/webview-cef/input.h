#pragma once
#include "include/cef_browser.h"
#include "wire.h"

namespace input {
#if defined(OS_MAC)
inline int mac_code(int vk) {
    switch (vk) {
        case 8: return 51;
        case 9: return 48;
        case 13: return 36;
        case 27: return 53;
        case 33: return 116;
        case 34: return 121;
        case 35: return 119;
        case 36: return 115;
        case 37: return 123;
        case 38: return 126;
        case 39: return 124;
        case 40: return 125;
        case 46: return 117;
        default: return 0;
    }
}
#endif

inline void key(CefRefPtr<CefBrowserHost> host, const std::string& data) {
    CefKeyEvent event;
    bool up = wire::number(data, 5) != 0;
    event.type = up ? KEYEVENT_KEYUP : KEYEVENT_RAWKEYDOWN;
    int vk = wire::number(data, 1);
    event.windows_key_code = vk;
#if defined(OS_MAC)
    event.native_key_code = mac_code(vk);
#endif
    int mods = wire::number(data, 9);
    if (mods & 1) event.modifiers |= EVENTFLAG_SHIFT_DOWN;
    if (mods & 2) event.modifiers |= EVENTFLAG_CONTROL_DOWN;
    if (mods & 4) event.modifiers |= EVENTFLAG_ALT_DOWN;
    if (mods & 8) event.modifiers |= EVENTFLAG_COMMAND_DOWN;
    event.focus_on_editable_field = true;
    if (vk == 8 || vk == 9 || vk == 13) event.character = event.unmodified_character = vk;
    host->SendKeyEvent(event);
    if (!up && vk == 13) {
        event.type = KEYEVENT_CHAR;
        host->SendKeyEvent(event);
    }
}

inline void compose(CefRefPtr<CefBrowserHost> host, const CefString& text) {
    if (text.empty()) {
        host->ImeCancelComposition();
        return;
    }
    CefCompositionUnderline underline;
    underline.range = CefRange(0, text.length());
    underline.color = 0xff303030;
    host->ImeSetComposition(text, {underline}, CefRange::InvalidRange(),
                            CefRange(text.length(), text.length()));
}
}  // namespace input
