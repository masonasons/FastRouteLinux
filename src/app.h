#pragma once
// The application layer: what the windows, the tray, the hotkeys and the
// scheduler say to each other. The Windows build's app.h, with HWND turned
// into wxWindow* and the Win32 plumbing (accelerator tables, registered
// window messages, subclassing) left to wxWidgets.
//
// Ownership, so that two people working on the UI do not collide:
//   src/ui/blockdlg_*.cpp, src/ui/plugindlg.cpp, src/ui/widgets.{h,cpp}
//       every block parameter dialog (EditBlockParams and what it opens),
//       EditPluginBlock, EditBlockActions, PromptForName, FinishBlockEdit,
//       and the shared control helpers in widgets.h.
//   everything else under src/ui/, src/main.cpp, src/scheduler.cpp
//       the windows, the tray, the hotkeys, the scheduler and the dialogs
//       that are not about one block.
#include <string>
#include <map>
#include <vector>

#include "util.h"
#include "model.h"
#include "audio/audio.h"

class wxWindow;
class wxMenu;

// The main window, or null before it exists. Dialogs with no better parent
// use it.
extern wxWindow* g_mainWnd;

// Every error the application reports goes through these two: a message box
// (when there is a window to put one over) and the error log.
void ErrorBox(wxWindow* owner, const std::wstring& msg);
void InfoBox(wxWindow* owner, const std::wstring& msg);

// ---- running engines ------------------------------------------------------
bool StartSession(wxWindow* owner, int sessionId);
void StopSession(int sessionId);
void StopAllSessions();
bool SessionRunning(int sessionId);
bool SessionStatus(int sessionId, Engine::Status* st);
// Pushes edits into a running session without a restart. No-op when stopped.
bool ApplyLiveEdit(wxWindow* owner, int sessionId);
// The same, with nothing to report to: a global hotkey can fire while the
// window is hidden and the user is somewhere else entirely, and a modal box
// in front of that would be worse than a line in the error log.
void ApplyLiveEditQuiet(int sessionId);
// Tell a block in a running session to do something. Nothing is saved.
bool PerformBlockAction(int sessionId, int blockIndex, int action);
bool StartSessionSilently(int sessionId, std::wstring* err);
// Starts every session marked "Run at Startup", and those marked "Resume at
// Startup" that were running when FastRoute last exited. Failures go to the error log.
void RunStartupSessions();
// Whether any session is running at all. UI thread only.
bool AnySessionRunning();

// ---- scheduler ------------------------------------------------------------
// Checked a few times a minute from the main window's timer.
void SchedulerTick(wxWindow* owner);
void SchedulerForget(int eventId);
void ScheduleMarkCurrent(ScheduleEvent& e);
long long ScheduleNowMinutes();
// `now` is local time. Minutes since 1601-01-01, as on Windows, so a
// document's lastFired values carry across.
long long ScheduleDueAt(const ScheduleEvent& e, const struct tm& now);
std::wstring ScheduleNextText(const ScheduleEvent& e);

// ---- notification area and the global hotkeys -----------------------------
bool IsHiddenToTray();
void HideToTray(wxWindow* owner);
void ShowFromTray(wxWindow* owner);
void ToggleTray(wxWindow* owner);
void TrayUpdateTip(wxWindow* owner);
void TrayShutdown(wxWindow* owner);
// Registers the show/hide hotkey in g_store.settings, replacing any previous
// one. Global keys are X11 passive grabs on the root window.
bool ApplyAppHotkey(wxWindow* owner, std::wstring* err);
void UnregisterAppHotkey(wxWindow* owner);
// Registers every session and block hotkey in the document, replacing the
// previous set. Called whenever anything is saved.
void RefreshItemHotkeys(wxWindow* owner);
void ClearItemHotkeys(wxWindow* owner);

// ---- windows --------------------------------------------------------------
void OpenSessionWindow(int sessionId);
void CloseAllSessionWindows();
void SetSessionWindowsVisible(bool show);
wxWindow* SessionWindowFor(int sessionId);
// The session a window belongs to, or 0 if it is not one of ours.
int  SessionWindowIdFor(wxWindow* w);
void NotifySessionStateChanged(int sessionId);
void RefreshMainList();
void RefreshScheduleList();
void RefreshSessionWindow(int sessionId);
// The Virtual Devices window (Linux only), from the main window's menu.
void ShowVirtualDevicesDialog(wxWindow* parent);

// ---- property dialogs -----------------------------------------------------
// `allowEmpty` is for a block's own name, where clearing it means "call it by
// its type again"; everywhere else an empty name is refused.
bool PromptForName(wxWindow* parent, const wchar_t* caption, const wchar_t* label,
                   std::wstring& name, bool allowEmpty = false);
// Edits `b` in place; true on OK. `parent` is the session window.
bool EditBlockParams(wxWindow* parent, Block& b);

// Apply, on a block parameter dialog: everything closing it would do except
// the closing. `sessionWnd` is the window the dialog was opened over (the
// block has already been written back into the store). False means the change
// did not take, and something has already been said about it.
bool ApplyBlockEdit(wxWindow* sessionWnd);

// What a block parameter dialog does at the end of its OK branch. `apply` is
// true for the Apply button (commit and stay open), false for OK (close).
void FinishBlockEdit(wxWindow* dlg, bool apply);
bool EditPluginBlock(wxWindow* parent, Block& b);

enum HotkeyFor
{
    HF_SESSION = 0,     // starts and stops the session
    HF_BLOCK   = 1,     // switches one block on and off
    HF_ACTION  = 2,     // does something to a running block
};
bool EditHotkey(wxWindow* parent, const std::wstring& what, Hotkey& hk, int forWhat);

// Ctrl+Shift+O: show the folder a session's Recorder block writes into.
void OpenRecordFolder(wxWindow* owner, int sessionId, int preferBlock);
bool EditBlockActions(wxWindow* parent, Block& b);
bool EditScheduleEvent(wxWindow* parent, ScheduleEvent& e);

void ExportSession(wxWindow* owner, const Session& s);
int  ImportSession(wxWindow* owner);
void ShowAboutDialog(wxWindow* parent);
void ShowErrorLogDialog(wxWindow* parent);
void ShowSettingsDialog(wxWindow* parent);
bool ConfirmExitWhileRunning(wxWindow* owner, bool forUpdate = false);

// ---- undo -----------------------------------------------------------------
// Sets the Undo and Redo items to say what they will do, and greys them when
// there is nothing to do.
void NameUndoItems(wxMenu* menu, const UndoStack& stack, int undoId, int redoId);
void ForgetBlockUndo(int sessionId);

// ---- keys -----------------------------------------------------------------
// FastRoute stores keys as Windows virtual-key codes (platform/vkeys.h).
// These map wxWidgets' key codes to and from them; see src/ui/keys.cpp.
int  VkFromWxKey(int wxKeyCode);
int  WxKeyFromVk(int vk);
