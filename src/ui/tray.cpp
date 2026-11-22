#include "ui/common.h"

#include <wx/taskbar.h>
#include <wx/weakref.h>

// ---------------------------------------------------------------------------
// Notification area
//
// Hiding is deliberately not something that happens by accident. Closing the
// window still exits and minimising still minimises; FastRoute only goes to
// the tray when it is asked to, by Ctrl+H, by the menu item, or by the global
// hotkey. A router that vanished when you pressed the wrong button would be a
// router you could not find again.
//
// The tray icon exists only while hidden, so the notification area is not
// carrying an icon for a window that is right there on screen.
//
// On Linux the icon is wxTaskBarIcon, which is the freedesktop status icon:
// the MATE notification area shows it, and Enter or a click on it shows the
// window. A desktop with no notification area at all is said in the error
// log, and then the hotkey and launching FastRoute again are the ways back.
// ---------------------------------------------------------------------------

namespace {

bool g_hidden = false;
wxWeakRef<wxWindow> g_lastFocus;

class TrayIcon : public wxTaskBarIcon
{
public:
    TrayIcon()
    {
        Bind(wxEVT_TASKBAR_LEFT_UP, [](wxTaskBarIconEvent&) {
            wxTheApp->CallAfter([] { ShowFromTray(g_mainWnd); });
        });
        Bind(wxEVT_MENU, &TrayIcon::OnMenu, this);
    }

protected:
    wxMenu* CreatePopupMenu() override
    {
        auto* m = new wxMenu();
        m->Append(IDM_TRAY_SHOW, "&Show FastRoute");
        m->Append(IDM_APP_SETTINGS, "Settin&gs...");
        m->AppendSeparator();
        m->Append(IDM_APP_EXIT, "E&xit");
        return m;
    }

private:
    void OnMenu(wxCommandEvent& e)
    {
        // After the menu has gone, and from the event loop rather than from
        // inside the menu's event (see CallAfter in common.h). Exiting takes
        // the icon down, and the icon is what is sending this.
        switch (e.GetId())
        {
        case IDM_TRAY_SHOW:    wxTheApp->CallAfter([] { ShowFromTray(g_mainWnd); }); break;
        case IDM_APP_SETTINGS: wxTheApp->CallAfter([] { ShowSettingsDialog(g_mainWnd); }); break;
        case IDM_APP_EXIT:     wxTheApp->CallAfter([] { RequestExit(); }); break;
        default: e.Skip(); break;
        }
    }
};

TrayIcon* g_icon = nullptr;
bool g_iconLive = false;

// What the icon says when you hover or read it: whether anything is running is
// the one thing worth knowing about a router you cannot see.
std::wstring TrayTip()
{
    int running = 0;
    for (const Session& s : g_store.sessions)
        if (SessionRunning(s.id)) ++running;

    if (running == 0) return L"FastRoute - nothing running";
    if (running == 1) return L"FastRoute - 1 session running";
    return FormatW(L"FastRoute - %d sessions running", running);
}

void AddTrayIcon()
{
    if (g_iconLive) return;
    if (!g_icon) g_icon = new TrayIcon();
    if (!wxTaskBarIcon::IsAvailable() || !g_icon->SetIcon(AppIcon(), W(TrayTip())))
    {
        LogError(L"FastRoute could not put an icon in the notification area, so "
                 L"while it is hidden the global hotkey, or starting FastRoute "
                 L"again, is the way back.");
        return;
    }
    g_iconLive = true;
}

void RemoveTrayIcon()
{
    if (!g_iconLive) return;
    g_icon->RemoveIcon();
    g_iconLive = false;
}

}   // namespace

void TrayUpdateTip(wxWindow* owner)
{
    (void)owner;
    if (!g_iconLive) return;
    g_icon->SetIcon(AppIcon(), W(TrayTip()));
}

bool IsHiddenToTray() { return g_hidden; }

void HideToTray(wxWindow* owner)
{
    if (g_hidden || !owner) return;

    // Remember where the user was, so showing again puts them back there
    // rather than always at the sessions list.
    wxWindow* focus = wxWindow::FindFocus();
    wxWindow* top = focus ? wxGetTopLevelParent(focus) : nullptr;
    g_lastFocus = (top == owner || SessionWindowIdFor(top) != 0) ? focus : nullptr;

    AddTrayIcon();
    SetSessionWindowsVisible(false);
    owner->Hide();
    g_hidden = true;
}

void ShowFromTray(wxWindow* owner)
{
    if (!owner) return;
    g_hidden = false;

    owner->Show();
    if (auto* tlw = wxDynamicCast(owner, wxTopLevelWindow))
        if (tlw->IsIconized()) tlw->Iconize(false);
    SetSessionWindowsVisible(true);
    RemoveTrayIcon();

    wxWindow* to = g_lastFocus.get() ? g_lastFocus.get() : owner;
    PresentWindow(to, HotkeyEventTime());
    if (to != owner) to->SetFocus();
    g_lastFocus = nullptr;
}

void ToggleTray(wxWindow* owner)
{
    if (g_hidden) ShowFromTray(owner);
    else          HideToTray(owner);
}

void TrayShutdown(wxWindow* owner)
{
    ClearItemHotkeys(owner);
    UnregisterAppHotkey(owner);
    RemoveTrayIcon();
    if (g_icon) { g_icon->Destroy(); g_icon = nullptr; }
    g_hidden = false;
}
