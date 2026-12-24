#include "ui/common.h"

#include <wx/checklst.h>
#include <wx/dataview.h>

#include <algorithm>
#include <map>
#include <memory>

// ---------------------------------------------------------------------------
// Running engines, keyed by the stable session id
// ---------------------------------------------------------------------------

static std::map<int, std::unique_ptr<Engine>> g_engines;

bool SessionRunning(int sessionId)
{
    auto it = g_engines.find(sessionId);
    return it != g_engines.end() && it->second->Running();
}

bool AnySessionRunning()
{
    for (const auto& kv : g_engines)
        if (kv.second && kv.second->Running()) return true;
    return false;
}

// Remembers whether a session is running, in the document, for "Resume at
// Startup". Saved at once rather than at exit, so that a crash or a power cut
// leaves it saying what was running. Only somebody stopping a session clears
// it: StopAllSessions, which is what exiting does, does not come here.
static void NoteRunning(int sessionId, bool running)
{
    Session* s = g_store.ById(sessionId);
    if (!s || s->wasRunning == running) return;
    s->wasRunning = running;
    // Only a session that resumes needs it on disk this moment; for the rest
    // it rides along with the next save, and starting and stopping does not
    // rewrite the document for nothing.
    if (!s->resumeRunning) return;
    std::wstring err;
    if (!g_store.Save(&err))
        LogError(err.empty() ? L"The settings could not be saved." : err);
}

static bool StartSessionInto(int sessionId, std::wstring* err)
{
    Session* s = g_store.ById(sessionId);
    if (!s)
    {
        if (err) *err = L"That session no longer exists.";
        return false;
    }

    StopSession(sessionId);

    std::unique_ptr<Engine> e(new Engine());
    if (!e->Start(*s, err)) return false;

    g_engines[sessionId] = std::move(e);
    NoteRunning(sessionId, true);
    NotifySessionStateChanged(sessionId);
    return true;
}

bool StartSession(wxWindow* owner, int sessionId)
{
    std::wstring err;
    if (StartSessionInto(sessionId, &err)) return true;
    ErrorBox(owner, err.empty() ? L"The session could not be started." : err);
    return false;
}

bool StartSessionSilently(int sessionId, std::wstring* err)
{
    return StartSessionInto(sessionId, err);
}

void StopSession(int sessionId)
{
    auto it = g_engines.find(sessionId);
    if (it == g_engines.end()) return;
    it->second->Stop();
    g_engines.erase(it);
    NoteRunning(sessionId, false);
    NotifySessionStateChanged(sessionId);
}

void StopAllSessions()
{
    for (auto& kv : g_engines) kv.second->Stop();
    g_engines.clear();
}

bool SessionStatus(int sessionId, Engine::Status* st)
{
    auto it = g_engines.find(sessionId);
    if (it == g_engines.end()) return false;
    it->second->GetStatus(st);
    return true;
}

void ApplyLiveEditQuiet(int sessionId)
{
    auto it = g_engines.find(sessionId);
    Session* s = g_store.ById(sessionId);
    if (it == g_engines.end() || !s) return;

    std::wstring err;
    bool intact = true;
    if (it->second->ApplySession(*s, &err, &intact)) return;

    if (!intact) StopSession(sessionId);
    LogError(err.empty() ? L"A change could not be applied to a running session."
                         : err);
}

bool PerformBlockAction(int sessionId, int blockIndex, int action)
{
    auto it = g_engines.find(sessionId);
    if (it == g_engines.end()) return false;
    return it->second->PerformAction(blockIndex, action);
}

bool ApplyLiveEdit(wxWindow* owner, int sessionId)
{
    auto it = g_engines.find(sessionId);
    Session* s = g_store.ById(sessionId);
    if (it == g_engines.end() || !s) return true;      // not running, nothing to push

    std::wstring err;
    bool intact = true;
    if (it->second->ApplySession(*s, &err, &intact)) return true;

    // If the rebuild failed before touching anything, the session is still
    // playing the previous graph; otherwise it is in no fit state to continue.
    if (!intact) StopSession(sessionId);
    ErrorBox(owner, err.empty() ? L"The change could not be applied." : err);
    return false;
}

void RunStartupSessions()
{
    for (const Session& s : g_store.sessions)
    {
        // Always, or only because it was running when FastRoute last exited.
        if (!StartsAtLaunch(s)) continue;

        std::unique_ptr<Engine> e(new Engine());
        std::wstring err;
        if (!e->Start(s, &err))
        {
            // No box: FastRoute can easily come up before the application a
            // session captures, and a dialog to dismiss at every login is the
            // wrong way to say so. It goes to the log, under Help. A session
            // resuming keeps its mark, so it is tried again next time rather
            // than forgotten because the first try came too early.
            LogError(FormatW(s.autoRun ? L"%s is set to run at startup but did not: %s"
                                       : L"%s was running when FastRoute exited, but "
                                         L"did not start again: %s",
                             s.name.c_str(),
                             err.empty() ? L"it could not be started." : err.c_str()));
            continue;
        }
        g_engines[s.id] = std::move(e);
    }
    RefreshMainList();
    // These started without going through NotifySessionStateChanged, and a
    // block action's hotkey is only registered while its session runs - so
    // without this a session that runs at startup would have none of its
    // action keys until it was next stopped and started.
    if (g_mainWnd) RefreshItemHotkeys(g_mainWnd);
}

void NotifySessionStateChanged(int sessionId)
{
    RefreshMainList();
    RefreshSessionWindow(sessionId);
    // A block action's hotkey is only registered while its session runs, so
    // the table has to be rebuilt when that changes. Guarded on the window
    // because the registrations are owned by it.
    if (g_mainWnd) RefreshItemHotkeys(g_mainWnd);
}

// ---------------------------------------------------------------------------
// The session window
// ---------------------------------------------------------------------------

class SessionFrame;
static std::map<int, SessionFrame*> g_windows;

// What one block is called, for anything said about it: its own name when it
// has been given one, and its type when it has not.
static std::wstring NameOf(const Block& b)
{
    return b.label.empty() ? b.TypeName() : b.label;
}

static const wchar_t* KindName(BlockKind k)
{
    switch (k)
    {
    case BlockKind::Input:  return L"Input";
    case BlockKind::Effect: return L"Effect";
    default:                return L"Output";
    }
}

// ---------------------------------------------------------------------------
// The block clipboard
//
// A block of its own rather than the system clipboard, and deliberately. A cut
// is destructive, so what comes back has to be exactly what went in - and a
// block carries plugin parameter values, ten EQ bands and four hotkeys, which
// a round trip through text could quietly lose a corner of. It is process
// wide, so a block cut in one session window pastes into another.
//
// Sharing a block with someone else is what exporting a session is for.
// ---------------------------------------------------------------------------
static Block g_clip;
static bool  g_clipHas = false;

// ---------------------------------------------------------------------------
// Blocks that have been removed and could be put back
//
// Per session rather than per window: Ctrl+Z in one session must never reach
// into another, and closing a session window and opening it again should not
// lose what it remembered.
// ---------------------------------------------------------------------------
static std::map<int, UndoStack> g_blockUndo;

// Set while an undo or a redo is the edit being made. CommitEdit throws the
// redo side away for every other edit - a redo holds positions in a list that
// no longer exists - and this is how it tells its own work apart.
static bool g_undoing = false;

void ForgetBlockUndo(int sessionId)
{
    g_blockUndo.erase(sessionId);
}

// Taken before the erase, and with the whole block: its parameters are what
// nobody wants to set up twice, which is the reason any of this exists.
static void RecordRemoval(const Session& s, size_t at, const wchar_t* verb)
{
    if (at >= s.blocks.size()) return;

    Removal r;
    r.sessionId = s.id;
    r.at = at;
    r.block = s.blocks[at];
    r.name = NameOf(r.block);
    r.verb = verb;
    g_blockUndo[s.id].Record(std::move(r));
}

// Which groups in the library tree a person has shut, as the settings keep
// them. Collapsed rather than expanded is what is stored, so a group that did
// not exist when the setting was written arrives open.
static bool LibraryGroupShut(const wchar_t* cat)
{
    for (const std::wstring& c : g_store.settings.libraryCollapsed)
        if (c == cat) return true;
    return false;
}

// ---------------------------------------------------------------------------
// The library tree's model
//
// A data view with one plain text column rather than wxDataViewTreeCtrl,
// whose rows carry an icon beside the text: GTK reports the icon as a cell of
// its own, and a screen reader then meets an empty cell before every name.
// ---------------------------------------------------------------------------
struct LibNode
{
    wxString text;
    int index = -1;          // into the library, or -1 for a heading or a note
    bool group = false;
    LibNode* parent = nullptr;
    std::vector<std::unique_ptr<LibNode>> children;
};

class LibraryModel : public wxDataViewModel
{
public:
    LibNode* AddGroup(const wxString& text)
    {
        auto n = std::make_unique<LibNode>();
        n->text = text;
        n->group = true;
        m_roots.push_back(std::move(n));
        return m_roots.back().get();
    }
    void AddItem(LibNode* group, const wxString& text, int index)
    {
        auto n = std::make_unique<LibNode>();
        n->text = text;
        n->index = index;
        n->parent = group;
        group->children.push_back(std::move(n));
    }
    void Clear() { m_roots.clear(); }

    static LibNode* NodeOf(const wxDataViewItem& item)
    {
        return static_cast<LibNode*>(item.GetID());
    }
    static wxDataViewItem ItemOf(const LibNode* n)
    {
        return wxDataViewItem(const_cast<LibNode*>(n));
    }

    unsigned GetColumnCount() const override { return 1; }
    wxString GetColumnType(unsigned) const override { return "string"; }

    void GetValue(wxVariant& v, const wxDataViewItem& item, unsigned) const override
    {
        const LibNode* n = NodeOf(item);
        v = n ? n->text : wxString();
    }
    bool SetValue(const wxVariant&, const wxDataViewItem&, unsigned) override { return false; }

    wxDataViewItem GetParent(const wxDataViewItem& item) const override
    {
        const LibNode* n = NodeOf(item);
        return (n && n->parent) ? ItemOf(n->parent) : wxDataViewItem();
    }
    bool IsContainer(const wxDataViewItem& item) const override
    {
        const LibNode* n = NodeOf(item);
        return !n || n->group;
    }
    unsigned GetChildren(const wxDataViewItem& item, wxDataViewItemArray& out) const override
    {
        const LibNode* n = NodeOf(item);
        const auto& list = n ? n->children : m_roots;
        for (const auto& c : list) out.Add(ItemOf(c.get()));
        return (unsigned)list.size();
    }

private:
    std::vector<std::unique_ptr<LibNode>> m_roots;
};

class SessionFrame : public wxFrame
{
public:
    explicit SessionFrame(int sessionId);
    ~SessionFrame() override;

    int Id() const { return m_id; }
    void RefreshAll();
    void FocusList() { m_list->SetFocus(); }
    int  SelectedBlock() const { return m_list->GetSelection(); }
    void SelectBlock(int i) { SelectListRow(m_list, i); }
    void SayInStatus(const std::wstring& text) { SetLabelIfChanged(m_state, W(text)); }
    // Apply, from inside a block's parameter dialog.
    bool ApplyEdit();

private:
    void BuildMenus();
    void BuildLibraryTree();
    void RememberLibraryGroups();

    std::wstring StateLine() const;
    std::wstring TimesText() const;

    void CommitEdit();
    void CmdRenameBlock();
    void CmdAddBlock();
    void CmdEditBlock();
    void SetBlockEnabled(int i, bool on);
    void CmdToggleBlock();
    void CmdBlockActions();
    void CmdBlockHotkey();
    void CmdSessionHotkey();
    void CmdRemoveBlock();
    void CmdNudgeVolume(int delta);
    void CmdMoveBlock(int delta);
    void CmdCopyBlock(bool cut);
    void CmdUndoBlock();
    void CmdRedoBlock();
    void CmdPasteBlock(bool above);
    void CmdRun();
    void CmdAutoRun();
    void CmdResume();
    void CmdToggle();

    bool PassClipboardKey(int which);
    void OnMenu(wxCommandEvent& e);
    void RunCommand(int id);
    void OnMenuOpen(wxMenuEvent& e);
    void OnListKey(wxKeyEvent& e);
    void OnTreeKey(wxKeyEvent& e);
    void ShowBlockMenu(bool fromKeyboard);
    void ShowLibraryMenu(bool fromKeyboard);
    void AddSessionItems(wxMenu& m, bool running, const Session& s);
    void OnTimer(wxTimerEvent&);

    int m_id;
    wxDataViewCtrl* m_tree = nullptr;
    wxObjectDataPtr<LibraryModel> m_model;
    wxCheckListBox* m_list = nullptr;
    wxStaticText* m_state = nullptr;
    wxTextCtrl* m_times = nullptr;
    wxTimer m_timer;

    // What the tree's rows index into. Rebuilt with the tree, and read by the
    // add command, so the two cannot disagree about what row 7 is.
    std::vector<LibraryItem> m_library;
    std::vector<std::pair<wxDataViewItem, std::wstring>> m_groups;

    // Building the tree expands groups itself, and that sends the same event
    // a person toggling one does. Reading the tree back halfway through
    // building it would see only the groups inserted so far and conclude the
    // rest are shut - which would then be saved over the real setting.
    bool m_buildingLibrary = false;
};

SessionFrame::SessionFrame(int sessionId)
    : wxFrame(nullptr, wxID_ANY, "Session", wxDefaultPosition, wxSize(820, 560)),
      m_id(sessionId), m_timer(this)
{
    SetIcon(AppIcon());
    BuildMenus();

    auto* panel = new wxPanel(this);
    auto* top = new wxBoxSizer(wxVERTICAL);
    auto* row = new wxBoxSizer(wxHORIZONTAL);

    auto* left = new wxBoxSizer(wxVERTICAL);
    left->Add(new wxStaticText(panel, wxID_ANY, "Blocks &library:"), 0, wxBOTTOM, 4);
    m_tree = new wxDataViewCtrl(panel, wxID_ANY, wxDefaultPosition, wxSize(240, -1),
                                wxDV_SINGLE | wxDV_NO_HEADER);
    m_model = new LibraryModel();
    m_tree->AssociateModel(m_model.get());
    m_tree->AppendTextColumn("Block", 0, wxDATAVIEW_CELL_INERT, 220);
    left->Add(m_tree, 1, wxEXPAND);
    row->Add(left, 1, wxEXPAND | wxRIGHT, 8);

    auto* right = new wxBoxSizer(wxVERTICAL);
    right->Add(new wxStaticText(panel, wxID_ANY, "Session &blocks, in pipeline order:"),
               0, wxBOTTOM, 4);
    // Real check boxes: Space toggles them, and screen readers announce the
    // checked state as part of the row. A list box rather than a list control
    // with columns, because on GTK the list control is drawn by wxWidgets
    // itself and a screen reader finds nothing in it; each row says its
    // columns in order instead.
    m_list = new wxCheckListBox(panel, wxID_ANY);
    right->Add(m_list, 1, wxEXPAND);
    row->Add(right, 2, wxEXPAND);

    top->Add(row, 1, wxEXPAND | wxALL, 8);

    m_state = new wxStaticText(panel, wxID_ANY, "Stopped.", wxDefaultPosition, wxDefaultSize,
                               wxST_NO_AUTORESIZE);
    top->Add(m_state, 0, wxEXPAND | wxLEFT | wxRIGHT, 8);

    top->Add(new wxStaticText(panel, wxID_ANY, "&Times:"), 0, wxLEFT | wxRIGHT | wxTOP, 8);
    m_times = MakeReadOnlyText(panel, 3);
    top->Add(m_times, 0, wxEXPAND | wxALL, 8);

    panel->SetSizer(top);

    // The accelerators of the Windows build's IDR_SESSION_MENU table. They
    // are taken before the focused control sees the key, which is what
    // TranslateAccelerator did; the menu's own GTK shortcuts would come after
    // the control, and a list takes Ctrl+Up for itself.
    wxAcceleratorEntry acc[] = {
        { wxACCEL_CTRL, 'R', IDM_SESS_TOGGLE },
        { wxACCEL_CTRL, 'X', IDK_CUT },
        { wxACCEL_CTRL, 'C', IDK_COPY },
        { wxACCEL_CTRL, 'V', IDK_PASTE },
        { wxACCEL_CTRL | wxACCEL_SHIFT, 'V', IDK_PASTE_ABOVE },
        { wxACCEL_NORMAL, WXK_F2, IDM_BLOCK_RENAME },
        { wxACCEL_CTRL, WXK_UP, IDM_BLOCK_UP },
        { wxACCEL_CTRL, WXK_DOWN, IDM_BLOCK_DOWN },
        { wxACCEL_ALT, WXK_UP, IDM_BLOCK_VOL_UP },
        { wxACCEL_ALT, WXK_DOWN, IDM_BLOCK_VOL_DOWN },
        { wxACCEL_CTRL, 'H', IDM_APP_HIDE },
        { wxACCEL_CTRL, ',', IDM_APP_SETTINGS },
        { wxACCEL_CTRL | wxACCEL_SHIFT, 'O', IDM_SESSION_OPENDIR },
        { wxACCEL_CTRL, 'E', IDM_SESSION_EXPORT },
        { wxACCEL_CTRL, 'Z', IDK_UNDO },
        { wxACCEL_CTRL, 'Y', IDK_REDO },
        { wxACCEL_CTRL | wxACCEL_SHIFT, 'Z', IDK_REDO },
        { wxACCEL_NORMAL, WXK_ESCAPE, IDM_SESS_CLOSE },
    };
    SetAcceleratorTable(wxAcceleratorTable(WXSIZEOF(acc), acc));

    Bind(wxEVT_MENU, &SessionFrame::OnMenu, this);
    Bind(wxEVT_MENU_OPEN, &SessionFrame::OnMenuOpen, this);
    Bind(wxEVT_TIMER, &SessionFrame::OnTimer, this);
    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent&) { Destroy(); });

    m_list->Bind(wxEVT_KEY_DOWN, &SessionFrame::OnListKey, this);
    // Deferred, like every command here: see CallAfter in common.h.
    m_list->Bind(wxEVT_LISTBOX_DCLICK, [this](wxCommandEvent&) { CallAfter([this] { CmdEditBlock(); }); });
    m_list->Bind(wxEVT_CHECKLISTBOX, [this](wxCommandEvent& e) {
        const int i = e.GetInt();
        const bool on = m_list->IsChecked((unsigned)i);
        CallAfter([this, i, on] { SetBlockEnabled(i, on); });
    });
    m_list->Bind(wxEVT_CONTEXT_MENU, [this](wxContextMenuEvent& e) {
        ShowBlockMenu(e.GetPosition() == wxDefaultPosition);
    });

    m_tree->Bind(wxEVT_KEY_DOWN, &SessionFrame::OnTreeKey, this);
    m_tree->Bind(wxEVT_DATAVIEW_ITEM_ACTIVATED, [this](wxDataViewEvent&) { CallAfter([this] { CmdAddBlock(); }); });
    m_tree->Bind(wxEVT_DATAVIEW_ITEM_CONTEXT_MENU, [this](wxDataViewEvent&) {
        ShowLibraryMenu(false);
    });
    // A group opened or shut, however it was done. The arrow keys are the way
    // a keyboard gets at this and they do not come through the Enter handler,
    // so the event is what to listen to.
    m_tree->Bind(wxEVT_DATAVIEW_ITEM_EXPANDED, [this](wxDataViewEvent&) { RememberLibraryGroups(); });
    m_tree->Bind(wxEVT_DATAVIEW_ITEM_COLLAPSED, [this](wxDataViewEvent&) { RememberLibraryGroups(); });

    BuildLibraryTree();
    RefreshAll();
    m_timer.Start(750);
    LinkMnemonicLabels(this);
    // After the window is up: GTK gives the focus to the first control it
    // finds when a window is first shown, whatever was asked for before.
    FocusAfterShow(m_list);
}

SessionFrame::~SessionFrame()
{
    m_timer.Stop();
    g_windows.erase(m_id);
    std::wstring err;
    if (!g_store.Save(&err)) ErrorBox(nullptr, err);
    RefreshMainList();
}

void SessionFrame::BuildMenus()
{
    auto* bar = new wxMenuBar();

    // Enter, Space and Delete are written into the item text rather than as
    // shortcuts: GTK would make a menu shortcut of a bare key work from every
    // control in the window, so Delete in the times field would remove a
    // block. The block list handles all three itself.
    auto* block = new wxMenu();
    block->Append(IDM_BLOCK_ADD, "&Add Selected Library Block (Enter)");
    block->Append(IDM_BLOCK_EDIT, "&Edit Parameters... (Enter)");
    block->Append(IDM_BLOCK_RENAME, "Re&name...\tF2");
    block->AppendCheckItem(IDM_BLOCK_TOGGLE, "E&nabled (Space)");
    block->Append(IDM_BLOCK_REMOVE, "&Remove (Del)");
    block->AppendSeparator();
    block->Append(IDM_BLOCK_CUT, "&Cut\tCtrl+X");
    block->Append(IDM_BLOCK_COPY, "Cop&y\tCtrl+C");
    block->Append(IDM_BLOCK_PASTE, "Paste Be&low\tCtrl+V");
    block->Append(IDM_BLOCK_PASTE_ABOVE, "Paste Abo&ve\tCtrl+Shift+V");
    block->AppendSeparator();
    block->Append(IDM_BLOCK_UP, "Move &Up\tCtrl+Up");
    block->Append(IDM_BLOCK_DOWN, "Move &Down\tCtrl+Down");
    block->AppendSeparator();
    block->Append(IDM_BLOCK_VOL_UP, "Volume U&p\tAlt+Up");
    block->Append(IDM_BLOCK_VOL_DOWN, "Volume Do&wn\tAlt+Down");
    block->AppendSeparator();
    block->Append(IDM_BLOCK_HOTKEY, "Hot&key...");
    block->Append(IDM_BLOCK_ACTIONS, "Action Hot&keys...");
    bar->Append(block, "&Block");

    auto* edit = new wxMenu();
    edit->Append(IDM_BLOCK_UNDO, "&Undo\tCtrl+Z");
    edit->Append(IDM_BLOCK_REDO, "&Redo\tCtrl+Y");
    bar->Append(edit, "&Edit");

    auto* sess = new wxMenu();
    sess->Append(IDM_SESS_RUN, "&Run\tCtrl+R");
    sess->Append(IDM_SESS_STOP, "S&top\tCtrl+R");
    sess->AppendCheckItem(IDM_SESSION_AUTORUN, "Run at &Startup");
    sess->AppendCheckItem(IDM_SESSION_RESUME, "Resume at Startup If It &Was Running");
    sess->Append(IDM_SESSION_HOTKEY, "Hot&key...");
    sess->AppendSeparator();
    sess->Append(IDM_SESSION_OPENDIR, "Open &Recording Folder\tCtrl+Shift+O");
    sess->Append(IDM_SESSION_EXPORT, "&Export to a File...\tCtrl+E");
    sess->AppendSeparator();
    sess->Append(IDM_APP_HIDE, "&Hide to Tray\tCtrl+H");
    sess->Append(IDM_APP_SETTINGS, "Settin&gs...\tCtrl+,");
    sess->AppendSeparator();
    sess->Append(IDM_SESS_CLOSE, "&Close\tEsc");
    bar->Append(sess, "&Session");

    SetMenuBar(bar);
}

// ---------------------------------------------------------------------------
// The blocks library
// ---------------------------------------------------------------------------

void SessionFrame::BuildLibraryTree()
{
    m_buildingLibrary = true;
    m_model->Clear();
    m_groups.clear();

    // The library is rebuilt every time, because half of it can change without
    // this window knowing: a plugin scan in Settings adds to the external
    // effects, and the tree has to pick that up the next time it is drawn.
    m_library = BuildLibrary();

    for (const wchar_t* cat : LibraryCategories())
    {
        LibNode* parent = m_model->AddGroup(W(cat));
        m_groups.push_back({ LibraryModel::ItemOf(parent), cat });

        int shown = 0;
        for (size_t i = 0; i < m_library.size(); ++i)
        {
            if (m_library[i].category != cat) continue;
            // A block this machine cannot run is not shown at all. Offering it
            // and then refusing at run time would be worse.
            if (!BlockTypeAvailable(m_library[i].typeId)) continue;
            m_model->AddItem(parent, W(m_library[i].name), (int)i);
            ++shown;
        }

        // An empty group would read as a dead end. Saying why, and where to
        // go, is worth the one line it costs.
        if (shown == 0 && wcscmp(cat, L"External Effects") == 0)
            m_model->AddItem(parent,
                             "(no plugins found - add a folder in Settings and scan)", -1);
    }
    m_model->Cleared();

    for (size_t g = 0; g < m_groups.size(); ++g)
        if (!LibraryGroupShut(m_groups[g].second.c_str())) m_tree->Expand(m_groups[g].first);
    wxDataViewItem first = m_groups.empty() ? wxDataViewItem() : m_groups[0].first;

    // Put the caret on the first group. Without this it lands wherever the
    // control happens to leave it, which is not the top and is not the same
    // thing twice - and for anybody reading the window aloud, the first thing
    // read should be the first thing in it.
    if (first.IsOk())
    {
        m_tree->Select(first);
        m_tree->SetCurrentItem(first);
    }
    m_buildingLibrary = false;
}

// Reads the groups back out of the tree and remembers which are shut, so the
// state survives closing the window.
void SessionFrame::RememberLibraryGroups()
{
    if (m_buildingLibrary) return;

    std::vector<std::wstring> shut;
    for (const auto& g : m_groups)
        if (!m_tree->IsExpanded(g.first)) shut.push_back(g.second);

    if (shut == g_store.settings.libraryCollapsed) return;
    g_store.settings.libraryCollapsed = shut;
    g_store.Save();
}

// ---------------------------------------------------------------------------
// What the window says
// ---------------------------------------------------------------------------

std::wstring SessionFrame::StateLine() const
{
    Session* s = g_store.ById(m_id);
    if (!s) return L"";

    size_t off = 0;
    for (const Block& b : s->blocks) if (!b.enabled) ++off;

    std::wstring line;
    Engine::Status st;
    if (SessionRunning(m_id) && SessionStatus(m_id, &st))
    {
        line = FormatW(L"Running at %d Hz, about %d ms latency (%d out, %d in%s). "
                       L"Press Ctrl+R to stop.",
                       st.rate, st.outMs + st.inMs + st.fxMs, st.outMs, st.inMs,
                       st.fxMs ? FormatW(L", %d effects", st.fxMs).c_str() : L"");
        // Only worth saying when an input is not actually running at the rate
        // it claims; ordinary clock drift sits far below this.
        if (st.inRatio > 1.002 || st.inRatio < 0.998)
            line += FormatW(L"  Input resampled %.3fx.", st.inRatio);
        if (st.glitches)
            line += FormatW(L"  %u dropouts.", st.glitches);
        // A block pointed at the foreground has no other way of saying what it
        // has hold of, and in follow mode that is the one thing worth knowing.
        if (!st.following.empty())
            line += FormatW(L"  Capturing %s.", st.following.c_str());
        // There is no level meter to look at, so a gate holding off has to be
        // said out loud, or a recorder skipping silence looks like a fault.
        if (st.recFiles)
            line += FormatW(L"  Recording%s, %d file%s so far.",
                            st.recSkipping ? L" paused below the silence threshold" : L"",
                            st.recFiles, st.recFiles == 1 ? L"" : L"s");
    }
    else
        line = L"Stopped. Press Ctrl+R to run.";

    if (off) line += FormatW(L"  %zu of %zu blocks disabled.", off, s->blocks.size());
    if (s->autoRun) line += L"  Runs at startup.";
    else if (s->resumeRunning) line += L"  Resumes at startup if it was running.";
    return line;
}

// The times field, which is a read only text rather than a label so a screen
// reader can walk it a line at a time. Written on the same timer as the status
// line, and left saying so when nothing is running: an empty box reads as a
// fault rather than as a session that is stopped.
std::wstring SessionFrame::TimesText() const
{
    Engine::Status st;
    if (!SessionRunning(m_id) || !SessionStatus(m_id, &st))
        return L"Not running.";

    std::wstring out = FormatW(L"Running for %s", DurationText(st.runSeconds).c_str());

    if (st.recFiles > 0)
    {
        // Recorded time is not running time: the silence gate can hold off for
        // most of a session, and the difference is the whole point of it.
        out += FormatW(L"\nRecorded %s into %d file%s",
                       DurationText(st.recSeconds).c_str(),
                       st.recFiles, st.recFiles == 1 ? L"" : L"s");
        if (st.recBytes > 0)
            out += FormatW(L"\nCurrent file %s", SizeText(st.recBytes).c_str());
        if (st.recSkipping)
            out += L"\nHolding off: the audio is below the silence threshold.";
    }

    // Anything a block wants to say for itself, one line each. A buffer that
    // has been rewound is the case this exists for: there is nothing else on
    // screen that would say so.
    for (const std::wstring& line : st.blockStatus)
        out += L"\n" + line;

    return out;
}

void SessionFrame::RefreshAll()
{
    Session* s = g_store.ById(m_id);
    if (!s) return;

    SetTitle(W(s->name + L" - FastRoute Session"));

    // A row says its columns in order: block, kind, parameters, hotkey.
    std::vector<wxString> rows;
    for (const Block& b : s->blocks)
    {
        std::wstring row = b.TypeName() + L", " + KindName(b.Kind());
        const std::wstring params = b.ParamSummary();
        if (!params.empty()) row += L", " + params;
        if (b.hotkey.Set()) row += L", " + HotkeyScopeText(b.hotkey);
        rows.push_back(W(row));
    }
    SyncListBox(m_list, rows);
    for (size_t i = 0; i < s->blocks.size(); ++i)
        if (m_list->IsChecked((unsigned)i) != s->blocks[i].enabled)
            m_list->Check((unsigned)i, s->blocks[i].enabled);

    SayInStatus(StateLine());
    SetTextIfChanged(m_times, W(TimesText()));
}

void SessionFrame::OnTimer(wxTimerEvent&)
{
    // Refresh the latency reading, but leave any one-off message (such as
    // "Added ...") on screen until the next real state change.
    const wxString cur = m_state->GetLabelText();
    if (cur.StartsWith("Running") || cur.StartsWith("Stopped")) SayInStatus(StateLine());

    // The times always refresh: a clock that stopped because a one off
    // message is on screen would be worse than useless. Only written when it
    // has actually changed, so nothing is announced twice a second for saying
    // the same thing.
    SetTextIfChanged(m_times, W(TimesText()));
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

// Every edit takes the same path: persist it, push it into the running graph
// if there is one, then redraw. Nothing here needs the session to be stopped.
void SessionFrame::CommitEdit()
{
    // Any edit other than an undo or a redo makes a redo meaningless, the
    // positions it holds being positions in the list as it was. The undo side
    // is deliberately kept: "I deleted a block, did some other work, and now I
    // want it back" is the whole reason for having this.
    if (!g_undoing) g_blockUndo[m_id].ClearRedo();

    std::wstring err;
    if (!g_store.Save(&err)) ErrorBox(this, err);
    RefreshItemHotkeys(g_mainWnd);
    ApplyLiveEdit(this, m_id);
    RefreshSessionWindow(m_id);
    RefreshMainList();
}

// A name of the user's own for one block. Two Gain blocks in a session are
// otherwise told apart only by where they sit in the list, which is a poor way
// to find the one you meant. Clearing the name puts the block type back.
void SessionFrame::CmdRenameBlock()
{
    Session* s = g_store.ById(m_id);
    if (!s) return;

    int i = SelectedBlock();
    if (i < 0 || (size_t)i >= s->blocks.size()) return;

    // Starts from whatever it is called now, so renaming a block that has
    // never been named begins from its type rather than from nothing. The
    // prompt takes an empty name, which is how a name is cleared.
    std::wstring name = s->blocks[(size_t)i].label.empty()
                            ? s->blocks[(size_t)i].TypeName()
                            : s->blocks[(size_t)i].label;
    const std::wstring wasType = s->blocks[(size_t)i].typeId;
    if (!PromptForName(this, L"Rename Block",
                       L"Block &name (leave empty for the block type):", name, true))
        return;

    // Found again: the prompt is modal, but a global hotkey still runs under
    // it, and can have changed the document while the name was being typed.
    s = g_store.ById(m_id);
    if (!s || (size_t)i >= s->blocks.size() || s->blocks[(size_t)i].typeId != wasType)
        return;
    Block& b = s->blocks[(size_t)i];

    name = Trim(name);
    const BlockType* t = FindBlockType(b.typeId);
    // Typing the type's own name back in is the same as not naming it.
    if (t && name == t->name) name.clear();
    b.label = name;

    CommitEdit();
    SelectBlock(i);
    SayInStatus(b.label.empty()
                    ? FormatW(L"Block name cleared. It is a %s.", b.TypeName().c_str())
                    : FormatW(L"Block renamed to %s.", b.label.c_str()));
}

void SessionFrame::CmdAddBlock()
{
    Session* s = g_store.ById(m_id);
    if (!s) return;

    wxDataViewItem sel = m_tree->GetSelection();
    if (!sel.IsOk()) sel = m_tree->GetCurrentItem();
    if (!sel.IsOk()) return;

    const LibNode* node = LibraryModel::NodeOf(sel);
    const int index = node ? node->index : -1;
    if (index < 0)
    {
        // A group was selected; open or shut it instead of adding.
        // Remembering it is the expand event's job, which catches the arrow
        // keys too.
        if (node && node->group)
        {
            if (m_tree->IsExpanded(sel)) m_tree->Collapse(sel);
            else                         m_tree->Expand(sel);
        }
        return;
    }

    if ((size_t)index >= m_library.size()) return;
    const LibraryItem& t = m_library[(size_t)index];

    Block b;
    InitBlockFrom(b, t);

    s->blocks.push_back(b);
    CommitEdit();

    // Focus stays on the library tree so several blocks can be added in a row.
    SelectBlock((int)s->blocks.size() - 1);
    SayInStatus(FormatW(L"Added %s. %zu blocks in this session.",
                        t.name.c_str(), s->blocks.size()));
}

void SessionFrame::CmdEditBlock()
{
    Session* s = g_store.ById(m_id);
    if (!s) return;

    int i = SelectedBlock();
    if (i < 0 || (size_t)i >= s->blocks.size()) return;

    if (!EditBlockParams(this, s->blocks[(size_t)i])) return;

    // The dialog may have been open long enough for the session to have gone.
    if (!g_store.ById(m_id)) return;
    CommitEdit();
    SelectBlock(i);
}

// Apply, from inside a block's parameter dialog. The same commit closing it
// would do: saved, pushed into the running graph, and both windows brought up
// to date. The dialog is modal and sits on top of this one, so the list is
// rebuilt behind it and the selection put back, ready for when it does close.
bool SessionFrame::ApplyEdit()
{
    if (!g_store.ById(m_id)) return false;

    const int sel = SelectedBlock();

    std::wstring err;
    bool ok = g_store.Save(&err);
    if (!ok) ErrorBox(this, err);
    RefreshItemHotkeys(g_mainWnd);
    if (!ApplyLiveEdit(this, m_id)) ok = false;
    RefreshSessionWindow(m_id);
    RefreshMainList();
    if (sel >= 0) SelectBlock(sel);
    return ok;
}

// Space in the list, or the Enabled menu item: bypass the block without
// removing it from the pipeline.
void SessionFrame::SetBlockEnabled(int i, bool on)
{
    Session* s = g_store.ById(m_id);
    if (!s || i < 0 || (size_t)i >= s->blocks.size()) return;
    if (s->blocks[(size_t)i].enabled == on) return;

    s->blocks[(size_t)i].enabled = on;
    CommitEdit();
    SelectBlock(i);
}

void SessionFrame::CmdToggleBlock()
{
    Session* s = g_store.ById(m_id);
    int i = SelectedBlock();
    if (!s || i < 0 || (size_t)i >= s->blocks.size()) return;
    SetBlockEnabled(i, !s->blocks[(size_t)i].enabled);
}

// The hotkeys for this block's actions. Only some blocks have any, and the
// menu item is disabled for the rest rather than opening an empty dialog.
void SessionFrame::CmdBlockActions()
{
    Session* s = g_store.ById(m_id);
    if (!s) return;

    int i = SelectedBlock();
    if (i < 0 || (size_t)i >= s->blocks.size()) return;
    if (BlockActionsFor(s->blocks[(size_t)i].typeId).empty()) return;

    if (!EditBlockActions(this, s->blocks[(size_t)i])) return;
    CommitEdit();     // which also re-registers everything
    SelectBlock(i);
}

// A hotkey that switches this block on and off, from anywhere or from here.
void SessionFrame::CmdBlockHotkey()
{
    Session* s = g_store.ById(m_id);
    if (!s) return;

    int i = SelectedBlock();
    if (i < 0 || (size_t)i >= s->blocks.size()) return;

    Block& b = s->blocks[(size_t)i];
    Hotkey want = b.hotkey;
    if (!EditHotkey(this, FormatW(L"the %s block in %s",
                                  b.TypeName().c_str(), s->name.c_str()),
                    want, HF_BLOCK))
        return;

    b.hotkey = want;
    CommitEdit();     // which also re-registers everything
    SelectBlock(i);
}

// The session's own hotkey, from the window it is being worked on in. The
// Windows build had the item on this menu and nothing behind it.
void SessionFrame::CmdSessionHotkey()
{
    Session* s = g_store.ById(m_id);
    if (!s) return;

    Hotkey want = s->hotkey;
    if (!EditHotkey(this, FormatW(L"running the session %s", s->name.c_str()),
                    want, HF_SESSION))
        return;

    s = g_store.ById(m_id);
    if (!s) return;
    s->hotkey = want;
    std::wstring err;
    if (!g_store.Save(&err)) ErrorBox(this, err);
    RefreshItemHotkeys(g_mainWnd);
    RefreshMainList();
}

void SessionFrame::CmdRemoveBlock()
{
    Session* s = g_store.ById(m_id);
    if (!s) return;

    int i = SelectedBlock();
    if (i < 0 || (size_t)i >= s->blocks.size()) return;

    RecordRemoval(*s, (size_t)i, L"removing");
    s->blocks.erase(s->blocks.begin() + i);
    CommitEdit();
    SelectBlock(i);
}

// Alt+Up / Alt+Down on the block list: nudge the focused block's volume
// without opening its parameters. Ctrl is already taken by reordering, so Alt
// is the free modifier, and the step is coarse enough to be worth a keystroke.
void SessionFrame::CmdNudgeVolume(int delta)
{
    Session* s = g_store.ById(m_id);
    if (!s) return;

    int i = SelectedBlock();
    if (i < 0 || (size_t)i >= s->blocks.size()) return;

    Block& b = s->blocks[(size_t)i];
    // Not every block has a volume: an effect's strength is its own control,
    // and saying so is better than silently doing nothing.
    if (b.Kind() == BlockKind::Effect && b.typeId != BT_EFFECT_GAIN)
    {
        SayInStatus(FormatW(L"%s has no volume. Press Enter to edit it.",
                            b.TypeName().c_str()));
        return;
    }

    int v = b.volumePct + delta;
    if (v < 0) v = 0;
    if (v > 150) v = 150;
    if (v == b.volumePct)
    {
        SayInStatus(FormatW(L"%s volume %d%%, already at the %s.",
                            b.TypeName().c_str(), v,
                            delta > 0 ? L"maximum" : L"minimum"));
        return;
    }
    b.volumePct = v;
    const std::wstring name = b.TypeName();

    CommitEdit();
    SelectBlock(i);
    // CommitEdit has just redrawn the status line with the session state, so
    // the reading goes on last.
    SayInStatus(FormatW(L"%s volume %d%%.", name.c_str(), v));
}

void SessionFrame::CmdMoveBlock(int delta)
{
    Session* s = g_store.ById(m_id);
    if (!s) return;

    int i = SelectedBlock();
    int j = i + delta;
    if (i < 0 || (size_t)i >= s->blocks.size()) return;
    if (j < 0 || (size_t)j >= s->blocks.size()) return;

    std::swap(s->blocks[(size_t)i], s->blocks[(size_t)j]);
    CommitEdit();
    m_list->SetFocus();
    SelectBlock(j);
}

// Ctrl+C, Ctrl+X, Ctrl+V and Ctrl+Z are taken before any control in the
// window sees them - including the times field, which is a read only text
// precisely so that it can be read and copied from. So a clipboard key only
// means a block when the block list has the focus; anywhere else it is handed
// on as the ordinary editing command it looks like.
//
// Only for the key, not for the menu item beside it: choosing Copy from the
// Block menu means the block whatever has the focus, while pressing Ctrl+C
// means whatever the focus is on. The keys arrive with ids of their own.
//
// Returns true when it has been dealt with elsewhere and there is nothing for
// the block commands to do.
bool SessionFrame::PassClipboardKey(int which)
{
    wxWindow* focus = wxWindow::FindFocus();
    if (!focus || focus == m_list) return false;
    if (wxGetTopLevelParent(focus) != this) return false;
    if (auto* t = wxDynamicCast(focus, wxTextCtrl))
    {
        switch (which)
        {
        case IDK_CUT:  if (t->CanCut()) t->Cut(); break;
        case IDK_COPY: t->Copy(); break;
        case IDK_PASTE:
        case IDK_PASTE_ABOVE: if (t->CanPaste()) t->Paste(); break;
        case IDK_UNDO: if (t->CanUndo()) t->Undo(); break;
        case IDK_REDO: if (t->CanRedo()) t->Redo(); break;
        }
    }
    return true;
}

void SessionFrame::CmdCopyBlock(bool cut)
{
    Session* s = g_store.ById(m_id);
    if (!s) return;

    int i = SelectedBlock();
    if (i < 0 || (size_t)i >= s->blocks.size())
    {
        SayInStatus(L"No block is selected.");
        return;
    }

    g_clip = s->blocks[(size_t)i];
    g_clipHas = true;
    const std::wstring name = NameOf(g_clip);

    if (!cut)
    {
        SayInStatus(FormatW(L"%s copied. Ctrl+V pastes it below the "
                            L"selected block, Ctrl+Shift+V above it.",
                            name.c_str()));
        return;
    }

    // A cut takes a block out of the list, so it is a removal like any other.
    // The clipboard is not the same promise: one more cut and what was there
    // is gone, while the undo stack keeps twenty.
    RecordRemoval(*s, (size_t)i, L"cutting");
    s->blocks.erase(s->blocks.begin() + i);
    CommitEdit();
    SelectBlock(i);
    SayInStatus(FormatW(L"%s cut. Ctrl+V pastes it below the selected "
                        L"block, Ctrl+Shift+V above it.", name.c_str()));
}

// ---------------------------------------------------------------------------
// Undoing a removed block
//
// It comes back whole - its parameters, its plugin's values, its hotkeys - at
// the place it was taken from. The position is clamped rather than trusted:
// undoing removals in the reverse of the order they happened walks the list
// back through the states it was actually in, but an edit of another kind in
// between can leave a deeper position stale, and landing a block one row out
// is far better than refusing to give it back. The status line says where it
// actually went, so one row out is one row you were told about.
//
// A hotkey the session has given to another block since is cleared, by the
// same rule a paste follows: two blocks answering to one key is not a state
// worth restoring into.
// ---------------------------------------------------------------------------

void SessionFrame::CmdUndoBlock()
{
    Session* s = g_store.ById(m_id);
    if (!s) return;

    Removal r;
    if (!g_blockUndo[m_id].PopUndo(r))
    {
        SayInStatus(L"There is nothing to undo in this session.");
        return;
    }

    const int cleared = ClearClashingHotkeys(*s, r.block);

    size_t at = r.at <= s->blocks.size() ? r.at : s->blocks.size();
    r.at = at;              // what a redo will take away again
    s->blocks.insert(s->blocks.begin() + (ptrdiff_t)at, r.block);

    g_undoing = true;
    CommitEdit();
    g_undoing = false;
    m_list->SetFocus();
    SelectBlock((int)at);

    // CommitEdit has just redrawn the status line with the session state, so
    // the reading goes on last.
    std::wstring said = FormatW(L"%s restored at position %zu of %zu.",
                                r.name.c_str(), at + 1, s->blocks.size());
    if (cleared == 1)
        said += L"  Its hotkey was cleared, because this session already uses it.";
    else if (cleared > 1)
        said += FormatW(L"  %d of its hotkeys were cleared, because this "
                        L"session already uses them.", cleared);
    SayInStatus(said);

    g_blockUndo[m_id].PushRedo(std::move(r));
}

void SessionFrame::CmdRedoBlock()
{
    Session* s = g_store.ById(m_id);
    if (!s) return;

    Removal r;
    if (!g_blockUndo[m_id].PopRedo(r))
    {
        SayInStatus(L"There is nothing to redo in this session.");
        return;
    }

    if (r.at < s->blocks.size())
    {
        s->blocks.erase(s->blocks.begin() + (ptrdiff_t)r.at);
        g_undoing = true;
        CommitEdit();
        g_undoing = false;
        m_list->SetFocus();
        SelectBlock((int)r.at);
        SayInStatus(FormatW(L"%s removed again.", r.name.c_str()));
    }

    g_blockUndo[m_id].PushUndo(std::move(r));
}

void SessionFrame::CmdPasteBlock(bool above)
{
    Session* s = g_store.ById(m_id);
    if (!s) return;

    if (!g_clipHas)
    {
        SayInStatus(L"Nothing has been copied. Select a block and press "
                    L"Ctrl+C or Ctrl+X first.");
        return;
    }

    Block b = g_clip;
    const int cleared = ClearClashingHotkeys(*s, b);
    const std::wstring name = NameOf(b);

    // With nothing selected a paste goes on the end, which is where a block
    // added from the library goes too.
    const size_t at = PasteIndexFor(s->blocks.size(), SelectedBlock(), above);

    s->blocks.insert(s->blocks.begin() + (ptrdiff_t)at, b);
    CommitEdit();
    m_list->SetFocus();
    SelectBlock((int)at);

    std::wstring said = FormatW(L"%s pasted at position %zu of %zu.",
                                name.c_str(), at + 1, s->blocks.size());
    if (cleared == 1)
        said += L"  Its hotkey was cleared, because this session already uses it.";
    else if (cleared > 1)
        said += FormatW(L"  %d of its hotkeys were cleared, because this "
                        L"session already uses them.", cleared);
    SayInStatus(said);
}

void SessionFrame::CmdRun()
{
    Session* s = g_store.ById(m_id);
    if (!s) return;

    for (const Block& b : s->blocks)
    {
        if (!b.IsConfigured())
        {
            ErrorBox(this, FormatW(L"The %s block has no application selected. "
                                   L"Press Enter on it to set its parameters.",
                                   b.TypeName().c_str()));
            return;
        }
    }
    StartSession(this, m_id);
}

// The same per-session flag the main window exposes, so it can be set from
// wherever the session is being worked on.
void SessionFrame::CmdAutoRun()
{
    Session* s = g_store.ById(m_id);
    if (!s) return;
    s->autoRun = !s->autoRun;
    if (s->autoRun) s->resumeRunning = false;    // "always" says it all
    std::wstring err;
    if (!g_store.Save(&err)) ErrorBox(this, err);
    RefreshSessionWindow(m_id);
    RefreshMainList();
}

// Started at launch only if it was running when FastRoute last exited.
void SessionFrame::CmdResume()
{
    Session* s = g_store.ById(m_id);
    if (!s) return;
    s->resumeRunning = !s->resumeRunning;
    if (s->resumeRunning) s->autoRun = false;
    // One that Run at Startup started has not been noted as running.
    s->wasRunning = SessionRunning(m_id);
    std::wstring err;
    if (!g_store.Save(&err)) ErrorBox(this, err);
    RefreshSessionWindow(m_id);
    RefreshMainList();
}

// Ctrl+R: run this session, or stop it if it is already running.
void SessionFrame::CmdToggle()
{
    if (SessionRunning(m_id)) StopSession(m_id);
    else                      CmdRun();
}

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

void SessionFrame::OnMenu(wxCommandEvent& e)
{
    const int id = e.GetId();
    if (id <= IDM_FIRST || id >= IDM_LAST) { e.Skip(); return; }
    // From the event loop rather than from inside the menu's own event: a
    // screen reader may have chosen the item through AT-SPI, and a dialog
    // opened inside that call deadlocks. See common.h.
    CallAfter([this, id] { RunCommand(id); });
}

void SessionFrame::RunCommand(int id)
{
    switch (id)
    {
    case IDM_BLOCK_ADD:    CmdAddBlock();    break;
    case IDM_BLOCK_EDIT:   CmdEditBlock();   break;
    case IDM_BLOCK_REMOVE: CmdRemoveBlock(); break;
    case IDM_BLOCK_UNDO:   CmdUndoBlock();   break;
    case IDM_BLOCK_REDO:   CmdRedoBlock();   break;
    case IDK_UNDO:  if (!PassClipboardKey(IDK_UNDO)) CmdUndoBlock(); break;
    case IDK_REDO:  if (!PassClipboardKey(IDK_REDO)) CmdRedoBlock(); break;
    case IDM_BLOCK_TOGGLE: CmdToggleBlock(); break;
    case IDM_BLOCK_UP:     CmdMoveBlock(-1); break;
    case IDM_BLOCK_DOWN:   CmdMoveBlock(+1); break;
    case IDM_BLOCK_CUT:    CmdCopyBlock(true);  break;
    case IDM_BLOCK_COPY:   CmdCopyBlock(false); break;
    case IDM_BLOCK_PASTE:  CmdPasteBlock(false); break;
    case IDM_BLOCK_PASTE_ABOVE: CmdPasteBlock(true); break;
    case IDK_CUT:   if (!PassClipboardKey(IDK_CUT))  CmdCopyBlock(true);  break;
    case IDK_COPY:  if (!PassClipboardKey(IDK_COPY)) CmdCopyBlock(false); break;
    case IDK_PASTE: if (!PassClipboardKey(IDK_PASTE)) CmdPasteBlock(false); break;
    case IDK_PASTE_ABOVE: if (!PassClipboardKey(IDK_PASTE_ABOVE)) CmdPasteBlock(true); break;
    case IDM_BLOCK_VOL_UP:   CmdNudgeVolume(+5); break;
    case IDM_BLOCK_VOL_DOWN: CmdNudgeVolume(-5); break;
    case IDM_BLOCK_HOTKEY:  CmdBlockHotkey(); break;
    case IDM_BLOCK_RENAME:  CmdRenameBlock(); break;
    case IDM_BLOCK_ACTIONS: CmdBlockActions(); break;

    case IDM_SESS_RUN:     CmdRun();          break;
    case IDM_SESS_STOP:    StopSession(m_id); break;
    case IDM_SESS_TOGGLE:  CmdToggle();       break;
    case IDM_SESSION_AUTORUN: CmdAutoRun();   break;
    case IDM_SESSION_RESUME:  CmdResume();    break;
    case IDM_SESSION_HOTKEY:  CmdSessionHotkey(); break;
    case IDM_SESSION_EXPORT:
    {
        // The session this window is showing, not whatever the main window
        // happens to have selected.
        Session* s = g_store.ById(m_id);
        if (s) ExportSession(this, *s);
        break;
    }
    case IDM_SESSION_OPENDIR:
        // The selected block, so that a session with several recorders opens
        // the one being looked at rather than always the first.
        OpenRecordFolder(this, m_id, SelectedBlock());
        break;

    case IDM_APP_HIDE:     HideToTray(g_mainWnd); break;
    case IDM_APP_SETTINGS: ShowSettingsDialog(this); break;
    case IDM_SESS_CLOSE:   Close(); break;
    default: break;
    }
}

void SessionFrame::OnMenuOpen(wxMenuEvent& e)
{
    Session* s = g_store.ById(m_id);
    wxMenuBar* bar = GetMenuBar();
    if (!s || !bar) { e.Skip(); return; }

    const int i = SelectedBlock();
    const bool has = i >= 0 && (size_t)i < s->blocks.size();
    const bool running = SessionRunning(m_id);

    bar->Check(IDM_SESSION_AUTORUN, s->autoRun);
    bar->Check(IDM_SESSION_RESUME, s->resumeRunning);
    bar->Check(IDM_BLOCK_TOGGLE, has && s->blocks[(size_t)i].enabled);
    bar->Enable(IDM_SESS_RUN, !running);
    bar->Enable(IDM_SESS_STOP, running);
    bar->Enable(IDM_BLOCK_EDIT, has);
    bar->Enable(IDM_BLOCK_RENAME, has);
    bar->Enable(IDM_BLOCK_TOGGLE, has);
    bar->Enable(IDM_BLOCK_REMOVE, has);
    bar->Enable(IDM_BLOCK_CUT, has);
    bar->Enable(IDM_BLOCK_COPY, has);
    bar->Enable(IDM_BLOCK_PASTE, g_clipHas);
    bar->Enable(IDM_BLOCK_PASTE_ABOVE, g_clipHas);
    bar->Enable(IDM_BLOCK_UP, has && i > 0);
    bar->Enable(IDM_BLOCK_DOWN, has && (size_t)(i + 1) < s->blocks.size());
    bar->Enable(IDM_BLOCK_VOL_UP, has);
    bar->Enable(IDM_BLOCK_VOL_DOWN, has);
    bar->Enable(IDM_BLOCK_HOTKEY, has);
    bar->Enable(IDM_BLOCK_ACTIONS,
                has && !BlockActionsFor(s->blocks[(size_t)i].typeId).empty());

    const int editIdx = bar->FindMenu("Edit");
    if (editIdx != wxNOT_FOUND)
        NameUndoItems(bar->GetMenu((size_t)editIdx), g_blockUndo[m_id],
                      IDM_BLOCK_UNDO, IDM_BLOCK_REDO);
    e.Skip();
}

void SessionFrame::AddSessionItems(wxMenu& m, bool running, const Session& s)
{
    m.Append(IDM_SESS_RUN, "R&un Session\tCtrl+R")->Enable(!running);
    m.Append(IDM_SESS_STOP, "S&top Session\tCtrl+R")->Enable(running);
    m.AppendCheckItem(IDM_SESSION_AUTORUN, "Run at &Startup")->Check(s.autoRun);
    m.AppendCheckItem(IDM_SESSION_RESUME, "Resume at Startup If It &Was Running")->Check(s.resumeRunning);
    m.Append(IDM_SESSION_HOTKEY, "Hot&key...");
    m.AppendSeparator();
    m.Append(IDM_SESSION_OPENDIR, "Open &Recording Folder\tCtrl+Shift+O");
}

void SessionFrame::ShowBlockMenu(bool fromKeyboard)
{
    Session* s = g_store.ById(m_id);
    if (!s) return;

    const int i = SelectedBlock();
    const bool has = i >= 0 && (size_t)i < s->blocks.size();

    wxMenu m;
    m.Append(IDM_BLOCK_EDIT, "&Edit Parameters... (Enter)")->Enable(has);
    m.Append(IDM_BLOCK_RENAME, "Re&name...\tF2")->Enable(has);
    wxMenuItem* en = m.AppendCheckItem(IDM_BLOCK_TOGGLE, "E&nabled (Space)");
    en->Enable(has);
    if (has) en->Check(s->blocks[(size_t)i].enabled);
    m.Append(IDM_BLOCK_REMOVE, "&Remove (Del)")->Enable(has);
    m.AppendSeparator();
    m.Append(IDM_BLOCK_CUT, "&Cut\tCtrl+X")->Enable(has);
    m.Append(IDM_BLOCK_COPY, "Cop&y\tCtrl+C")->Enable(has);
    // Pasting needs something copied, but not a selection: with none it goes
    // on the end.
    m.Append(IDM_BLOCK_PASTE, "Paste Be&low\tCtrl+V")->Enable(g_clipHas);
    m.Append(IDM_BLOCK_PASTE_ABOVE, "Paste Abo&ve\tCtrl+Shift+V")->Enable(g_clipHas);
    m.AppendSeparator();
    m.Append(IDM_BLOCK_UP, "Move &Up\tCtrl+Up")->Enable(has && i > 0);
    m.Append(IDM_BLOCK_DOWN, "Move &Down\tCtrl+Down")
        ->Enable(has && (size_t)(i + 1) < s->blocks.size());
    m.Append(IDM_BLOCK_VOL_UP, "Volume U&p\tAlt+Up")->Enable(has);
    m.Append(IDM_BLOCK_VOL_DOWN, "Volume Do&wn\tAlt+Down")->Enable(has);
    m.Append(IDM_BLOCK_HOTKEY, "Hot&key...")->Enable(has);
    // Most blocks have no actions, so the item is there but dead rather than
    // appearing and disappearing as the selection moves.
    m.Append(IDM_BLOCK_ACTIONS, "Action Hot&keys...")
        ->Enable(has && !BlockActionsFor(s->blocks[(size_t)i].typeId).empty());
    m.AppendSeparator();
    AddSessionItems(m, SessionRunning(m_id), *s);
    PopupAt(m_list, m, fromKeyboard);
}

void SessionFrame::ShowLibraryMenu(bool fromKeyboard)
{
    Session* s = g_store.ById(m_id);
    if (!s) return;
    wxMenu m;
    m.Append(IDM_BLOCK_ADD, "&Add to Session (Enter)");
    m.AppendSeparator();
    AddSessionItems(m, SessionRunning(m_id), *s);
    PopupAt(m_tree, m, fromKeyboard);
}

void SessionFrame::OnListKey(wxKeyEvent& e)
{
    const int k = e.GetKeyCode();
    if (IsContextMenuKey(e)) { ShowBlockMenu(true); return; }
    if (e.GetModifiers() == wxMOD_NONE)
    {
        if (k == WXK_SPACE) { CmdToggleBlock(); return; }
        if (k == WXK_DELETE || k == WXK_NUMPAD_DELETE) { CmdRemoveBlock(); return; }
    }
    e.Skip();
}

void SessionFrame::OnTreeKey(wxKeyEvent& e)
{
    if (IsContextMenuKey(e)) { ShowLibraryMenu(true); return; }
    e.Skip();
}

// ---------------------------------------------------------------------------
// The functions app.h promises
// ---------------------------------------------------------------------------

wxWindow* SessionWindowFor(int sessionId)
{
    auto it = g_windows.find(sessionId);
    return it == g_windows.end() ? nullptr : it->second;
}

int SessionWindowIdFor(wxWindow* w)
{
    if (!w) return 0;
    wxWindow* top = wxGetTopLevelParent(w);
    for (auto& kv : g_windows) if (kv.second == top) return kv.first;
    return 0;
}

void SetSessionWindowsVisible(bool show)
{
    for (auto& kv : g_windows) kv.second->Show(show);
}

void CloseAllSessionWindows()
{
    std::map<int, SessionFrame*> copy = g_windows;
    for (auto& kv : copy) kv.second->Destroy();
    g_windows.clear();
}

void RefreshSessionWindow(int sessionId)
{
    auto it = g_windows.find(sessionId);
    if (it != g_windows.end()) it->second->RefreshAll();
}

void OpenSessionWindow(int sessionId)
{
    auto it = g_windows.find(sessionId);
    if (it != g_windows.end())
    {
        PresentWindow(it->second, HotkeyEventTime());
        it->second->FocusList();
        return;
    }
    if (!g_store.ById(sessionId)) return;

    auto* w = new SessionFrame(sessionId);
    g_windows[sessionId] = w;
    w->RefreshAll();
    w->Show();
    PresentWindow(w);
    w->FocusList();
}

bool ApplyBlockEdit(wxWindow* sessionWnd)
{
    // The dialog's parent is the session window; walk up from whatever was
    // handed in, so the dialog itself would do as well.
    for (wxWindow* w = sessionWnd; w; w = w->GetParent())
        if (auto* f = dynamic_cast<SessionFrame*>(w)) return f->ApplyEdit();
    return false;
}
