#pragma once
// What the windows, the tray, the hotkeys and the dialogs that are not about
// one block share with one another: menu command ids, a few control helpers,
// and the pieces of the hotkey and window plumbing that main.cpp needs to see.
//
// Not to be confused with widgets.h, which belongs to the block parameter
// dialogs. Nothing here is needed by them; everything they need from the
// windows is in app.h.
#include <wx/wx.h>
#include <string>
#include <vector>

#include "app.h"

// ---------------------------------------------------------------------------
// Command ids
//
// The menu ids of the Windows build's resource.h, as wx ids. One set for both
// windows: several commands (Settings, Hide, Run at Startup, Export) appear in
// both, and the tray menu shares the main window's.
// ---------------------------------------------------------------------------
enum
{
    IDM_FIRST = wxID_HIGHEST + 100,

    // main window
    IDM_SESSION_NEW,
    IDM_SESSION_OPEN,
    IDM_SESSION_RUN,
    IDM_SESSION_STOP,
    IDM_SESSION_TOGGLE,
    IDM_SESSION_AUTORUN,
    IDM_SESSION_RESUME,
    IDM_SESSION_HOTKEY,
    IDM_SESSION_OPENDIR,
    IDM_SESSION_RENAME,
    IDM_SESSION_DELETE,
    IDM_SESSION_UNDO,
    IDM_SESSION_REDO,
    IDM_SESSION_IMPORT,
    IDM_SESSION_EXPORT,
    IDM_SCHED_NEW,
    IDM_SCHED_EDIT,
    IDM_SCHED_TOGGLE,
    IDM_SCHED_DELETE,
    IDM_APP_HIDE,
    IDM_APP_SETTINGS,
    IDM_APP_EXIT,
    IDM_APP_VIRTUAL,
    IDM_TRAY_SHOW,
    IDM_HELP_ERRORS,
    IDM_HELP_ABOUT,

    // session window
    IDM_BLOCK_ADD,
    IDM_BLOCK_EDIT,
    IDM_BLOCK_RENAME,
    IDM_BLOCK_TOGGLE,
    IDM_BLOCK_REMOVE,
    IDM_BLOCK_CUT,
    IDM_BLOCK_COPY,
    IDM_BLOCK_PASTE,
    IDM_BLOCK_PASTE_ABOVE,
    IDM_BLOCK_UP,
    IDM_BLOCK_DOWN,
    IDM_BLOCK_VOL_UP,
    IDM_BLOCK_VOL_DOWN,
    IDM_BLOCK_HOTKEY,
    IDM_BLOCK_ACTIONS,
    IDM_BLOCK_UNDO,
    IDM_BLOCK_REDO,
    IDM_SESS_RUN,
    IDM_SESS_STOP,
    IDM_SESS_TOGGLE,
    IDM_SESS_CLOSE,

    // Keys rather than menu items. Ctrl+C and the rest mean a block only when
    // the block list has the focus and the ordinary editing command anywhere
    // else, while the menu item means the block whatever has the focus. On
    // Windows WM_COMMAND said which of the two it came from; here the
    // accelerator table sends ids of its own instead.
    IDK_CUT,
    IDK_COPY,
    IDK_PASTE,
    IDK_PASTE_ABOVE,
    IDK_UNDO,
    IDK_REDO,

    IDM_LAST
};

// ---------------------------------------------------------------------------
// Strings
// ---------------------------------------------------------------------------
inline wxString W(const std::wstring& s) { return wxString(s); }
inline std::wstring WStr(const wxString& s) { return s.ToStdWstring(); }

// ---------------------------------------------------------------------------
// Controls
// ---------------------------------------------------------------------------

// Screen readers name a control after its label: on GTK, the label whose
// mnemonic widget it is. A label with an & in it is linked to the control
// after it whenever a window is shown (main.cpp's FilterEvent), which is how
// Windows dialogs behave by themselves. (The block dialogs have LinkLabel in
// widgets.h for a label built by hand.)
void LinkMnemonicLabels(wxWindow* root);
// The name a screen reader gives a control with no label of its own: the
// minute field beside the hour, say. SetName does not do this on GTK.
void SetAccessibleName(wxWindow* w, const wxString& name);

// A read only text field a screen reader can walk a line at a time, which is
// what the Windows build's ES_READONLY edits are for: the running sessions,
// the times, the error log.
wxTextCtrl* MakeReadOnlyText(wxWindow* parent, int lines);
// Sets it only when it has changed, so a screen reader is not told the same
// thing every time a timer comes round.
void SetTextIfChanged(wxTextCtrl* t, const wxString& text);
void SetLabelIfChanged(wxStaticText* t, const wxString& text);

// Brings the list box's rows into line with `rows`, changing only what
// differs, so a refresh does not throw the list (and a screen reader's place
// in it) away. Keeps the selection where it was, clamped to the list.
void SyncListBox(wxListBox* list, const std::vector<wxString>& rows);
// Selects row i, clamped into the list; nothing when the list is empty.
void SelectListRow(wxListBox* list, int i);

// The FastRoute icon, from beside the executable.
const wxIcon& AppIcon();

// Raises a top level window and gives it the keyboard. X11 window managers
// refuse focus to a window that asks without a user timestamp, so this hands
// them one: `xTime` when the request came from an X event (a hotkey), the X
// server's current time otherwise.
void PresentWindow(wxWindow* w, unsigned long xTime = 0);

// Commands that can open a dialog are run from the event loop, never from
// inside the event that asked for them: `h->CallAfter(...)`.
//
// A screen reader can press a button or choose a menu item through AT-SPI
// (Linda's and Orca's "activate this object"), and GTK then runs the handler
// inside the D-Bus call. A modal dialog opened there runs its loop inside
// that call, and the accessibility bridge's key listener, which needs the
// same D-Bus connection, deadlocks on the first key pressed in the dialog.
// Deferred, the call returns first and the dialog's loop is an ordinary one.

// Gives `w` the focus once its window is up. Asked for before a window is
// shown, GTK gives the focus to the first control it finds instead.
void FocusAfterShow(wxWindow* w);

// A question with Yes and No. True for Yes.
bool AskYesNo(wxWindow* parent, const std::wstring& question);

// A context menu for a control, at the focused row when it was asked for
// from the keyboard (Shift+F10 or the Menu key) and at the pointer otherwise.
void PopupAt(wxWindow* ctl, wxMenu& menu, bool fromKeyboard);
// True for Shift+F10 and the Menu key, which ask for a context menu.
bool IsContextMenuKey(const wxKeyEvent& e);

// A folder chosen in the system's folder picker. `path` is in and out.
bool PickFolder(wxWindow* owner, std::wstring& path, const wxString& title);

// ---------------------------------------------------------------------------
// The two windows, as main.cpp and the tray need them
// ---------------------------------------------------------------------------
wxFrame* CreateMainWindow();
// Runs every check that has to happen before FastRoute exits, then exits.
// The main window's close handler, and the tray's Exit item.
void RequestExit();

// ---------------------------------------------------------------------------
// Hotkeys (hotkeys.cpp)
// ---------------------------------------------------------------------------
// Sets up the X11 connection the global keys are grabbed on. False (and a
// line in the error log) when there is no X display to grab on; FastRoute
// then runs without global keys.
bool HotkeysStart();
void HotkeysStop();
// A key that only works while FastRoute is in front. Offered from the
// application's event filter before any window sees it, and true if it was
// one and has been acted on.
bool HandleWindowHotkey(wxKeyEvent& e);
void HandleWindowKeyUp(wxKeyEvent& e);
// The X time of the global key being acted on, or 0 outside one. Showing a
// window from a hotkey hands this to the window manager, which otherwise
// refuses the focus to a window that was not clicked.
unsigned long HotkeyEventTime();

// A text field of any kind has the focus, so the editing keys belong to it.
bool IsTextField(wxWindow* w);
