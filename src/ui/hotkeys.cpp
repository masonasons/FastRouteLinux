#include "ui/common.h"
#include "platform/vkeys.h"

#include <set>
#include <vector>

#include <glib-unix.h>
#include <X11/Xlib.h>
#include <X11/XKBlib.h>
#include <X11/keysym.h>
#include <X11/XF86keysym.h>
// Xlib defines Status as a macro, which would break Engine::Status.
#ifdef Status
#undef Status
#endif

// ---------------------------------------------------------------------------
// Global hotkeys
//
// Windows has RegisterHotKey. X11 has passive grabs: XGrabKey on the root
// window asks the X server to send this client a key combination wherever the
// focus is, and refuses with BadAccess when another client already holds it -
// which is exactly RegisterHotKey's failure, and is reported the same way.
//
// The grabs are made on an X connection of FastRoute's own rather than GTK's,
// so nothing here can get between GTK and its events. Its socket is watched
// from the main loop, so a key arrives on the UI thread like any other event
// and nothing needs a lock.
//
// A grab is of one exact modifier state. Num Lock and Caps Lock are modifiers
// to X, so every combination is grabbed four times - with neither, with each,
// and with both - or a hotkey would stop working whenever Num Lock was on.
//
// The screen reader grabs keys too (its own modifier, and a few combinations
// with it), so a hotkey that is refused is often refused because of it.
// ---------------------------------------------------------------------------

namespace {

Display* g_dpy = nullptr;
Window   g_root = 0;
guint    g_watch = 0;
unsigned g_numLockMask = 0;
const unsigned kModMask = ControlMask | ShiftMask | Mod1Mask | Mod4Mask;

// What a combination is to X: one physical key, and the modifiers held.
struct Combo
{
    KeyCode code = 0;
    unsigned mods = 0;
    bool operator==(const Combo& o) const { return code == o.code && mods == o.mods; }
};

bool  g_hotkeyLive = false;
Combo g_appCombo;

// Every hotkey but the show/hide one is rebuilt whenever the document changes,
// so a binding is never left pointing at a block that has moved or gone.
struct Binding
{
    Combo combo;
    int sessionId = 0;
    int blockIndex = -1;   // -1: the binding is the session's own run toggle
    int action = -1;       // -1: enable and disable the block, rather than act
};
std::vector<Binding> g_bindings;

// The window scoped keys, which are never grabbed. They are matched against
// key presses in the application's event filter instead, so they only mean
// anything while a FastRoute window is in front and are invisible to every
// other program.
struct WindowBinding
{
    int mods = 0;
    int vk = 0;
    int sessionId = 0;
    int blockIndex = -1;
    int action = -1;
};
std::vector<WindowBinding> g_windowBindings;

// Keys being held, so that holding one acts once rather than repeating: the
// same as MOD_NOREPEAT gives the Windows build's global ones.
std::set<KeyCode> g_downX;
std::set<int> g_downVk;

// ---------------------------------------------------------------------------
// X errors
//
// Xlib reports errors through one handler for the whole process, and GTK has
// its own. Ours is put in only around our own grabs, catches the errors on our
// own connection and hands everything else to whatever was there before.
// ---------------------------------------------------------------------------

XErrorHandler g_prevHandler = nullptr;
int g_trapped = 0;

int OnXError(Display* d, XErrorEvent* e)
{
    if (d == g_dpy)
    {
        if (!g_trapped) g_trapped = e->error_code;
        return 0;
    }
    return g_prevHandler ? g_prevHandler(d, e) : 0;
}

void TrapBegin()
{
    g_trapped = 0;
    g_prevHandler = XSetErrorHandler(OnXError);
}

int TrapEnd()
{
    XSync(g_dpy, False);
    XSetErrorHandler(g_prevHandler);
    g_prevHandler = nullptr;
    return g_trapped;
}

// ---------------------------------------------------------------------------
// Keys
// ---------------------------------------------------------------------------

KeySym KeysymFromVk(int vk)
{
    if (vk >= 'A' && vk <= 'Z') return XK_a + (vk - 'A');
    if (vk >= '0' && vk <= '9') return XK_0 + (vk - '0');
    if (vk >= VK_F1 && vk <= VK_F24) return XK_F1 + (vk - VK_F1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return XK_KP_0 + (vk - VK_NUMPAD0);
    switch (vk)
    {
    case VK_BACK:     return XK_BackSpace;
    case VK_TAB:      return XK_Tab;
    case VK_RETURN:   return XK_Return;
    case VK_PAUSE:    return XK_Pause;
    case VK_CAPITAL:  return XK_Caps_Lock;
    case VK_ESCAPE:   return XK_Escape;
    case VK_SPACE:    return XK_space;
    case VK_PRIOR:    return XK_Prior;
    case VK_NEXT:     return XK_Next;
    case VK_END:      return XK_End;
    case VK_HOME:     return XK_Home;
    case VK_LEFT:     return XK_Left;
    case VK_UP:       return XK_Up;
    case VK_RIGHT:    return XK_Right;
    case VK_DOWN:     return XK_Down;
    case VK_SNAPSHOT: return XK_Print;
    case VK_INSERT:   return XK_Insert;
    case VK_DELETE:   return XK_Delete;
    case VK_LWIN:     return XK_Super_L;
    case VK_RWIN:     return XK_Super_R;
    case VK_APPS:     return XK_Menu;
    case VK_MULTIPLY: return XK_KP_Multiply;
    case VK_ADD:      return XK_KP_Add;
    case VK_SEPARATOR:return XK_KP_Separator;
    case VK_SUBTRACT: return XK_KP_Subtract;
    case VK_DECIMAL:  return XK_KP_Decimal;
    case VK_DIVIDE:   return XK_KP_Divide;
    case VK_NUMLOCK:  return XK_Num_Lock;
    case VK_SCROLL:   return XK_Scroll_Lock;
    case VK_BROWSER_BACK:      return XF86XK_Back;
    case VK_BROWSER_FORWARD:   return XF86XK_Forward;
    case VK_BROWSER_REFRESH:   return XF86XK_Refresh;
    case VK_BROWSER_STOP:      return XF86XK_Stop;
    case VK_BROWSER_SEARCH:    return XF86XK_Search;
    case VK_BROWSER_FAVORITES: return XF86XK_Favorites;
    case VK_BROWSER_HOME:      return XF86XK_HomePage;
    case VK_VOLUME_MUTE:       return XF86XK_AudioMute;
    case VK_VOLUME_DOWN:       return XF86XK_AudioLowerVolume;
    case VK_VOLUME_UP:         return XF86XK_AudioRaiseVolume;
    case VK_MEDIA_NEXT_TRACK:  return XF86XK_AudioNext;
    case VK_MEDIA_PREV_TRACK:  return XF86XK_AudioPrev;
    case VK_MEDIA_STOP:        return XF86XK_AudioStop;
    case VK_MEDIA_PLAY_PAUSE:  return XF86XK_AudioPlay;
    case VK_OEM_1:      return XK_semicolon;
    case VK_OEM_PLUS:   return XK_equal;
    case VK_OEM_COMMA:  return XK_comma;
    case VK_OEM_MINUS:  return XK_minus;
    case VK_OEM_PERIOD: return XK_period;
    case VK_OEM_2:      return XK_slash;
    case VK_OEM_3:      return XK_grave;
    case VK_OEM_4:      return XK_bracketleft;
    case VK_OEM_5:      return XK_backslash;
    case VK_OEM_6:      return XK_bracketright;
    case VK_OEM_7:      return XK_apostrophe;
    }
    return NoSymbol;
}

unsigned XModsFrom(int mods)
{
    unsigned out = 0;
    if (mods & HK_CTRL)  out |= ControlMask;
    if (mods & HK_ALT)   out |= Mod1Mask;
    if (mods & HK_SHIFT) out |= ShiftMask;
    if (mods & HK_WIN)   out |= Mod4Mask;
    return out;
}

bool ComboFor(const Hotkey& h, Combo* out)
{
    if (!g_dpy) return false;
    const KeySym sym = KeysymFromVk(h.vk);
    if (sym == NoSymbol) return false;
    const KeyCode code = XKeysymToKeycode(g_dpy, sym);
    if (!code) return false;
    out->code = code;
    out->mods = XModsFrom(h.mods);
    return true;
}

// The modifier bit Num Lock is on, which varies from one keyboard map to the
// next (it is usually Mod2).
unsigned FindNumLockMask()
{
    unsigned mask = 0;
    XModifierKeymap* map = XGetModifierMapping(g_dpy);
    if (!map) return 0;
    const KeyCode nl = XKeysymToKeycode(g_dpy, XK_Num_Lock);
    for (int mod = 0; mod < 8 && nl; ++mod)
        for (int k = 0; k < map->max_keypermod; ++k)
            if (map->modifiermap[mod * map->max_keypermod + k] == nl)
                mask = 1u << mod;
    XFreeModifiermap(map);
    return mask;
}

void UngrabCombo(const Combo& c)
{
    if (!g_dpy) return;
    const unsigned extras[4] = { 0, LockMask, g_numLockMask, g_numLockMask | LockMask };
    for (unsigned e : extras) XUngrabKey(g_dpy, c.code, c.mods | e, g_root);
    XFlush(g_dpy);
}

// True when the X server let us have it. Anything less than all four lock
// states is no good - the key would work or not depending on Num Lock - so a
// partial grab is let go of again and counted as a refusal.
bool GrabCombo(const Combo& c)
{
    if (!g_dpy) return false;
    const unsigned extras[4] = { 0, LockMask, g_numLockMask, g_numLockMask | LockMask };
    TrapBegin();
    for (unsigned e : extras)
        XGrabKey(g_dpy, c.code, c.mods | e, g_root, False, GrabModeAsync, GrabModeAsync);
    if (TrapEnd() == 0) return true;

    TrapBegin();
    for (unsigned e : extras) XUngrabKey(g_dpy, c.code, c.mods | e, g_root);
    TrapEnd();
    return false;
}

// True when `h` can be registered at all; `err` says why not.
bool HotkeyUsable(const Hotkey& h, std::wstring* err)
{
    if (!h.enabled || h.vk == 0) return false;
    if (XModsFrom(h.mods) == 0)
    {
        // A hotkey with no modifier would swallow that key everywhere, in
        // every application. Refuse rather than do that to the machine.
        if (err) *err = L"A global hotkey needs at least one of Ctrl, Alt, Shift "
                        L"or Windows. Without one it would take that key away "
                        L"from every other program.";
        return false;
    }
    return true;
}

// 800 Hz for on and 400 Hz for off. It is the only feedback there is when the
// key was pressed in another application with FastRoute out of sight.
// PlayBeep returns at once and plays out of band, on the default output.
void BeepFor(bool on)
{
    PlayBeep(on ? 800 : 400, 50);
}

// Acts on a binding. False if it no longer points at anything, which can only
// happen if the document changed without the table being rebuilt.
bool FireBinding(int sessionId, int blockIndex, int action)
{
    Session* s = g_store.ById(sessionId);
    if (!s) return false;

    if (blockIndex < 0)
    {
        if (SessionRunning(s->id))
        {
            StopSession(s->id);
            BeepFor(false);
            return true;
        }
        // A failure here must not put a modal box in front of whatever the
        // user is actually doing; it goes to the error log, and the low tone
        // says the session is not running.
        std::wstring err;
        bool ok = StartSessionSilently(s->id, &err);
        if (!ok)
            LogError(FormatW(L"%s did not start: %s", s->name.c_str(),
                             err.empty() ? L"no reason given." : err.c_str()));
        BeepFor(ok);
        return true;
    }

    if ((size_t)blockIndex >= s->blocks.size()) return false;

    // An action is done to the running graph and changes nothing that is kept,
    // so it never touches the document and never saves. Pressed while the
    // session is stopped there is nothing to act on, and the low tone says so.
    if (action >= 0)
    {
        const bool ok = PerformBlockAction(s->id, blockIndex, action);
        BeepFor(ok);
        if (ok) RefreshSessionWindow(s->id);
        return true;
    }

    Block& block = s->blocks[(size_t)blockIndex];
    block.enabled = !block.enabled;
    const bool on = block.enabled;

    std::wstring err;
    if (!g_store.Save(&err)) LogError(err);
    ApplyLiveEditQuiet(s->id);
    RefreshSessionWindow(s->id);
    RefreshMainList();
    BeepFor(on);
    return true;
}

// The X time of the key that is being acted on, so that showing the window
// from a hotkey is a request the window manager will honour.
unsigned long g_keyTime = 0;

void OnGlobalKey(const XKeyEvent& ev)
{
    const Combo got{ (KeyCode)ev.keycode, ev.state & kModMask };

    if (g_hotkeyLive && got == g_appCombo)
    {
        g_keyTime = ev.time;
        ToggleTray(g_mainWnd);
        g_keyTime = 0;
        return;
    }

    for (const Binding& b : g_bindings)
    {
        if (!(b.combo == got)) continue;
        // By value. Firing this can start or stop a session, and that now
        // rebuilds the very table the reference points into.
        const Binding fire = b;
        FireBinding(fire.sessionId, fire.blockIndex, fire.action);
        return;
    }
}

void DrainX()
{
    if (!g_dpy) return;
    while (XPending(g_dpy))
    {
        XEvent ev;
        XNextEvent(g_dpy, &ev);
        if (ev.type == KeyPress)
        {
            const KeyCode code = (KeyCode)ev.xkey.keycode;
            if (g_downX.count(code)) continue;     // held: acts once
            g_downX.insert(code);
            OnGlobalKey(ev.xkey);
        }
        else if (ev.type == KeyRelease)
            g_downX.erase((KeyCode)ev.xkey.keycode);
        else if (ev.type == MappingNotify)
        {
            // The keyboard map changed: keycodes may mean other keys now, and
            // Num Lock may be on another bit.
            XRefreshKeyboardMapping(&ev.xmapping);
            g_numLockMask = FindNumLockMask();
            if (g_mainWnd)
                wxTheApp->CallAfter([] {
                    ApplyAppHotkey(g_mainWnd, nullptr);
                    RefreshItemHotkeys(g_mainWnd);
                });
        }
    }
}

gboolean OnXReadable(gint, GIOCondition, gpointer)
{
    DrainX();
    return G_SOURCE_CONTINUE;
}

// Grabbing syncs with the server, and anything that arrived meanwhile is
// sitting in Xlib's queue where the socket watch cannot see it. Looked at
// after the current event is done with, never from inside it: a key handled
// here can start a session, which rebuilds the bindings, which would land
// back here halfway through the first key.
void DrainLater()
{
    if (wxTheApp) wxTheApp->CallAfter([] { DrainX(); });
}

}   // namespace

// ---------------------------------------------------------------------------

unsigned long HotkeyEventTime() { return g_keyTime; }

bool HotkeysStart()
{
    if (g_dpy) return true;
    g_dpy = XOpenDisplay(nullptr);
    if (!g_dpy)
    {
        LogError(L"FastRoute could not reach the X display, so global hotkeys "
                 L"are not available. Keys set to work only while a FastRoute "
                 L"window is in front still work.");
        return false;
    }
    g_root = DefaultRootWindow(g_dpy);
    g_numLockMask = FindNumLockMask();

    // Without this X reports a held key as a stream of releases and presses,
    // and a held hotkey would fire again and again.
    Bool supported = False;
    XkbSetDetectableAutoRepeat(g_dpy, True, &supported);

    g_watch = g_unix_fd_add(ConnectionNumber(g_dpy), G_IO_IN, OnXReadable, nullptr);
    return true;
}

void HotkeysStop()
{
    ClearItemHotkeys(g_mainWnd);
    UnregisterAppHotkey(g_mainWnd);
    if (g_watch) { g_source_remove(g_watch); g_watch = 0; }
    if (g_dpy) { XCloseDisplay(g_dpy); g_dpy = nullptr; }
}

void UnregisterAppHotkey(wxWindow* owner)
{
    (void)owner;
    if (!g_hotkeyLive) return;
    UngrabCombo(g_appCombo);
    g_hotkeyLive = false;
}

bool ApplyAppHotkey(wxWindow* owner, std::wstring* err)
{
    UnregisterAppHotkey(owner);
    if (!owner) return true;

    const Hotkey& h = g_store.settings.showHide;
    if (!h.enabled || h.vk == 0) return true;
    if (!HotkeyUsable(h, err)) return false;

    if (!g_dpy)
    {
        std::wstring msg = FormatW(
            L"%s could not be registered as a global hotkey, because FastRoute "
            L"could not reach the X display. FastRoute can only be hidden and "
            L"shown from its own window.", HotkeyText(h).c_str());
        LogError(msg);
        if (err) *err = msg;
        return false;
    }

    Combo c;
    const bool mapped = ComboFor(h, &c);
    // One of our own item keys may already have it, and X lets a client grab
    // the same combination twice without a word, so this is asked here.
    bool ours = false;
    for (const Binding& b : g_bindings)
        if (mapped && b.combo == c) ours = true;

    if (!mapped || ours || !GrabCombo(c))
    {
        std::wstring msg = !mapped
            ? FormatW(L"%s could not be registered as a global hotkey: this "
                      L"keyboard has no such key.", HotkeyText(h).c_str())
            : ours
            ? FormatW(L"%s could not be registered as a global hotkey, because a "
                      L"session or block in FastRoute already uses it. Pick a "
                      L"different key in Settings, or FastRoute can only be "
                      L"hidden and shown from its own window.", HotkeyText(h).c_str())
            : FormatW(L"%s could not be registered as a global hotkey. Another "
                      L"program is probably already using it - the screen reader "
                      L"takes some keys for itself. Pick a different key in "
                      L"Settings, or FastRoute can only be hidden and shown from "
                      L"its own window.", HotkeyText(h).c_str());
        LogError(msg);
        if (err) *err = msg;
        DrainLater();
        return false;
    }
    g_appCombo = c;
    g_hotkeyLive = true;
    DrainLater();
    return true;
}

// ---------------------------------------------------------------------------
// Session and block hotkeys
//
// These are what make a router usable while it is out of sight: mute a block
// or start a session from inside whatever you are actually doing. There is
// nothing on screen to confirm it worked, so each one answers with a tone.
// ---------------------------------------------------------------------------

void ClearItemHotkeys(wxWindow* owner)
{
    (void)owner;
    for (const Binding& b : g_bindings) UngrabCombo(b.combo);
    g_bindings.clear();
    g_windowBindings.clear();
}

void RefreshItemHotkeys(wxWindow* owner)
{
    ClearItemHotkeys(owner);
    if (!owner) return;

    std::wstring clashes;

    auto take = [&](const Hotkey& h, int sessionId, int blockIndex, int action,
                    const std::wstring& what) {
        if (!HotkeyUsable(h, nullptr)) return;

        // A window key is never grabbed, so nothing outside FastRoute can
        // refuse it. It can still collide with another window key here
        // though, and the first match is the one that would fire, so the
        // second is reported rather than left to quietly do nothing.
        if (!h.global)
        {
            for (const WindowBinding& e : g_windowBindings)
                if (e.mods == h.mods && e.vk == h.vk)
                {
                    clashes += FormatW(L"\n    %s, for %s",
                                       HotkeyText(h).c_str(), what.c_str());
                    return;
                }
            WindowBinding w;
            w.mods = h.mods;
            w.vk = h.vk;
            w.sessionId = sessionId;
            w.blockIndex = blockIndex;
            w.action = action;
            g_windowBindings.push_back(w);
            return;
        }

        Binding b;
        b.sessionId = sessionId;
        b.blockIndex = blockIndex;
        b.action = action;

        // X would hand the same combination to this client twice without
        // complaint, so a clash inside FastRoute has to be looked for here.
        bool taken = !ComboFor(h, &b.combo);
        if (!taken && g_hotkeyLive && b.combo == g_appCombo) taken = true;
        for (const Binding& e : g_bindings)
            if (!taken && e.combo == b.combo) taken = true;

        if (taken || !GrabCombo(b.combo))
        {
            // Another program, or another block here, already has it. Said
            // once at the end rather than a message per key.
            clashes += FormatW(L"\n    %s, for %s",
                               HotkeyText(h).c_str(), what.c_str());
            return;
        }
        g_bindings.push_back(b);
    };

    for (const Session& s : g_store.sessions)
    {
        take(s.hotkey, s.id, -1, -1, FormatW(L"running %s", s.name.c_str()));

        // A block action is done to a running graph and there has never been
        // anything for it to do while the session is stopped - it answered
        // with the low tone and changed nothing. So it is only registered
        // while that session runs, which leaves the key to another session's
        // action, and to every other program, the rest of the time. One key
        // can therefore mean "save the buffer" in every session there is.
        //
        // A block's own on/off key is deliberately not treated this way.
        // Turning a block off is an edit to the document rather than something
        // done to the graph, and it means what it means whether or not the
        // session is running.
        const bool running = SessionRunning(s.id);

        for (size_t i = 0; i < s.blocks.size(); ++i)
        {
            const Block& blk = s.blocks[i];
            take(blk.hotkey, s.id, (int)i, -1,
                 FormatW(L"the %s block in %s", blk.TypeName().c_str(),
                         s.name.c_str()));

            if (!running) continue;
            for (int a : BlockActionsFor(blk.typeId))
                take(blk.actionKey[a], s.id, (int)i, a,
                     FormatW(L"%s on the %s block in %s", BlockActionName(a),
                             blk.TypeName().c_str(), s.name.c_str()));
        }
    }

    // Said when it changes, not every time the table is rebuilt. The table is
    // rebuilt on every session start and stop, and a key some other program
    // holds for good would otherwise write the same entry into the log every
    // time a session was run.
    static std::wstring g_saidClashes;
    if (clashes != g_saidClashes)
    {
        g_saidClashes = clashes;
        if (!clashes.empty())
            LogError(L"These hotkeys are not in use. A global one is most likely "
                     L"already taken by another program, or by the screen reader; "
                     L"a window one is already used by something else in "
                     L"FastRoute:" + clashes);
    }
    DrainLater();
}

// ---------------------------------------------------------------------------
// Window scoped hotkeys
//
// Checked from the application's event filter rather than grabbed. That is
// the whole point of them: the key means this only while FastRoute is in
// front, and is left alone everywhere else.
// ---------------------------------------------------------------------------

// The editing keys every text field is expected to have. A window hotkey is
// allowed to be anything, but while the caret is in a text field these have
// to keep meaning what they mean everywhere else - a router that eats Ctrl+V
// in its own file name field would be its own bug report.
static bool ShadowsTextEditing(int mods, int vk)
{
    if (mods == HK_CTRL)
        return vk == 'A' || vk == 'C' || vk == 'V' || vk == 'X' ||
               vk == 'Z' || vk == 'Y';
    if (mods == HK_SHIFT) return vk == VK_INSERT || vk == VK_DELETE;
    return false;
}

static int ModsOf(const wxKeyEvent& e)
{
    int m = 0;
    if (e.RawControlDown()) m |= HK_CTRL;
    if (e.AltDown())        m |= HK_ALT;
    if (e.ShiftDown())      m |= HK_SHIFT;
    if (e.MetaDown())       m |= HK_WIN;
    return m;
}

bool HandleWindowHotkey(wxKeyEvent& e)
{
    if (g_windowBindings.empty()) return false;

    const int vk = VkFromWxKey(e.GetKeyCode());
    if (vk == 0) return false;
    const int mods = ModsOf(e);
    if (mods == 0) return false;

    for (const WindowBinding& w : g_windowBindings)
    {
        if (w.mods != mods || w.vk != vk) continue;
        if (ShadowsTextEditing(mods, vk) && IsTextField(wxWindow::FindFocus()))
            return false;

        // wxGTK cannot tell a repeat from a press, so a key already down is
        // remembered until it comes up: holding it acts once.
        if (g_downVk.count(vk)) return true;
        g_downVk.insert(vk);

        const WindowBinding fire = w;
        return FireBinding(fire.sessionId, fire.blockIndex, fire.action);
    }
    return false;
}

void HandleWindowKeyUp(wxKeyEvent& e)
{
    if (g_downVk.empty()) return;
    g_downVk.erase(VkFromWxKey(e.GetKeyCode()));
}
