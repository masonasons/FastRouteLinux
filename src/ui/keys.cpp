#include "ui/common.h"
#include "platform/vkeys.h"

// ---------------------------------------------------------------------------
// wxWidgets key codes to and from FastRoute's own key numbers
//
// FastRoute stores a key as the Windows virtual-key code it would have been
// (platform/vkeys.h), so that a document carried between the two builds keeps
// every binding. Letters and digits are their own upper case ASCII values in
// both schemes; everything else goes through the table below.
//
// The numeric keypad with Num Lock off reports Insert, End and so on, exactly
// as it does on Windows, where the keypad's 1 with Num Lock off simply is
// VK_END. So those map onto the ordinary editing keys rather than the digits.
// ---------------------------------------------------------------------------

namespace {

struct Pair { int wx; int vk; };

const Pair kPairs[] = {
    { WXK_BACK, VK_BACK }, { WXK_TAB, VK_TAB }, { WXK_RETURN, VK_RETURN },
    { WXK_ESCAPE, VK_ESCAPE }, { WXK_SPACE, VK_SPACE },
    { WXK_SHIFT, VK_SHIFT }, { WXK_CONTROL, VK_CONTROL }, { WXK_ALT, VK_MENU },
    { WXK_PAUSE, VK_PAUSE }, { WXK_CAPITAL, VK_CAPITAL },
    { WXK_PAGEUP, VK_PRIOR }, { WXK_PAGEDOWN, VK_NEXT },
    { WXK_END, VK_END }, { WXK_HOME, VK_HOME },
    { WXK_LEFT, VK_LEFT }, { WXK_UP, VK_UP }, { WXK_RIGHT, VK_RIGHT }, { WXK_DOWN, VK_DOWN },
    { WXK_SNAPSHOT, VK_SNAPSHOT }, { WXK_PRINT, VK_SNAPSHOT },
    { WXK_INSERT, VK_INSERT }, { WXK_DELETE, VK_DELETE },
    { WXK_WINDOWS_LEFT, VK_LWIN }, { WXK_WINDOWS_RIGHT, VK_RWIN },
    { WXK_WINDOWS_MENU, VK_APPS }, { WXK_MENU, VK_APPS },
    { WXK_NUMPAD0, VK_NUMPAD0 }, { WXK_NUMPAD1, VK_NUMPAD1 }, { WXK_NUMPAD2, VK_NUMPAD2 },
    { WXK_NUMPAD3, VK_NUMPAD3 }, { WXK_NUMPAD4, VK_NUMPAD4 }, { WXK_NUMPAD5, VK_NUMPAD5 },
    { WXK_NUMPAD6, VK_NUMPAD6 }, { WXK_NUMPAD7, VK_NUMPAD7 }, { WXK_NUMPAD8, VK_NUMPAD8 },
    { WXK_NUMPAD9, VK_NUMPAD9 },
    { WXK_NUMPAD_MULTIPLY, VK_MULTIPLY }, { WXK_MULTIPLY, VK_MULTIPLY },
    { WXK_NUMPAD_ADD, VK_ADD }, { WXK_ADD, VK_ADD },
    { WXK_NUMPAD_SEPARATOR, VK_SEPARATOR }, { WXK_SEPARATOR, VK_SEPARATOR },
    { WXK_NUMPAD_SUBTRACT, VK_SUBTRACT }, { WXK_SUBTRACT, VK_SUBTRACT },
    { WXK_NUMPAD_DECIMAL, VK_DECIMAL }, { WXK_DECIMAL, VK_DECIMAL },
    { WXK_NUMPAD_DIVIDE, VK_DIVIDE }, { WXK_DIVIDE, VK_DIVIDE },
    { WXK_NUMPAD_ENTER, VK_RETURN }, { WXK_NUMPAD_SPACE, VK_SPACE },
    { WXK_NUMPAD_TAB, VK_TAB },
    { WXK_NUMPAD_INSERT, VK_INSERT }, { WXK_NUMPAD_DELETE, VK_DELETE },
    { WXK_NUMPAD_HOME, VK_HOME }, { WXK_NUMPAD_END, VK_END },
    { WXK_NUMPAD_PAGEUP, VK_PRIOR }, { WXK_NUMPAD_PAGEDOWN, VK_NEXT },
    { WXK_NUMPAD_LEFT, VK_LEFT }, { WXK_NUMPAD_RIGHT, VK_RIGHT },
    { WXK_NUMPAD_UP, VK_UP }, { WXK_NUMPAD_DOWN, VK_DOWN },
    { WXK_NUMLOCK, VK_NUMLOCK }, { WXK_SCROLL, VK_SCROLL },
    { WXK_BROWSER_BACK, VK_BROWSER_BACK }, { WXK_BROWSER_FORWARD, VK_BROWSER_FORWARD },
    { WXK_BROWSER_REFRESH, VK_BROWSER_REFRESH }, { WXK_BROWSER_STOP, VK_BROWSER_STOP },
    { WXK_BROWSER_SEARCH, VK_BROWSER_SEARCH }, { WXK_BROWSER_FAVORITES, VK_BROWSER_FAVORITES },
    { WXK_BROWSER_HOME, VK_BROWSER_HOME },
    { WXK_VOLUME_MUTE, VK_VOLUME_MUTE }, { WXK_VOLUME_DOWN, VK_VOLUME_DOWN },
    { WXK_VOLUME_UP, VK_VOLUME_UP },
    { WXK_MEDIA_NEXT_TRACK, VK_MEDIA_NEXT_TRACK }, { WXK_MEDIA_PREV_TRACK, VK_MEDIA_PREV_TRACK },
    { WXK_MEDIA_STOP, VK_MEDIA_STOP }, { WXK_MEDIA_PLAY_PAUSE, VK_MEDIA_PLAY_PAUSE },
    // Punctuation, by the US layout's unshifted character, which is what the
    // Windows OEM codes are named after. The shifted characters come after,
    // so that a key reported shifted still finds its key.
    { ';', VK_OEM_1 }, { '=', VK_OEM_PLUS }, { ',', VK_OEM_COMMA }, { '-', VK_OEM_MINUS },
    { '.', VK_OEM_PERIOD }, { '/', VK_OEM_2 }, { '`', VK_OEM_3 }, { '[', VK_OEM_4 },
    { '\\', VK_OEM_5 }, { ']', VK_OEM_6 }, { '\'', VK_OEM_7 },
    { ':', VK_OEM_1 }, { '+', VK_OEM_PLUS }, { '<', VK_OEM_COMMA }, { '_', VK_OEM_MINUS },
    { '>', VK_OEM_PERIOD }, { '?', VK_OEM_2 }, { '~', VK_OEM_3 }, { '{', VK_OEM_4 },
    { '|', VK_OEM_5 }, { '}', VK_OEM_6 }, { '"', VK_OEM_7 },
};

}   // namespace

int VkFromWxKey(int k)
{
    if (k >= 'A' && k <= 'Z') return k;
    if (k >= 'a' && k <= 'z') return k - 'a' + 'A';
    if (k >= '0' && k <= '9') return k;
    if (k >= WXK_F1 && k <= WXK_F24) return VK_F1 + (k - WXK_F1);
    for (const Pair& p : kPairs)
        if (p.wx == k) return p.vk;
    return 0;
}

int WxKeyFromVk(int vk)
{
    if (vk >= 'A' && vk <= 'Z') return vk;
    if (vk >= '0' && vk <= '9') return vk;
    if (vk >= VK_F1 && vk <= VK_F24) return WXK_F1 + (vk - VK_F1);
    // The first pair naming it, which is the plain key rather than the keypad
    // or the shifted character.
    for (const Pair& p : kPairs)
        if (p.vk == vk) return p.wx;
    return 0;
}
