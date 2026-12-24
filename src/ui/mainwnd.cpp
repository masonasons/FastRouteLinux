#include "ui/common.h"

#include <wx/filedlg.h>
#include <wx/notebook.h>

#include <ctime>
#include <vector>

// ---------------------------------------------------------------------------
// The main window: the sessions list and the schedule
//
// Two pages of a notebook, each a label and a list, with the running sessions
// below. The lists are list boxes, a row saying its columns in order, rather
// than list controls with real columns: on GTK the list control is drawn by
// wxWidgets itself and a screen reader finds nothing in it, while a list box
// is GTK's own tree view.
// ---------------------------------------------------------------------------

namespace {

class MainFrame;
MainFrame* g_main = nullptr;

// Sessions that have been deleted and could be put back. One stack for the
// one main window; the block lists keep their own, per session.
UndoStack g_sessionUndo;

const wchar_t* kSessionExt = L"fastroute";

class MainFrame : public wxFrame
{
public:
    MainFrame();
    ~MainFrame() override;

    void RefreshSessions();
    void RefreshSchedule();
    void RefreshRunning();
    void SelectSessionById(int id);
    Session* SelectedSession();
    ScheduleEvent* SelectedEvent();

private:
    void BuildMenus();
    void ShowTab(int tab);

    void SaveStore();
    void CmdNew();
    void CmdRename();
    void CmdDelete();
    void CmdUndoSession();
    void CmdRedoSession();
    void CmdOpen();
    void CmdRun();
    void CmdStop();
    void CmdToggle();
    void CmdAutoRun();
    void CmdResume();
    void CmdSessionHotkey();
    void CmdSchedNew();
    void CmdSchedEdit();
    void CmdSchedDelete();
    void CmdSchedToggle();

    void OnMenu(wxCommandEvent& e);
    void RunCommand(int id);
    void OnMenuOpen(wxMenuEvent& e);
    void OnClose(wxCloseEvent& e);
    void OnSessionKey(wxKeyEvent& e);
    void OnSchedKey(wxKeyEvent& e);
    void ShowSessionMenu(bool fromKeyboard);
    void ShowSchedMenu(bool fromKeyboard);

    wxNotebook* m_tabs = nullptr;
    wxListBox* m_sessions = nullptr;
    wxListBox* m_sched = nullptr;
    wxStaticText* m_runningLabel = nullptr;
    wxTextCtrl* m_running = nullptr;
    wxTimer m_schedTimer, m_runTimer;
};

enum { kTabSessions = 0, kTabSchedule = 1 };

MainFrame::MainFrame()
    : wxFrame(nullptr, wxID_ANY, "FastRoute", wxDefaultPosition, wxSize(720, 480)),
      m_schedTimer(this), m_runTimer(this)
{
    // RefreshMainList() and the command handlers reach the lists through
    // g_mainWnd, so it is set before anything can call them.
    g_main = this;
    g_mainWnd = this;
    SetIcon(AppIcon());
    BuildMenus();

    auto* panel = new wxPanel(this);
    auto* top = new wxBoxSizer(wxVERTICAL);

    m_tabs = new wxNotebook(panel, wxID_ANY);
    {
        auto* page = new wxPanel(m_tabs);
        auto* s = new wxBoxSizer(wxVERTICAL);
        s->Add(new wxStaticText(page, wxID_ANY, "&Sessions:"), 0, wxALL, 6);
        m_sessions = new wxListBox(page, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                   0, nullptr, wxLB_SINGLE);
        s->Add(m_sessions, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 6);
        page->SetSizer(s);
        m_tabs->AddPage(page, "Sessions", true);
    }
    {
        auto* page = new wxPanel(m_tabs);
        auto* s = new wxBoxSizer(wxVERTICAL);
        s->Add(new wxStaticText(page, wxID_ANY, "Sc&heduled events:"), 0, wxALL, 6);
        m_sched = new wxListBox(page, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                0, nullptr, wxLB_SINGLE);
        s->Add(m_sched, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 6);
        page->SetSizer(s);
        m_tabs->AddPage(page, "Schedule", false);
    }
    top->Add(m_tabs, 1, wxEXPAND | wxALL, 8);

    m_runningLabel = new wxStaticText(panel, wxID_ANY, "&Running now:");
    top->Add(m_runningLabel, 0, wxLEFT | wxRIGHT, 8);
    // Every running session and how long it has been going, as a read only
    // text so it can be read a line at a time. The sessions list says which
    // are running, but a list row cannot hold a clock that ticks.
    m_running = MakeReadOnlyText(panel, 3);
    top->Add(m_running, 0, wxEXPAND | wxALL, 8);
    panel->SetSizer(top);

    // The accelerators of the Windows build's IDR_MAIN_MENU table, taken
    // before the focused control sees the key.
    wxAcceleratorEntry acc[] = {
        { wxACCEL_CTRL, 'N', IDM_SESSION_NEW },
        { wxACCEL_CTRL | wxACCEL_SHIFT, 'N', IDM_SCHED_NEW },
        { wxACCEL_CTRL, 'R', IDM_SESSION_TOGGLE },
        { wxACCEL_CTRL, 'H', IDM_APP_HIDE },
        { wxACCEL_CTRL, ',', IDM_APP_SETTINGS },
        { wxACCEL_CTRL | wxACCEL_SHIFT, 'O', IDM_SESSION_OPENDIR },
        { wxACCEL_NORMAL, WXK_F2, IDM_SESSION_RENAME },
        { wxACCEL_CTRL, 'E', IDM_SESSION_EXPORT },
        { wxACCEL_CTRL, 'I', IDM_SESSION_IMPORT },
        { wxACCEL_CTRL, 'Z', IDK_UNDO },
        { wxACCEL_CTRL, 'Y', IDK_REDO },
        { wxACCEL_CTRL | wxACCEL_SHIFT, 'Z', IDK_REDO },
        { wxACCEL_CTRL | wxACCEL_SHIFT, 'V', IDM_APP_VIRTUAL },
    };
    SetAcceleratorTable(wxAcceleratorTable(WXSIZEOF(acc), acc));

    Bind(wxEVT_MENU, &MainFrame::OnMenu, this);
    Bind(wxEVT_MENU_OPEN, &MainFrame::OnMenuOpen, this);
    Bind(wxEVT_CLOSE_WINDOW, &MainFrame::OnClose, this);
    Bind(wxEVT_TIMER, [this](wxTimerEvent& e) {
        if (&e.GetTimer() == &m_schedTimer) SchedulerTick(this);
        else                                RefreshRunning();
    });

    // Deferred, like every command here: see CallAfter in common.h.
    m_sessions->Bind(wxEVT_LISTBOX_DCLICK, [this](wxCommandEvent&) { CallAfter([this] { CmdOpen(); }); });
    m_sessions->Bind(wxEVT_KEY_DOWN, &MainFrame::OnSessionKey, this);
    m_sessions->Bind(wxEVT_CONTEXT_MENU, [this](wxContextMenuEvent& e) {
        ShowSessionMenu(e.GetPosition() == wxDefaultPosition);
    });
    m_sched->Bind(wxEVT_LISTBOX_DCLICK, [this](wxCommandEvent&) { CallAfter([this] { CmdSchedEdit(); }); });
    m_sched->Bind(wxEVT_KEY_DOWN, &MainFrame::OnSchedKey, this);
    m_sched->Bind(wxEVT_CONTEXT_MENU, [this](wxContextMenuEvent& e) {
        ShowSchedMenu(e.GetPosition() == wxDefaultPosition);
    });
    m_tabs->Bind(wxEVT_NOTEBOOK_PAGE_CHANGED, [this](wxBookCtrlEvent& e) {
        ShowTab(e.GetSelection());
        e.Skip();
    });

    // Failing to register is not fatal: FastRoute still runs, it just cannot
    // be brought back with a key. It goes to the error log.
    ApplyAppHotkey(this, nullptr);
    RefreshItemHotkeys(this);

    // Application blocks can be pointed at whatever is in front, which means
    // knowing what that was before the session started. It runs whether or
    // not any block is using it: by the time one is, the answer it needs is
    // already in the past.
    ForegroundWatchStart();

    ShowTab(kTabSessions);
    RefreshSessions();
    RefreshSchedule();

    // Twice a minute: the scheduler works in whole minutes, so this is enough
    // to catch every one of them without being a busy loop.
    m_schedTimer.Start(20000);
    // The running times need a second hand, which that is nowhere near.
    m_runTimer.Start(1000);

    LinkMnemonicLabels(this);
    // After the window is up: GTK gives the focus to the first control it
    // finds when a window is first shown, whatever was asked for before.
    FocusAfterShow(m_sessions);
}

MainFrame::~MainFrame()
{
    g_main = nullptr;
    g_mainWnd = nullptr;
}

void MainFrame::BuildMenus()
{
    auto* bar = new wxMenuBar();

    auto* file = new wxMenu();
    file->Append(IDM_SESSION_NEW, "&New Session...\tCtrl+N");
    file->Append(IDM_SESSION_IMPORT, "&Import from a File...\tCtrl+I");
    file->AppendSeparator();
    file->Append(IDM_APP_HIDE, "&Hide to Tray\tCtrl+H");
    file->Append(IDM_APP_SETTINGS, "&Settings...\tCtrl+,");
    file->AppendSeparator();
    file->Append(IDM_APP_EXIT, "E&xit");
    bar->Append(file, "&File");

    auto* edit = new wxMenu();
    edit->Append(IDM_SESSION_UNDO, "&Undo\tCtrl+Z");
    edit->Append(IDM_SESSION_REDO, "&Redo\tCtrl+Y");
    bar->Append(edit, "&Edit");

    // Enter and Delete are in the item text rather than shortcuts: GTK would
    // make a bare key work from every control in the window. The lists
    // handle both themselves.
    auto* sess = new wxMenu();
    sess->Append(IDM_SESSION_OPEN, "&Open (Enter)");
    sess->Append(IDM_SESSION_RUN, "&Run\tCtrl+R");
    sess->Append(IDM_SESSION_STOP, "S&top\tCtrl+R");
    sess->AppendCheckItem(IDM_SESSION_AUTORUN, "Run at &Startup");
    sess->AppendCheckItem(IDM_SESSION_RESUME, "Resume at Startup If It &Was Running");
    sess->Append(IDM_SESSION_HOTKEY, "Hot&key...");
    sess->AppendSeparator();
    sess->Append(IDM_SESSION_OPENDIR, "Open &Recording Folder\tCtrl+Shift+O");
    sess->AppendSeparator();
    sess->Append(IDM_SESSION_RENAME, "Re&name...\tF2");
    sess->Append(IDM_SESSION_DELETE, "&Delete (Del)");
    sess->AppendSeparator();
    sess->Append(IDM_SESSION_EXPORT, "&Export to a File...\tCtrl+E");
    bar->Append(sess, "&Session");

    auto* sched = new wxMenu();
    sched->Append(IDM_SCHED_NEW, "&New Event...\tCtrl+Shift+N");
    sched->Append(IDM_SCHED_EDIT, "&Edit Event... (Enter)");
    sched->AppendCheckItem(IDM_SCHED_TOGGLE, "E&nabled");
    sched->Append(IDM_SCHED_DELETE, "&Delete Event (Del)");
    bar->Append(sched, "Sc&hedule");

    // Linux only: devices other programs can play into and record from.
    auto* tools = new wxMenu();
    tools->Append(IDM_APP_VIRTUAL, "&Virtual Devices...\tCtrl+Shift+V");
    bar->Append(tools, "&Tools");

    auto* help = new wxMenu();
    help->Append(IDM_HELP_ERRORS, "&Error Log...");
    help->Append(IDM_HELP_ABOUT, "&About FastRoute");
    bar->Append(help, "&Help");

    SetMenuBar(bar);
}

// Which of the two pages is showing. The running sessions belong with the
// sessions page and go with it.
void MainFrame::ShowTab(int tab)
{
    const bool sessions = (tab == kTabSessions);
    wxWindow* had = wxWindow::FindFocus();

    m_runningLabel->Show(sessions);
    m_running->Show(sessions);
    m_runningLabel->GetParent()->Layout();

    // Changing tab leaves the focus where it was. Someone moving along the
    // tabs with the arrow keys is still moving along the tabs afterwards;
    // being dropped into the list means the next arrow press does something
    // else entirely. The one exception is the focus being hidden out from
    // under itself - then it goes to the tabs, which is where the change came
    // from.
    if (had == m_running && !sessions) m_tabs->SetFocus();
}

// ---------------------------------------------------------------------------

void MainFrame::RefreshSchedule()
{
    std::vector<wxString> rows;
    for (const ScheduleEvent& e : g_store.events)
    {
        Session* s = g_store.ById(e.sessionId);
        std::wstring row = s ? s->name : std::wstring(L"(deleted session)");
        row += L", " + ScheduleWhenText(e);
        row += L", " + ScheduleStopText(e);
        if (e.singleUse) row += L", once only";
        row += L", " + ScheduleNextText(e);
        rows.push_back(W(row));
    }
    SyncListBox(m_sched, rows);
}

// Every running session and how long it has been going.
static std::wstring RunningText()
{
    std::wstring out;
    int running = 0;
    for (const Session& s : g_store.sessions)
    {
        if (!SessionRunning(s.id)) continue;
        ++running;
        Engine::Status st;
        const bool got = SessionStatus(s.id, &st);
        if (!out.empty()) out += L"\n";
        out += got ? FormatW(L"%s - running for %s", s.name.c_str(),
                             DurationText(st.runSeconds).c_str())
                   : FormatW(L"%s - running", s.name.c_str());
        if (got && st.recFiles > 0)
            out += FormatW(L", recording %s into %d file%s",
                           DurationText(st.recSeconds).c_str(),
                           st.recFiles, st.recFiles == 1 ? L"" : L"s");
    }
    if (running == 0) return L"No sessions are running.";
    return out;
}

void MainFrame::RefreshRunning()
{
    // Only when it has changed, so a screen reader is not told the same thing
    // every time the timer comes round.
    SetTextIfChanged(m_running, W(RunningText()));
}

void MainFrame::RefreshSessions()
{
    TrayUpdateTip(this);

    // A row says its columns in order: name, blocks, status, startup, hotkey.
    std::vector<wxString> rows;
    for (const Session& s : g_store.sessions)
    {
        std::wstring row = s.name;
        row += FormatW(L", %zu block%s", s.blocks.size(), s.blocks.size() == 1 ? L"" : L"s");
        row += SessionRunning(s.id) ? L", running" : L", stopped";
        if (s.autoRun) row += L", at startup";
        else if (s.resumeRunning) row += L", at startup if it was running";
        if (s.hotkey.Set()) row += L", " + HotkeyScopeText(s.hotkey);
        rows.push_back(W(row));
    }
    SyncListBox(m_sessions, rows);
    RefreshRunning();
}

ScheduleEvent* MainFrame::SelectedEvent()
{
    int i = m_sched->GetSelection();
    if (i < 0 || (size_t)i >= g_store.events.size()) return nullptr;
    return &g_store.events[(size_t)i];
}

Session* MainFrame::SelectedSession()
{
    int i = m_sessions->GetSelection();
    if (i < 0 || (size_t)i >= g_store.sessions.size()) return nullptr;
    return &g_store.sessions[(size_t)i];
}

// A session that has just been added or renamed has moved: the list is in name
// order. Following it by id keeps the selection on the session the user was
// working with rather than on whatever landed in that row.
void MainFrame::SelectSessionById(int id)
{
    for (size_t i = 0; i < g_store.sessions.size(); ++i)
        if (g_store.sessions[i].id == id) { SelectListRow(m_sessions, (int)i); return; }
}

void MainFrame::SaveStore()
{
    std::wstring err;
    if (!g_store.Save(&err)) ErrorBox(this, err);
    // The document decides which global hotkeys exist, so every change to it
    // rebuilds them. A binding then never points at a block that has moved.
    RefreshItemHotkeys(this);
}

// ---------------------------------------------------------------------------

void MainFrame::CmdNew()
{
    std::wstring name = FormatW(L"Session %zu", g_store.sessions.size() + 1);
    if (!PromptForName(this, L"New Session", L"Session &name:", name)) return;

    Session s;
    s.id = g_store.NewId();
    s.name = name;
    g_store.sessions.push_back(s);
    g_store.SortSessions();
    SaveStore();
    RefreshSessions();
    SelectSessionById(s.id);
    OpenSessionWindow(s.id);
}

void MainFrame::CmdRename()
{
    Session* s = SelectedSession();
    if (!s) return;
    std::wstring name = s->name;
    if (!PromptForName(this, L"Rename Session", L"Session &name:", name)) return;
    s = SelectedSession();
    if (!s) return;
    const int id = s->id;
    s->name = name;
    // The new name may belong somewhere else in the list, and `s` points into
    // the vector being sorted, so nothing may touch it after this.
    g_store.SortSessions();
    SaveStore();
    RefreshSessions();
    RefreshSchedule();
    RefreshSessionWindow(id);
    SelectSessionById(id);
}

// A session's name as something to say in a sentence.
static std::wstring NameOfSession(const Session& s)
{
    return s.name.empty() ? std::wstring(L"an unnamed session") : s.name;
}

void MainFrame::CmdDelete()
{
    int i = m_sessions->GetSelection();
    Session* s = SelectedSession();
    if (!s) return;

    if (!AskYesNo(this, FormatW(L"Delete the session \"%s\"?", s->name.c_str())))
        return;
    s = SelectedSession();
    if (!s) return;

    int id = s->id;
    StopSession(id);
    if (wxWindow* w = SessionWindowFor(id)) w->Destroy();

    // Recorded before it goes, with everything in it, so that Ctrl+Z puts the
    // session back as it was rather than back as a session with that name.
    Removal r;
    r.sessionId = 0;
    r.session = *s;
    r.name = NameOfSession(*s);
    r.verb = L"deleting";
    g_sessionUndo.Record(std::move(r));
    ForgetBlockUndo(id);

    g_store.sessions.erase(g_store.sessions.begin() + i);
    SaveStore();
    RefreshSessions();
    RefreshSchedule();
    SelectListRow(m_sessions, i);
}

// ---------------------------------------------------------------------------
// Undoing a deleted session
//
// A session comes back whole - its blocks, their parameters, its hotkeys -
// which is the point of this: setting one up again from scratch is the thing
// nobody wants to do twice. What deliberately does not come back is whether it
// was running. Putting a document back is one thing; starting audio without
// being asked is another.
//
// This window has no status line, so an undo says what it did by landing the
// selection on the session it restored, which a screen reader reads out. The
// menu item says which removal it will undo before the key is pressed, which
// is the other half of knowing.
// ---------------------------------------------------------------------------

void MainFrame::CmdUndoSession()
{
    Removal r;
    if (!g_sessionUndo.PopUndo(r)) return;

    // The id it had may since have gone to a session made after it went, in
    // which case it takes a new one: an id belongs to the store, and two
    // sessions sharing one would be two sessions nothing could tell apart.
    // Written back into the record, so a redo can still find it.
    if (g_store.ById(r.session.id)) r.session.id = g_store.NewId();
    // Whether it was running does not come back, and that includes the mark
    // Resume at Startup goes by: a restored session must not start itself at
    // the next launch because of a run it had before it was deleted.
    r.session.wasRunning = false;

    // No position is recorded for a session, unlike a block: the list is kept
    // in name order, so where it lands is decided by what it is called.
    g_store.sessions.push_back(r.session);
    g_store.SortSessions();
    SaveStore();
    RefreshSessions();
    RefreshSchedule();
    m_sessions->SetFocus();
    SelectSessionById(r.session.id);

    g_sessionUndo.PushRedo(std::move(r));
}

void MainFrame::CmdRedoSession()
{
    Removal r;
    if (!g_sessionUndo.PopRedo(r)) return;

    // By id rather than by position, the list being in name order. Already
    // gone - deleted by hand since the undo - is not an error; there is simply
    // nothing left to take away.
    for (size_t i = 0; i < g_store.sessions.size(); ++i)
    {
        if (g_store.sessions[i].id != r.session.id) continue;

        StopSession(r.session.id);
        if (wxWindow* w = SessionWindowFor(r.session.id)) w->Destroy();
        g_store.sessions.erase(g_store.sessions.begin() + (ptrdiff_t)i);
        SaveStore();
        RefreshSessions();
        RefreshSchedule();
        SelectListRow(m_sessions, (int)i);
        break;
    }

    g_sessionUndo.PushUndo(std::move(r));
}

void MainFrame::CmdOpen()
{
    Session* s = SelectedSession();
    if (s) OpenSessionWindow(s->id);
}

void MainFrame::CmdRun()
{
    Session* s = SelectedSession();
    if (s) StartSession(this, s->id);
}

void MainFrame::CmdStop()
{
    Session* s = SelectedSession();
    if (s) StopSession(s->id);
}

// Ctrl+R: run the focused session, or stop it if it is already running.
void MainFrame::CmdToggle()
{
    Session* s = SelectedSession();
    if (!s) return;
    if (SessionRunning(s->id)) StopSession(s->id);
    else                       StartSession(this, s->id);
}

// Marks the focused session to be started the next time FastRoute launches.
// It is a per-session flag rather than an application setting, so it lives in
// sessions.json alongside everything else about that session.
void MainFrame::CmdAutoRun()
{
    Session* s = SelectedSession();
    if (!s) return;
    s->autoRun = !s->autoRun;
    if (s->autoRun) s->resumeRunning = false;    // "always" says it all
    const int id = s->id;
    SaveStore();
    RefreshSessions();
    RefreshSessionWindow(id);
}

// Marks the focused session to be started when FastRoute launches only if it
// was running when FastRoute last exited. Exclusive with Run at Startup, the
// one being "always" and this "only if".
void MainFrame::CmdResume()
{
    Session* s = SelectedSession();
    if (!s) return;
    s->resumeRunning = !s->resumeRunning;
    if (s->resumeRunning) s->autoRun = false;
    // One that Run at Startup started has not been noted as running.
    s->wasRunning = SessionRunning(s->id);
    const int id = s->id;
    SaveStore();
    RefreshSessions();
    RefreshSessionWindow(id);
}

// A hotkey that starts and stops this session, from anywhere or from here.
void MainFrame::CmdSessionHotkey()
{
    Session* s = SelectedSession();
    if (!s) return;

    const int id = s->id;
    Hotkey want = s->hotkey;
    if (!EditHotkey(this, FormatW(L"running the session %s", s->name.c_str()),
                    want, HF_SESSION))
        return;

    s = g_store.ById(id);
    if (!s) return;
    s->hotkey = want;
    SaveStore();          // which also re-registers everything
    RefreshSessions();
}

// ---------------------------------------------------------------------------

void MainFrame::CmdSchedNew()
{
    if (g_store.sessions.empty())
    {
        ErrorBox(this, L"There are no sessions to schedule yet. Make one first "
                       L"with Ctrl+N.");
        return;
    }

    ScheduleEvent e;
    e.id = g_store.NewEventId();
    Session* sel = SelectedSession();
    e.sessionId = sel ? sel->id : g_store.sessions[0].id;

    const time_t now = time(nullptr);
    struct tm t{};
    localtime_r(&now, &t);
    e.hour = t.tm_hour;
    e.minute = t.tm_min;

    if (!EditScheduleEvent(this, e)) return;

    g_store.events.push_back(e);
    SaveStore();
    RefreshSchedule();
    m_tabs->SetSelection(kTabSchedule);
    SelectListRow(m_sched, (int)g_store.events.size() - 1);
}

void MainFrame::CmdSchedEdit()
{
    ScheduleEvent* e = SelectedEvent();
    if (!e) return;

    const int id = e->id;
    ScheduleEvent want = *e;
    if (!EditScheduleEvent(this, want)) return;

    e = g_store.EventById(id);
    if (!e) return;
    *e = want;
    // Any stop already owed belonged to the old settings.
    SchedulerForget(e->id);
    SaveStore();
    RefreshSchedule();
}

void MainFrame::CmdSchedDelete()
{
    int i = m_sched->GetSelection();
    ScheduleEvent* e = SelectedEvent();
    if (!e) return;

    Session* s = g_store.ById(e->sessionId);
    if (!AskYesNo(this, FormatW(L"Delete the event that runs %s %s?",
                                s ? s->name.c_str() : L"a deleted session",
                                ScheduleWhenText(*e).c_str())))
        return;

    SchedulerForget(e->id);
    g_store.events.erase(g_store.events.begin() + i);
    SaveStore();
    RefreshSchedule();
    SelectListRow(m_sched, i);
}

void MainFrame::CmdSchedToggle()
{
    ScheduleEvent* e = SelectedEvent();
    if (!e) return;
    e->enabled = !e->enabled;
    if (!e->enabled) SchedulerForget(e->id);
    // Re-enabling should not make it think it slept through today.
    if (e->enabled) ScheduleMarkCurrent(*e);
    SaveStore();
    RefreshSchedule();
}

// ---------------------------------------------------------------------------

void MainFrame::OnMenu(wxCommandEvent& e)
{
    const int id = e.GetId();
    if (id <= IDM_FIRST || id >= IDM_LAST) { e.Skip(); return; }
    // From the event loop rather than from inside the menu's own event: a
    // screen reader may have chosen the item through AT-SPI, and a dialog
    // opened inside that call deadlocks. See common.h.
    CallAfter([this, id] { RunCommand(id); });
}

void MainFrame::RunCommand(int id)
{
    switch (id)
    {
    case IDM_SESSION_NEW:     CmdNew();    break;
    case IDM_SESSION_OPEN:    CmdOpen();   break;
    case IDM_SESSION_RUN:     CmdRun();    break;
    case IDM_SESSION_STOP:    CmdStop();   break;
    case IDM_SESSION_TOGGLE:  CmdToggle(); break;
    case IDM_SESSION_AUTORUN: CmdAutoRun(); break;
    case IDM_SESSION_RESUME: CmdResume(); break;
    case IDM_SESSION_HOTKEY:  CmdSessionHotkey(); break;
    case IDM_SESSION_OPENDIR:
    {
        // There is no block list in this window, so there is no selected block
        // to prefer - the session's first recorder is the one that opens.
        Session* s = SelectedSession();
        if (s) OpenRecordFolder(this, s->id, -1);
        break;
    }
    case IDM_SESSION_RENAME:  CmdRename(); break;
    case IDM_SESSION_DELETE:  CmdDelete(); break;
    case IDM_SESSION_UNDO:    CmdUndoSession(); break;
    case IDM_SESSION_REDO:    CmdRedoSession(); break;
    case IDK_UNDO:
    case IDK_REDO:
    {
        // Ctrl+Z belongs to a focused text field first, the same way Ctrl+C
        // does in the session window. The running field is read only, so
        // there it does nothing at all rather than undo a deletion the user
        // was not looking at.
        if (IsTextField(wxWindow::FindFocus())) break;
        if (id == IDK_UNDO) CmdUndoSession();
        else                       CmdRedoSession();
        break;
    }
    case IDM_SESSION_IMPORT:  ImportSession(this); break;
    case IDM_SESSION_EXPORT:
    {
        Session* s = SelectedSession();
        if (s) ExportSession(this, *s);
        break;
    }
    case IDM_HELP_ERRORS:     ShowErrorLogDialog(this); break;
    case IDM_APP_SETTINGS:    ShowSettingsDialog(this); break;
    case IDM_APP_VIRTUAL:     ShowVirtualDevicesDialog(this); break;
    case IDM_APP_HIDE:        HideToTray(this); break;
    case IDM_TRAY_SHOW:       ShowFromTray(this); break;
    case IDM_SCHED_NEW:       CmdSchedNew(); break;
    case IDM_SCHED_EDIT:      CmdSchedEdit(); break;
    case IDM_SCHED_DELETE:    CmdSchedDelete(); break;
    case IDM_SCHED_TOGGLE:    CmdSchedToggle(); break;
    case IDM_HELP_ABOUT:      ShowAboutDialog(this); break;
    case IDM_APP_EXIT:        Close(); break;
    default: break;
    }
}

void MainFrame::OnMenuOpen(wxMenuEvent& e)
{
    // The menu bar carries the same toggles, so it has to show the same state
    // the context menu does.
    if (wxMenuBar* bar = GetMenuBar())
    {
        Session* s = SelectedSession();
        bar->Check(IDM_SESSION_AUTORUN, s && s->autoRun);
        bar->Check(IDM_SESSION_RESUME, s && s->resumeRunning);
        ScheduleEvent* ev = SelectedEvent();
        bar->Check(IDM_SCHED_TOGGLE, ev && ev->enabled);
        const int editIdx = bar->FindMenu("Edit");
        if (editIdx != wxNOT_FOUND)
            NameUndoItems(bar->GetMenu((size_t)editIdx), g_sessionUndo,
                          IDM_SESSION_UNDO, IDM_SESSION_REDO);
    }
    e.Skip();
}

void MainFrame::ShowSessionMenu(bool fromKeyboard)
{
    Session* s = SelectedSession();
    const bool has = (s != nullptr);
    const bool running = has && SessionRunning(s->id);

    wxMenu m;
    m.Append(IDM_SESSION_OPEN, "&Open (Enter)")->Enable(has);
    m.Append(IDM_SESSION_RUN, "&Run\tCtrl+R")->Enable(has && !running);
    m.Append(IDM_SESSION_STOP, "S&top\tCtrl+R")->Enable(has && running);
    wxMenuItem* ar = m.AppendCheckItem(IDM_SESSION_AUTORUN, "Run at &Startup");
    ar->Enable(has);
    if (has) ar->Check(s->autoRun);
    wxMenuItem* re = m.AppendCheckItem(IDM_SESSION_RESUME, "Resume at Startup If It &Was Running");
    re->Enable(has);
    if (has) re->Check(s->resumeRunning);
    m.Append(IDM_SESSION_HOTKEY, "Hot&key...")->Enable(has);
    m.AppendSeparator();
    m.Append(IDM_SESSION_OPENDIR, "Open &Recording Folder\tCtrl+Shift+O")->Enable(has);
    m.AppendSeparator();
    m.Append(IDM_SESSION_NEW, "&New Session...\tCtrl+N");
    m.Append(IDM_SESSION_RENAME, "Re&name...\tF2")->Enable(has);
    m.Append(IDM_SESSION_DELETE, "&Delete (Del)")->Enable(has);
    m.AppendSeparator();
    m.Append(IDM_SESSION_EXPORT, "&Export to a File...\tCtrl+E")->Enable(has);
    m.Append(IDM_SESSION_IMPORT, "&Import from a File...\tCtrl+I");
    PopupAt(m_sessions, m, fromKeyboard);
}

void MainFrame::ShowSchedMenu(bool fromKeyboard)
{
    ScheduleEvent* e = SelectedEvent();
    const bool has = e != nullptr;

    wxMenu m;
    m.Append(IDM_SCHED_EDIT, "&Edit Event... (Enter)")->Enable(has);
    wxMenuItem* en = m.AppendCheckItem(IDM_SCHED_TOGGLE, "E&nabled");
    en->Enable(has);
    if (has) en->Check(e->enabled);
    m.Append(IDM_SCHED_DELETE, "&Delete Event (Del)")->Enable(has);
    m.AppendSeparator();
    m.Append(IDM_SCHED_NEW, "&New Event...\tCtrl+Shift+N");
    PopupAt(m_sched, m, fromKeyboard);
}

void MainFrame::OnSessionKey(wxKeyEvent& e)
{
    if (IsContextMenuKey(e)) { ShowSessionMenu(true); return; }
    if (e.GetModifiers() == wxMOD_NONE)
    {
        const int k = e.GetKeyCode();
        if (k == WXK_DELETE || k == WXK_NUMPAD_DELETE) { CmdDelete(); return; }
        // GTK's list activates a row on Space as well as Enter; here Space is
        // only a selection key, as it is in a Windows list.
        if (k == WXK_SPACE) return;
    }
    e.Skip();
}

void MainFrame::OnSchedKey(wxKeyEvent& e)
{
    if (IsContextMenuKey(e)) { ShowSchedMenu(true); return; }
    if (e.GetModifiers() == wxMOD_NONE)
    {
        const int k = e.GetKeyCode();
        if (k == WXK_DELETE || k == WXK_NUMPAD_DELETE) { CmdSchedDelete(); return; }
        if (k == WXK_SPACE) return;
    }
    e.Skip();
}

void MainFrame::OnClose(wxCloseEvent& e)
{
    // Before anything is taken apart, since the answer may be no. Alt+F4 and
    // the notification area's Exit both arrive here too, which is the point:
    // they are the two ways to exit by accident.
    if (e.CanVeto() && !ConfirmExitWhileRunning(this))
    {
        e.Veto();
        return;
    }

    m_schedTimer.Stop();
    m_runTimer.Stop();
    // Closing exits. Hiding is Ctrl+H, the menu item, or the hotkey, and
    // nothing else - a window that vanished on Alt+F4 would be a window people
    // could not get rid of.
    ForegroundWatchStop();
    TrayShutdown(this);
    CloseAllSessionWindows();
    StopAllSessions();
    std::wstring err;
    if (!g_store.Save(&err)) LogError(err);
    Destroy();
}

}   // namespace

// ---------------------------------------------------------------------------
// What app.h promises
// ---------------------------------------------------------------------------

wxFrame* CreateMainWindow()
{
    return new MainFrame();
}

void RequestExit()
{
    // Escape, which a dialog takes as Cancel, deliberately does nothing in the
    // main window: it is the main window rather than a dialog with something
    // to cancel, and pressed one window too many it would stop every session.
    // Exiting is the File menu, Alt+F4, or the notification area.
    if (g_main) g_main->Close(false);
}

void RefreshMainList()
{
    if (g_main) g_main->RefreshSessions();
}

void RefreshScheduleList()
{
    if (g_main) g_main->RefreshSchedule();
}

// ---------------------------------------------------------------------------
// Export and import one session
//
// A session as a file somebody can send to somebody else, which is what makes
// "set this up for me" a thing one person can do for another. The file is the
// same JSON a saved session is, so nothing here describes a block a second
// time and nothing can fall behind the document format.
//
// The one thing that does not travel is which devices a session points at: a
// device id is a PipeWire node name made on the machine the device was plugged
// into (or, from a Windows document, an endpoint GUID). The name is saved
// beside it, so an import looks for the name and adopts the id it finds here -
// and says plainly which blocks it could not place.
// ---------------------------------------------------------------------------

// A file name that cannot fail to be created, out of a session name that can
// hold anything the user typed. The Windows set of forbidden characters is
// kept, so a file exported here can be copied to a Windows machine as it is.
static std::wstring SafeFileName(const std::wstring& name)
{
    std::wstring out;
    for (wchar_t c : name)
    {
        if (wcschr(L"\\/:*?\"<>|", c)) out += L'-';
        else if (c >= L' ')            out += c;
    }
    while (!out.empty() && (out.back() == L'.' || out.back() == L' ')) out.pop_back();
    return out.empty() ? std::wstring(L"session") : out;
}

static const char* kSessionWildcard =
    "FastRoute session (*.fastroute)|*.fastroute|All files|*";

void ExportSession(wxWindow* owner, const Session& s)
{
    wxFileDialog dlg(owner, "Export the session to a file", wxEmptyString,
                     W(SafeFileName(s.name) + L"." + kSessionExt), kSessionWildcard,
                     wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
    if (dlg.ShowModal() != wxID_OK) return;

    std::wstring path = WStr(dlg.GetPath());
    // GTK's chooser does not add the extension for you.
    const std::wstring ext = std::wstring(L".") + kSessionExt;
    if (path.size() < ext.size() ||
        WCaseCompare(path.substr(path.size() - ext.size()), ext) != 0)
    {
        if (dlg.GetFilterIndex() == 0) path += ext;
    }

    std::wstring err;
    if (!WriteTextFileAtomic(path, SessionToText(s), &err))
    {
        ErrorBox(owner, err.empty() ? L"That file could not be written: " + path : err);
        return;
    }

    // Said rather than left silent: a dialog that closes with nothing on
    // screen is a dialog you cannot tell worked.
    InfoBox(owner, FormatW(L"\"%s\" was exported to:\n\n%s\n\n"
                           L"It holds %zu block%s. Anyone with FastRoute can "
                           L"import it with Ctrl+I.",
                           s.name.c_str(), path.c_str(), s.blocks.size(),
                           s.blocks.size() == 1 ? L"" : L"s"));
}

// Every device on this machine, both directions, as id and name. The one place
// this needs the sound system, which is why RepointDevices takes the list
// rather than going and getting it.
static std::vector<std::pair<std::wstring, std::wstring>> EndpointsHere()
{
    std::vector<std::pair<std::wstring, std::wstring>> out;
    for (bool render : { true, false })
        for (const AudioEndpoint& e : EnumEndpoints(render))
            out.push_back({ e.id, e.name });
    return out;
}

int ImportSession(wxWindow* owner)
{
    wxFileDialog dlg(owner, "Import a session from a file", wxEmptyString, wxEmptyString,
                     kSessionWildcard, wxFD_OPEN | wxFD_FILE_MUST_EXIST);
    if (dlg.ShowModal() != wxID_OK) return 0;
    const std::wstring path = WStr(dlg.GetPath());

    std::wstring text;
    if (!ReadTextFile(path, &text))
    {
        ErrorBox(owner, L"That file could not be read: " + path);
        return 0;
    }

    Session s;
    std::wstring err;
    if (!SessionFromText(text, s, &err))
    {
        ErrorBox(owner, err);
        return 0;
    }

    const ImportReport rep = RepointDevices(s, EndpointsHere());

    // A name already in use is not refused: two sessions may legitimately be
    // called the same thing, and renaming behind the user's back would be
    // worse than a duplicate they can see and rename.
    bool nameTaken = false;
    for (const Session& other : g_store.sessions)
        if (other.name == s.name) nameTaken = true;

    s.id = g_store.NewId();
    g_store.sessions.push_back(s);
    g_store.SortSessions();
    {
        std::wstring saveErr;
        if (!g_store.Save(&saveErr)) ErrorBox(owner, saveErr);
        RefreshItemHotkeys(g_mainWnd);
    }
    RefreshMainList();
    if (g_main) g_main->SelectSessionById(s.id);

    // What happened, in full. The devices are the part worth reading: a
    // session imported from another machine may be pointing at nothing.
    std::wstring said = FormatW(L"\"%s\" was imported, with %zu block%s.",
                                s.name.c_str(), s.blocks.size(),
                                s.blocks.size() == 1 ? L"" : L"s");
    if (rep.rematched == 1)
        said += L"\n\nOne block's device was found again by name and re-pointed "
                L"at this machine's copy of it.";
    else if (rep.rematched > 1)
        said += FormatW(L"\n\n%d blocks' devices were found again by name and "
                        L"re-pointed at this machine's copies of them.",
                        rep.rematched);
    if (!rep.unmatched.empty())
    {
        said += FormatW(L"\n\n%zu block%s pointing at a device this machine "
                        L"has not got, so %s need setting before the session "
                        L"will run:",
                        rep.unmatched.size(),
                        rep.unmatched.size() == 1 ? L" is" : L"s are",
                        rep.unmatched.size() == 1 ? L"it" : L"they");
        for (const std::wstring& n : rep.unmatched) said += L"\n  " + n;
    }
    if (nameTaken)
        said += L"\n\nAnother session is called that too. Press F2 to rename "
                L"this one.";

    InfoBox(owner, said);
    OpenSessionWindow(s.id);
    return s.id;
}
