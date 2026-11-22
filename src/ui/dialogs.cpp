#include "ui/common.h"
#include "ui/widgets.h"
#include "plugins/plugins.h"
#include "version.h"

#include <wx/choice.h>
#include <wx/clipbrd.h>
#include <wx/spinctrl.h>
#include <wx/statline.h>
#include <wx/weakref.h>

#include <algorithm>
#include <functional>
#include <ctime>
#include <thread>

// The dialogs that are not about one block: settings, a hotkey, a scheduled
// event, the error log, about, and the question asked before exiting.

static const int kNoteWidth = 460;

// A wrapped static text, for the notes under a dialog's fields.
static void SetNote(wxStaticText* note, const std::wstring& text)
{
    if (note->GetLabelText() == W(text)) return;
    note->SetLabelText(W(text));
    note->Wrap(kNoteWidth);
    if (wxWindow* top = wxGetTopLevelParent(note)) top->Layout();
}

// ---------------------------------------------------------------------------
// Error log
//
// A read only multiline text rather than a list: an error is often a
// paragraph, and a text field wraps it, lets it be selected and copied, and
// lets a screen reader walk it by line, word or character like any other text.
// ---------------------------------------------------------------------------

static std::wstring ErrorLogText()
{
    std::vector<LogEntry> entries = ErrorLogEntries();
    if (entries.empty())
        return L"No errors have been reported since FastRoute started.";

    std::wstring out;
    for (const LogEntry& e : entries)
    {
        if (!out.empty()) out += L"\n\n";
        out += e.when + L"  " + e.text;
    }
    return out;
}

void ShowErrorLogDialog(wxWindow* parent)
{
    wxDialog dlg(parent, wxID_ANY, "Error Log", wxDefaultPosition, wxDefaultSize,
                 wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);
    auto* top = new wxBoxSizer(wxVERTICAL);
    top->Add(new wxStaticText(&dlg, wxID_ANY,
                              "&Errors reported since FastRoute started, oldest first:"),
             0, wxLEFT | wxRIGHT | wxTOP, 10);
    wxTextCtrl* text = MakeReadOnlyText(&dlg, 12);
    text->SetMinSize(wxSize(560, text->GetMinSize().y));
    top->Add(text, 1, wxEXPAND | wxALL, 10);

    auto* buttons = new wxBoxSizer(wxHORIZONTAL);
    auto* copy = new wxButton(&dlg, wxID_ANY, "&Copy");
    auto* clear = new wxButton(&dlg, wxID_ANY, "C&lear");
    auto* close = new wxButton(&dlg, wxID_CANCEL, "Close");
    buttons->Add(copy, 0, wxRIGHT, 6);
    buttons->Add(clear, 0);
    buttons->AddStretchSpacer();
    buttons->Add(close, 0);
    top->Add(buttons, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 10);
    close->SetDefault();
    dlg.SetEscapeId(wxID_CANCEL);

    auto fill = [&] {
        const std::wstring t = ErrorLogText();
        text->ChangeValue(W(t));
        // Show the end, which is where the newest entry is.
        text->SetInsertionPointEnd();
        text->ShowPosition(text->GetLastPosition());
        const bool any = !ErrorLogEntries().empty();
        copy->Enable(any);
        clear->Enable(any);
    };
    fill();

    copy->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) {
        wxClipboardLocker lock;
        if (!!lock) wxTheClipboard->SetData(new wxTextDataObject(W(ErrorLogText())));
        text->SetFocus();
    });
    clear->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) {
        ClearErrorLog();
        fill();
        text->SetFocus();
    });

    dlg.SetSizerAndFit(top);
    dlg.CentreOnParent();
    LinkMnemonicLabels(&dlg);
    FocusAfterShow(text);
    dlg.ShowModal();
}

// ---------------------------------------------------------------------------
// The hotkey fields
//
// The hotkey is four checkboxes and a typed key name rather than a "press the
// combination" box. A box that shows the combination back as drawn text is
// exactly the arrangement a screen reader has the most trouble with.
// Checkboxes and a named key read correctly, and there is no moment where you
// have to press a key to find out what it does.
//
// The name of the key, typed. A list of the keys somebody thought to offer
// would quietly rule out every arrow, Home and End, the numeric keypad and the
// media keys, all of them perfectly good hotkeys and several of them the
// obvious choice for a transport control. A name has no list to be left off.
//
// Typing rather than pressing is deliberate. A field that captured keystrokes
// would have to swallow Tab to let you bind it, and a field you cannot leave
// without a mouse is not one this application is going to ship. It would also
// be unable to accept any combination the desktop or the screen reader takes
// first.
//
// KeyFromName is forgiving about case, spaces and the word "arrow", and
// KeyName's own output always reads back, so a field that was filled from the
// document is always holding something it will accept again.
// ---------------------------------------------------------------------------

namespace {

struct HotkeyFields
{
    wxCheckBox* enabled = nullptr;
    wxCheckBox* ctrl = nullptr;
    wxCheckBox* alt = nullptr;
    wxCheckBox* shift = nullptr;
    wxCheckBox* win = nullptr;
    wxStaticText* keyLabel = nullptr;
    wxTextCtrl* key = nullptr;
    wxRadioButton* global = nullptr;     // null in Settings: that key is global
    wxRadioButton* window = nullptr;
    wxStaticText* note = nullptr;

    void Build(wxWindow* parent, wxSizer* into, const wxString& enabledLabel, bool withScope)
    {
        enabled = new wxCheckBox(parent, wxID_ANY, enabledLabel);
        into->Add(enabled, 0, wxTOP, 6);

        auto* mods = new wxBoxSizer(wxHORIZONTAL);
        ctrl  = new wxCheckBox(parent, wxID_ANY, "&Ctrl");
        alt   = new wxCheckBox(parent, wxID_ANY, "&Alt");
        shift = new wxCheckBox(parent, wxID_ANY, "&Shift");
        win   = new wxCheckBox(parent, wxID_ANY, "&Windows");
        for (wxCheckBox* c : { ctrl, alt, shift, win }) mods->Add(c, 0, wxRIGHT, 12);
        into->Add(mods, 0, wxLEFT | wxTOP, 12);

        auto* keyRow = new wxBoxSizer(wxHORIZONTAL);
        keyLabel = new wxStaticText(parent, wxID_ANY, "&Key, type its name:");
        key = new wxTextCtrl(parent, wxID_ANY);
        key->SetMinSize(wxSize(200, -1));
        keyRow->Add(keyLabel, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
        keyRow->Add(key, 1);
        into->Add(keyRow, 0, wxEXPAND | wxLEFT | wxTOP, 12);

        if (withScope)
        {
            global = new wxRadioButton(parent, wxID_ANY, "Works in an&y application",
                                       wxDefaultPosition, wxDefaultSize, wxRB_GROUP);
            window = new wxRadioButton(parent, wxID_ANY,
                                       "Only while a Fast&Route window is in front");
            into->Add(global, 0, wxLEFT | wxTOP, 12);
            into->Add(window, 0, wxLEFT | wxTOP, 12);
        }

        note = new wxStaticText(parent, wxID_ANY, wxEmptyString);
        note->SetMinSize(wxSize(kNoteWidth, -1));
        into->Add(note, 0, wxLEFT | wxTOP, 12);
    }

    void BindChanges(std::function<void()> sync)
    {
        for (wxCheckBox* c : { enabled, ctrl, alt, shift, win })
            c->Bind(wxEVT_CHECKBOX, [sync](wxCommandEvent&) { sync(); });
        key->Bind(wxEVT_TEXT, [sync](wxCommandEvent&) { sync(); });
        if (global)
        {
            global->Bind(wxEVT_RADIOBUTTON, [sync](wxCommandEvent&) { sync(); });
            window->Bind(wxEVT_RADIOBUTTON, [sync](wxCommandEvent&) { sync(); });
        }
    }

    std::wstring Typed() const { return Trim(WStr(key->GetValue())); }

    // Reads the dialog back, so the same code decides what the note says and
    // what OK stores.
    Hotkey Read() const
    {
        Hotkey h;
        h.enabled = enabled->GetValue();
        h.mods = 0;
        if (ctrl->GetValue())  h.mods |= HK_CTRL;
        if (alt->GetValue())   h.mods |= HK_ALT;
        if (shift->GetValue()) h.mods |= HK_SHIFT;
        if (win->GetValue())   h.mods |= HK_WIN;
        h.vk = KeyFromName(Typed());
        // Settings has no scope choice: its show and hide key has to be
        // global, because when the window is gone there is nothing to press a
        // key in.
        h.global = !(window && window->GetValue());
        return h;
    }

    void Fill(const Hotkey& h)
    {
        enabled->SetValue(h.enabled);
        ctrl->SetValue((h.mods & HK_CTRL) != 0);
        alt->SetValue((h.mods & HK_ALT) != 0);
        shift->SetValue((h.mods & HK_SHIFT) != 0);
        win->SetValue((h.mods & HK_WIN) != 0);
        // Written back in the spelling this field will read again, so that
        // opening a hotkey and pressing OK without touching anything cannot
        // change it.
        key->ChangeValue(h.vk ? W(KeyName(h.vk)) : wxString());
        if (global)
        {
            global->SetValue(h.global);
            window->SetValue(!h.global);
        }
    }

    // Enables the fields the checkbox governs and writes the running
    // commentary underneath. `does` completes "<hotkey> will ...".
    // `doesWindow` is the same sentence for a key that only works here.
    void Sync(const wchar_t* does, const wchar_t* whenOff, const wchar_t* doesWindow)
    {
        const bool on = enabled->GetValue();
        for (wxWindow* w : std::initializer_list<wxWindow*>{ ctrl, alt, shift, win, keyLabel, key })
            w->Enable(on);
        if (global) { global->Enable(on); window->Enable(on); }

        Hotkey h = Read();
        const std::wstring typed = Typed();

        std::wstring text;
        if (!on)
            text = whenOff;
        else if (typed.empty())
            text = L"Type the name of a key: a letter or a digit, F1 to F24, Left "
                   L"Arrow, Right Arrow, Up Arrow, Down Arrow, Home, End, Page Up, "
                   L"Page Down, Insert, Delete, Space, Backspace, Num 0 to Num 9, "
                   L"or a media key such as Media Play or Volume Up.";
        else if (h.vk == 0)
            text = FormatW(L"There is no key called %s. Try a letter or a digit, "
                           L"F1 to F24, Left Arrow, Home, Page Up, Num 7, or a "
                           L"media key such as Media Play.", typed.c_str());
        else if (h.mods == 0)
            text = L"Choose at least one of Ctrl, Alt, Shift or Windows. A hotkey "
                   L"with no modifier would take that key away from every other "
                   L"program on the machine.";
        else if (!h.global && doesWindow)
            text = FormatW(L"%s %s", HotkeyText(h).c_str(), doesWindow);
        else
            text = FormatW(L"%s %s", HotkeyText(h).c_str(), does);
        SetNote(note, text);
    }

    // Said on the way out, because a name that was not understood leaves the
    // key unset and a hotkey that quietly does nothing is the worst of the
    // outcomes. False means the dialog should stay open.
    bool CheckTyped(wxWindow* dlg)
    {
        const std::wstring typed = Typed();
        if (!typed.empty() && KeyFromName(typed) != 0) return true;

        ErrorBox(dlg, typed.empty()
            ? std::wstring(L"Type the name of a key - a letter or a digit, F1 to "
                           L"F24, Left Arrow, Home, Page Up, Num 7, or a media key "
                           L"such as Media Play.")
            : FormatW(L"There is no key called %s.\n\nTry a letter or a digit, "
                      L"F1 to F24, Left Arrow, Home, Page Up, Num 7, or a media key "
                      L"such as Media Play.", typed.c_str()));
        key->SetFocus();
        return false;
    }
};

// OK and Cancel, OK the default, at the bottom right.
wxSizer* OkCancel(wxDialog* dlg, const wxString& okLabel = wxEmptyString)
{
    auto* row = new wxBoxSizer(wxHORIZONTAL);
    row->AddStretchSpacer();
    auto* ok = new wxButton(dlg, wxID_OK, okLabel.empty() ? wxString("OK") : okLabel);
    auto* cancel = new wxButton(dlg, wxID_CANCEL, "Cancel");
    row->Add(ok, 0, wxRIGHT, 6);
    row->Add(cancel, 0);
    ok->SetDefault();
    dlg->SetEscapeId(wxID_CANCEL);
    return row;
}

}   // namespace

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

namespace {

// The settings dialog, kept as a class so the plugin scan has somewhere to
// report back to - and a way of knowing the dialog has gone in the meantime.
class SettingsDialog : public wxDialog
{
public:
    explicit SettingsDialog(wxWindow* parent)
        : wxDialog(parent, wxID_ANY, "FastRoute Settings")
    {
        auto* top = new wxBoxSizer(wxVERTICAL);
        auto* intro = new wxStaticText(this, wxID_ANY,
            "FastRoute hides to the notification area with Ctrl+H or the Hide to Tray "
            "menu item. This is the key that brings it back, and it works from any "
            "application.");
        intro->Wrap(kNoteWidth);
        top->Add(intro, 0, wxLEFT | wxRIGHT | wxTOP, 10);

        auto* hk = new wxBoxSizer(wxVERTICAL);
        m_hk.Build(this, hk, "&Use a global show and hide hotkey", false);
        top->Add(hk, 0, wxEXPAND | wxLEFT | wxRIGHT, 10);

        top->Add(new wxStaticText(this, wxID_ANY,
                                  "&Plugin folders, searched for CLAP and VST3 effects:"),
                 0, wxLEFT | wxRIGHT | wxTOP, 10);
        auto* plugRow = new wxBoxSizer(wxHORIZONTAL);
        m_paths = new wxListBox(this, wxID_ANY, wxDefaultPosition, wxSize(360, 110));
        plugRow->Add(m_paths, 1, wxEXPAND | wxRIGHT, 6);
        auto* plugButtons = new wxBoxSizer(wxVERTICAL);
        m_add = new wxButton(this, wxID_ANY, "A&dd...");
        m_remove = new wxButton(this, wxID_ANY, "&Remove");
        m_scan = new wxButton(this, wxID_ANY, "Sca&n");
        plugButtons->Add(m_add, 0, wxEXPAND | wxBOTTOM, 4);
        plugButtons->Add(m_remove, 0, wxEXPAND | wxBOTTOM, 4);
        plugButtons->Add(m_scan, 0, wxEXPAND);
        plugRow->Add(plugButtons, 0);
        top->Add(plugRow, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);
        m_found = new wxStaticText(this, wxID_ANY, wxEmptyString);
        m_found->SetMinSize(wxSize(kNoteWidth, -1));
        top->Add(m_found, 0, wxLEFT | wxRIGHT | wxTOP, 10);

        auto* recLabel = new wxStaticText(this, wxID_ANY,
            "Default &folder for new Recorder blocks (leave empty for the Music folder):");
        recLabel->Wrap(kNoteWidth);
        top->Add(recLabel, 0, wxLEFT | wxRIGHT | wxTOP, 10);
        auto* recRow = new wxBoxSizer(wxHORIZONTAL);
        m_rec = new wxTextCtrl(this, wxID_ANY, W(g_store.settings.recFolder));
        auto* browse = new wxButton(this, wxID_ANY, "Brows&e...");
        recRow->Add(m_rec, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
        recRow->Add(browse, 0);
        top->Add(recRow, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);

        // How short a cycle FastRoute asks PipeWire for. Lower is less delay
        // between a microphone and an output, at the cost of the machine
        // having to keep up with more, smaller cycles - and the whole graph
        // runs at the shortest cycle anyone asks for, so this is felt by
        // every program playing to the same device, the screen reader
        // included. Takes effect for sessions started afterwards.
        auto* latLabel = new wxStaticText(this, wxID_ANY, "&Latency:");
        top->Add(latLabel, 0, wxLEFT | wxRIGHT | wxTOP, 10);
        m_latency = new wxChoice(this, wxID_ANY);
        for (int i = 0; i < kLatencyModeCount; ++i) m_latency->Append(W(LatencyModeName(i)));
        m_latency->SetSelection(g_store.settings.latency);
        LinkLabel(latLabel, m_latency);
        top->Add(m_latency, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);
        auto* latNote = new wxStaticText(this, wxID_ANY,
            "Applies to sessions started after this. Every program on the same "
            "device runs at the shortest cycle any of them asks for, so if speech "
            "or other sound starts to crackle, go up a step.");
        latNote->Wrap(kNoteWidth);
        top->Add(latNote, 0, wxLEFT | wxRIGHT | wxTOP, 10);

        m_confirmExit = new wxCheckBox(this, wxID_ANY,
                                       "Ask &before exiting while sessions are running");
        m_startHidden = new wxCheckBox(this, wxID_ANY,
            "Start with the main window &hidden in the notification area");
        top->Add(m_confirmExit, 0, wxLEFT | wxRIGHT | wxTOP, 10);
        top->Add(m_startHidden, 0, wxLEFT | wxRIGHT | wxTOP, 10);

        top->Add(OkCancel(this), 0, wxEXPAND | wxALL, 10);
        SetSizerAndFit(top);
        CentreOnParent();

        m_hk.Fill(g_store.settings.showHide);
        m_hk.BindChanges([this] { Sync(); });
        Sync();
        m_confirmExit->SetValue(g_store.settings.confirmExit);
        m_startHidden->SetValue(g_store.settings.startHidden);

        // An empty list is not helpful when the answer is the same few folders
        // on almost every machine, so those are offered to begin with.
        std::vector<std::wstring> paths = g_store.settings.pluginPaths;
        bool offered = false;
        if (paths.empty()) { paths = DefaultPluginFolders(); offered = !paths.empty(); }
        for (const std::wstring& p : paths) m_paths->Append(W(p));
        if (!paths.empty()) m_paths->SetSelection(0);

        const size_t n = g_store.settings.plugins.size();
        SetNote(m_found,
            offered ? L"These are where plugins are usually installed. Choose Scan "
                      L"to see what is in them."
            : n ? FormatW(L"%zu plugin%s from the last scan.", n, n == 1 ? L"" : L"s")
                : std::wstring(L"Nothing has been scanned yet."));

        // Every button that can open a dialog does it from the event loop:
        // see CallAfter in common.h.
        m_add->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { CallAfter([this] { OnAdd(); }); });
        m_remove->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { OnRemove(); });
        m_scan->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { StartScan(); });
        browse->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            CallAfter([this] {
                std::wstring folder = Trim(WStr(m_rec->GetValue()));
                if (PickFolder(this, folder, "Choose where new Recorder blocks save to"))
                    m_rec->ChangeValue(W(folder));
                m_rec->SetFocus();
            });
        });
        Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { CallAfter([this] { OnOk(); }); }, wxID_OK);

        LinkMnemonicLabels(this);
        FocusAfterShow(m_hk.enabled);
    }

private:
    void Sync()
    {
        m_hk.Sync(L"will show FastRoute when it is hidden, and hide it when it is not, "
                  L"from whatever you are using at the time.",
                  L"With no global hotkey, FastRoute can only be brought back from its "
                  L"icon in the notification area, or by starting it again.",
                  nullptr);
    }

    std::vector<std::wstring> Paths() const
    {
        std::vector<std::wstring> out;
        for (unsigned i = 0; i < m_paths->GetCount(); ++i)
            out.push_back(WStr(m_paths->GetString(i)));
        return out;
    }

    void OnAdd()
    {
        std::wstring folder;
        if (PickFolder(this, folder, "Choose a folder to search for plugins") &&
            !folder.empty())
        {
            int at = m_paths->FindString(W(folder), true);
            if (at == wxNOT_FOUND) at = m_paths->Append(W(folder));
            m_paths->SetSelection(at);
            SetNote(m_found, L"Choose Scan to look in it.");
        }
        m_paths->SetFocus();
    }

    void OnRemove()
    {
        const int sel = m_paths->GetSelection();
        if (sel == wxNOT_FOUND) return;
        m_paths->Delete((unsigned)sel);
        const int left = (int)m_paths->GetCount();
        if (left > 0) m_paths->SetSelection(sel < left ? sel : left - 1);
        SetNote(m_found, L"Choose Scan to bring the plugin list up to date.");
        m_paths->SetFocus();
    }

    void EnablePluginButtons(bool on)
    {
        m_add->Enable(on);
        m_remove->Enable(on);
        m_scan->Enable(on);
        if (wxWindow* ok = FindWindow(wxID_OK)) ok->Enable(on);
    }

    // -----------------------------------------------------------------------
    // Plugin folders
    //
    // Scanning means loading every module in these folders far enough to ask
    // what is inside, which is other people's code and takes as long as it
    // takes. It runs on its own thread so the dialog stays answerable, and
    // reports back on the UI thread rather than touching any control from off
    // it. If the dialog has been cancelled by the time it finishes, the result
    // is dropped.
    // -----------------------------------------------------------------------
    void StartScan()
    {
        std::vector<std::wstring> paths = Paths();
        if (paths.empty())
        {
            SetNote(m_found, L"There are no folders to scan. Add one first.");
            m_add->SetFocus();
            return;
        }

        EnablePluginButtons(false);
        SetNote(m_found, FormatW(L"Scanning %zu folder%s...", paths.size(),
                                 paths.size() == 1 ? L"" : L"s"));

        wxWeakRef<SettingsDialog> self(this);
        std::thread([self, paths]() {
            std::vector<PluginEntry> found;
            for (const std::wstring& p : paths)
            {
                for (const PluginDesc& d : ScanPluginFolder(p))
                {
                    // The same plugin can sit in two folders that both got added.
                    bool known = false;
                    for (const PluginEntry& e : found)
                        if (e.uid == d.uid && e.path == d.path) known = true;
                    if (known) continue;

                    PluginEntry e;
                    e.format = d.format == PlugFormat::Vst3 ? 1 : 0;
                    e.path = d.path;
                    e.uid = d.uid;
                    e.name = d.name;
                    e.vendor = d.vendor;
                    found.push_back(e);
                }
            }
            std::sort(found.begin(), found.end(),
                [](const PluginEntry& a, const PluginEntry& b)
                {
                    int c = WCaseCompare(a.name, b.name);
                    if (c != 0) return c < 0;
                    return a.format < b.format;
                });
            const size_t folders = paths.size();
            if (!wxTheApp) return;
            wxTheApp->CallAfter([self, found, folders]() {
                if (self.get()) self->ScanDone(found, folders);
            });
        }).detach();
    }

    void ScanDone(const std::vector<PluginEntry>& found, size_t folders)
    {
        g_store.settings.plugins = found;
        EnablePluginButtons(true);
        SetNote(m_found, found.empty()
            ? FormatW(L"No CLAP or VST3 effects were found in %zu folder%s.",
                      folders, folders == 1 ? L"" : L"s")
            : FormatW(L"%zu plugin%s found. They are in the blocks library under "
                      L"External Effects.",
                      found.size(), found.size() == 1 ? L"" : L"s"));
        m_paths->SetFocus();
    }

    void OnOk()
    {
        Hotkey want = m_hk.Read();
        if (want.enabled && !m_hk.CheckTyped(this)) return;
        if (want.enabled && want.mods == 0)
        {
            ErrorBox(this, L"Choose at least one of Ctrl, Alt, Shift or Windows "
                           L"for the global hotkey.");
            m_hk.ctrl->SetFocus();
            return;
        }

        std::wstring rec = Trim(WStr(m_rec->GetValue()));

        // Said now rather than when a recording fails to start, which is both
        // later and further from the thing that caused it. It is a warning and
        // not a refusal: a folder on a drive that is not plugged in at the
        // moment is a legitimate thing to want.
        if (!rec.empty() && !DirectoryExists(ResolveRecordFolder(rec)))
        {
            if (!AskYesNo(this, FormatW(L"%s does not exist at the moment.\n\n"
                                        L"New Recorder blocks will still be set to it. "
                                        L"Keep it anyway?", rec.c_str())))
            {
                m_rec->SetFocus();
                return;
            }
        }

        AppSettings previous = g_store.settings;
        g_store.settings.confirmExit = m_confirmExit->GetValue();
        g_store.settings.startHidden = m_startHidden->GetValue();
        if (m_latency->GetSelection() >= 0)
        {
            g_store.settings.latency = m_latency->GetSelection();
            SetLatencyMode(g_store.settings.latency);
        }
        g_store.settings.showHide = want;
        g_store.settings.pluginPaths = Paths();
        g_store.settings.recFolder = rec;

        // Try it before keeping it: a hotkey another program already owns
        // would otherwise be saved and silently do nothing.
        std::wstring err;
        if (!ApplyAppHotkey(g_mainWnd, &err))
        {
            g_store.settings = previous;
            ApplyAppHotkey(g_mainWnd, nullptr);
            ErrorBox(this, err);
            m_hk.key->SetFocus();
            return;
        }

        std::wstring saveErr;
        if (!g_store.Save(&saveErr)) ErrorBox(this, saveErr);
        EndModal(wxID_OK);
    }

    HotkeyFields m_hk;
    wxListBox* m_paths = nullptr;
    wxButton* m_add = nullptr;
    wxButton* m_remove = nullptr;
    wxButton* m_scan = nullptr;
    wxStaticText* m_found = nullptr;
    wxTextCtrl* m_rec = nullptr;
    wxChoice*   m_latency = nullptr;
    wxCheckBox* m_confirmExit = nullptr;
    wxCheckBox* m_startHidden = nullptr;
};

}   // namespace

void ShowSettingsDialog(wxWindow* parent)
{
    // One at a time: it can be reached from the tray while it is already open.
    static bool open = false;
    if (open) return;
    open = true;
    SettingsDialog dlg(parent);
    dlg.ShowModal();
    open = false;
}

// ---------------------------------------------------------------------------
// One session's or one block's hotkey
//
// The same fields as Settings, because it is the same question. What differs
// is the sentence above them, which is the only thing telling you which of
// possibly several hotkeys you are looking at.
// ---------------------------------------------------------------------------

// The running commentary under the fields. The three kinds do three different
// things, and an action key is also the only one whose registration comes and
// goes, so saying "switches it on and off" for all of them would be wrong
// about two of them.
static void SyncItemHotkeyFields(HotkeyFields& f, int forWhat)
{
    if (forWhat == HF_SESSION)
    {
        f.Sync(L"will start the session from whatever you are using at the time, "
                   L"and stop it again when it is running, with a high tone for "
                   L"started and a low one for stopped. It is taken from every "
                   L"other program for as long as FastRoute is running.",
               L"This has no hotkey, so the session can only be started from "
                   L"FastRoute's own window.",
               L"will start and stop the session while a FastRoute window is in "
                   L"front, with a high tone for started and a low one for "
                   L"stopped. Every other program keeps that key.");
        return;
    }

    if (forWhat == HF_ACTION)
    {
        f.Sync(L"will do it while the session is running, with a high tone if it "
                   L"was done and a low one if there was nothing to do it to. "
                   L"Because there is nothing to act on while the session is "
                   L"stopped, the key is only taken from other programs while "
                   L"that session runs - so the same key can do the same thing in "
                   L"every session you have, as long as one of them is running at "
                   L"a time.",
               L"This has no hotkey, so it can only be done from FastRoute's own "
                   L"window.",
               L"will do it while a FastRoute window is in front and the session "
                   L"is running, with a high tone if it was done and a low one if "
                   L"there was nothing to do it to. Every other program keeps that "
                   L"key, and so does every session of yours that is not running.");
        return;
    }

    f.Sync(L"will switch it on and off from whatever you are using at the time, "
               L"with a high tone for on and a low one for off. It is taken from "
               L"every other program for as long as FastRoute is running, whether "
               L"or not the session is.",
           L"This has no hotkey, so it can only be changed from FastRoute's own "
               L"window.",
           L"will switch it on and off while a FastRoute window is in front, with "
               L"a high tone for on and a low one for off. Every other program "
               L"keeps that key.");
}

bool EditHotkey(wxWindow* parent, const std::wstring& what, Hotkey& hk, int forWhat)
{
    wxDialog dlg(parent, wxID_ANY, "Hotkey");
    auto* top = new wxBoxSizer(wxVERTICAL);
    auto* whatText = new wxStaticText(&dlg, wxID_ANY, wxEmptyString);
    whatText->SetLabelText(W(FormatW(L"Hotkey for %s.", what.c_str())));
    whatText->Wrap(kNoteWidth);
    top->Add(whatText, 0, wxLEFT | wxRIGHT | wxTOP, 10);

    HotkeyFields f;
    auto* fields = new wxBoxSizer(wxVERTICAL);
    f.Build(&dlg, fields, "&Use a hotkey", true);
    top->Add(fields, 0, wxEXPAND | wxLEFT | wxRIGHT, 10);
    top->Add(OkCancel(&dlg), 0, wxEXPAND | wxALL, 10);
    dlg.SetSizerAndFit(top);
    dlg.CentreOnParent();

    f.Fill(hk);
    f.BindChanges([&f, forWhat] { SyncItemHotkeyFields(f, forWhat); });
    SyncItemHotkeyFields(f, forWhat);

    // From the event loop, since a refusal opens a message box: see CallAfter
    // in common.h.
    dlg.Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { dlg.CallAfter([&] {
        Hotkey want = f.Read();
        if (want.enabled && !f.CheckTyped(&dlg)) return;
        if (want.enabled && want.mods == 0)
        {
            ErrorBox(&dlg, L"Choose at least one of Ctrl, Alt, Shift or Windows "
                           L"for the hotkey.");
            f.ctrl->SetFocus();
            return;
        }
        hk = want;
        dlg.EndModal(wxID_OK);
    }); }, wxID_OK);

    // The dialog says what it is about as its first line, and the first
    // control is the one that turns it on.
    LinkMnemonicLabels(&dlg);
    FocusAfterShow(f.enabled);
    return dlg.ShowModal() == wxID_OK;
}

// ---------------------------------------------------------------------------
// About
// ---------------------------------------------------------------------------

void ShowAboutDialog(wxWindow* parent)
{
    wxDialog dlg(parent, wxID_ANY, "About FastRoute");
    auto* top = new wxBoxSizer(wxVERTICAL);

    std::wstring text =
        L"FastRoute " FASTROUTE_VERSION_W L"\n\n"
        L"Per-session audio routing: input blocks feed effects blocks, "
        L"which feed output blocks.\n\n"
        L"Sessions are stored in:\n" + g_store.Path();
    const std::wstring commit = FromUtf8(FASTROUTE_BUILD_COMMIT);
    if (!commit.empty()) text += L"\n\nBuilt from " + commit + L".";

    // A read only text rather than a label, so the path can be read a piece at
    // a time and copied.
    wxTextCtrl* body = MakeReadOnlyText(&dlg, 7);
    body->SetMinSize(wxSize(kNoteWidth, body->GetMinSize().y));
    body->ChangeValue(W(text));
    top->Add(body, 1, wxEXPAND | wxALL, 10);

    auto* row = new wxBoxSizer(wxHORIZONTAL);
    row->AddStretchSpacer();
    auto* ok = new wxButton(&dlg, wxID_OK, "OK");
    ok->SetDefault();
    row->Add(ok, 0);
    top->Add(row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 10);
    dlg.SetEscapeId(wxID_OK);
    dlg.SetSizerAndFit(top);
    dlg.CentreOnParent();
    FocusAfterShow(body);
    dlg.ShowModal();
}

// ---------------------------------------------------------------------------
// Undo, the parts both windows need
// ---------------------------------------------------------------------------

void NameUndoItems(wxMenu* menu, const UndoStack& stack, int undoId, int redoId)
{
    if (!menu) return;

    struct { int id; std::wstring what; const wchar_t* label; const wchar_t* key; }
    both[2] = {
        { undoId, stack.UndoWhat(), L"&Undo", L"Ctrl+Z" },
        { redoId, stack.RedoWhat(), L"&Redo", L"Ctrl+Y" },
    };

    for (const auto& one : both)
    {
        wxMenuItem* item = menu->FindItem(one.id);
        if (!item) continue;
        std::wstring text = one.label;
        // Escaped, so an ampersand in a block's name is shown rather than
        // taken for a mnemonic.
        if (!one.what.empty())
        {
            wxString what = W(one.what);
            what.Replace("&", "&&");
            text += L" " + WStr(what);
        }
        text += L"\t";
        text += one.key;
        if (item->GetItemLabel() != W(text)) item->SetItemLabel(W(text));
        item->Enable(!one.what.empty());
    }
}

// ---------------------------------------------------------------------------
// Exiting while sessions are running
//
// Exiting stops every session, and a running session is usually the whole
// reason FastRoute is open - somebody recording an hour of a game does not
// want to find that Alt+F4 in the wrong window ended it. So it asks, and names
// what is running, because "sessions are running" is not enough to decide on
// when the answer depends on which.
//
// The box to stop it asking is the point of asking at all: a confirmation
// nobody can turn off becomes a key people learn to press without reading,
// which is worse than not asking. It is in Settings too, so it can be turned
// back on by somebody who regrets it.
// ---------------------------------------------------------------------------

bool ConfirmExitWhileRunning(wxWindow* owner, bool forUpdate)
{
    if (!g_store.settings.confirmExit) return true;

    std::vector<std::wstring> names;
    for (const Session& s : g_store.sessions)
        if (SessionRunning(s.id))
            names.push_back(s.name.empty() ? std::wstring(L"An unnamed session") : s.name);
    if (names.empty()) return true;

    std::wstring text;
    if (names.size() == 1)
        text = FormatW(L"\"%s\" is running.\n\n", names.front().c_str());
    else
    {
        text = FormatW(L"%zu sessions are running:\n\n", names.size());
        for (const std::wstring& n : names) text += L"    " + n + L"\n";
        text += L"\n";
    }

    // There is no updater on Linux; the wording for one is kept so the
    // question still makes sense if anything ever asks it.
    if (forUpdate)
        text += L"Installing the update stops them, replaces FastRoute and "
                L"starts it again. Any recording in progress is closed "
                L"properly first, so nothing already recorded is lost - but "
                L"the sessions do not start themselves again unless they "
                L"are set to run at startup.";
    else
        text += L"Exiting FastRoute stops them. Any recording in progress "
                L"is closed properly first, so no recording is lost.";

    wxDialog dlg(owner, wxID_ANY, forUpdate ? "Install the update" : "Exit FastRoute");
    auto* top = new wxBoxSizer(wxVERTICAL);
    auto* msg = new wxStaticText(&dlg, wxID_ANY, wxEmptyString);
    msg->SetLabelText(W(text));
    msg->Wrap(kNoteWidth);
    top->Add(msg, 0, wxALL, 10);
    auto* dontAsk = new wxCheckBox(&dlg, wxID_ANY, "&Don't ask this again");
    top->Add(dontAsk, 0, wxLEFT | wxRIGHT, 10);

    auto* row = new wxBoxSizer(wxHORIZONTAL);
    row->AddStretchSpacer();
    auto* ok = new wxButton(&dlg, wxID_OK, forUpdate ? "&Update" : "E&xit");
    auto* cancel = new wxButton(&dlg, wxID_CANCEL, forUpdate ? "&Later" : "&Cancel");
    row->Add(ok, 0, wxRIGHT, 6);
    row->Add(cancel, 0);
    ok->SetDefault();
    dlg.SetEscapeId(wxID_CANCEL);
    top->Add(row, 0, wxEXPAND | wxALL, 10);
    dlg.SetSizerAndFit(top);
    dlg.CentreOnParent();
    LinkMnemonicLabels(&dlg);
    FocusAfterShow(ok);

    if (dlg.ShowModal() != wxID_OK) return false;

    // Only on the way out, and deliberately not when the answer was Cancel:
    // ticking the box and then changing your mind about exiting should not
    // quietly change a setting as well.
    if (dontAsk->GetValue())
    {
        g_store.settings.confirmExit = false;
        std::wstring err;
        g_store.Save(&err);    // the exit path has its own reasons to fail
    }
    return true;
}

// ---------------------------------------------------------------------------
// Ctrl+Shift+O: the recording folder
//
// A recorder's folder is a setting several dialogs deep, and the whole point
// of recording is the files at the end of it. This opens the folder in the
// file manager from either window, without going looking for the block first.
// ---------------------------------------------------------------------------

void OpenRecordFolder(wxWindow* owner, int sessionId, int preferBlock)
{
    Session* sn = g_store.ById(sessionId);
    if (!sn) return;

    std::vector<int> recorders;
    for (size_t i = 0; i < sn->blocks.size(); ++i)
        if (sn->blocks[i].typeId == BT_OUT_RECORDER) recorders.push_back((int)i);

    if (recorders.empty())
    {
        ErrorBox(owner, FormatW(
            L"%s has no Recorder block, so it is not recording anywhere. Add one "
            L"from the blocks library to give it somewhere to write.",
            sn->name.c_str()));
        return;
    }

    // The selected block wins if it is itself a recorder: with several in one
    // session, the one under the cursor is the one being asked about.
    int which = recorders[0];
    for (int i : recorders) if (i == preferBlock) which = i;

    const Block& b = sn->blocks[(size_t)which];
    std::wstring dir = ResolveRecordFolder(b.folder);
    if (dir.empty())
    {
        ErrorBox(owner, L"The recording folder could not be worked out.");
        return;
    }

    if (!DirectoryExists(dir))
    {
        // Not created until something is actually written, so this is the
        // ordinary state of a recorder that has never run rather than a fault.
        // It is not created here: asking where a folder is should not make one.
        ErrorBox(owner, FormatW(
            L"%s does not exist yet.\n\nIt is made when the recorder first "
            L"writes a file, so this is what a session that has not recorded "
            L"anything looks like.", dir.c_str()));
        return;
    }

    // xdg-open, which hands it to whatever file manager the desktop uses.
    if (!wxLaunchDefaultApplication(W(dir)))
        ErrorBox(owner, FormatW(L"%s could not be opened.", dir.c_str()));
}

// ---------------------------------------------------------------------------
// A scheduled event
//
// The two ways of saying when are radio buttons rather than a mode combo: the
// second one ("in twenty minutes") is not a variant of a time of day, it is a
// different question, and reading them one after the other says so.
// ---------------------------------------------------------------------------

// Today's date, or a date some minutes from now, on the local calendar.
static struct tm LocalIn(long long seconds)
{
    const time_t when = time(nullptr) + (time_t)seconds;
    struct tm t{};
    localtime_r(&when, &t);
    return t;
}

bool EditScheduleEvent(wxWindow* parent, ScheduleEvent& e)
{
    wxDialog dlg(parent, wxID_ANY, "Scheduled Event");
    auto* top = new wxBoxSizer(wxVERTICAL);
    const int pad = 10;

    top->Add(new wxStaticText(&dlg, wxID_ANY, "&Session to run:"), 0, wxLEFT | wxRIGHT | wxTOP, pad);
    auto* session = new wxChoice(&dlg, wxID_ANY);
    std::vector<int> sessionIds;
    int sel = 0;
    for (size_t i = 0; i < g_store.sessions.size(); ++i)
    {
        session->Append(W(g_store.sessions[i].name));
        sessionIds.push_back(g_store.sessions[i].id);
        if (g_store.sessions[i].id == e.sessionId) sel = (int)i;
    }
    if (!sessionIds.empty()) session->SetSelection(sel);
    top->Add(session, 0, wxEXPAND | wxLEFT | wxRIGHT, pad);

    auto spin = [&](int lo, int hi, int v) {
        auto* s = new wxSpinCtrl(&dlg, wxID_ANY, wxEmptyString, wxDefaultPosition,
                                 wxDefaultSize, wxSP_ARROW_KEYS, lo, hi, v);
        return s;
    };

    auto* modeTime = new wxRadioButton(&dlg, wxID_ANY, "Start at a time of &day",
                                       wxDefaultPosition, wxDefaultSize, wxRB_GROUP);
    top->Add(modeTime, 0, wxLEFT | wxRIGHT | wxTOP, pad);
    auto* timeRow = new wxBoxSizer(wxHORIZONTAL);
    auto* timeLabel = new wxStaticText(&dlg, wxID_ANY, "&Hour and minute:");
    auto* hour = spin(0, 23, e.hour);
    auto* minute = spin(0, 59, e.minute);
    timeRow->Add(timeLabel, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
    timeRow->Add(hour, 0, wxRIGHT, 6);
    timeRow->Add(minute, 0);
    top->Add(timeRow, 0, wxLEFT | wxRIGHT | wxTOP, pad + 4);

    auto* modeIn = new wxRadioButton(&dlg, wxID_ANY, "Start &in this many minutes from now");
    top->Add(modeIn, 0, wxLEFT | wxRIGHT | wxTOP, pad);
    auto* inRow = new wxBoxSizer(wxHORIZONTAL);
    auto* inLabel = new wxStaticText(&dlg, wxID_ANY, "&Minutes from now:");
    auto* inMin = spin(1, 60 * 24 * 30, 60);
    inRow->Add(inLabel, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
    inRow->Add(inMin, 0);
    top->Add(inRow, 0, wxLEFT | wxRIGHT | wxTOP, pad + 4);

    auto* repeatRow = new wxBoxSizer(wxHORIZONTAL);
    repeatRow->Add(new wxStaticText(&dlg, wxID_ANY, "&Repeat:"), 0,
                   wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
    auto* repeat = new wxChoice(&dlg, wxID_ANY);
    repeat->Append("Once");
    repeat->Append("Every day");
    repeat->Append("On chosen days of the week");
    repeat->SetSelection((e.repeat >= 0 && e.repeat <= 2) ? e.repeat : 0);
    repeatRow->Add(repeat, 1);
    top->Add(repeatRow, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, pad);

    auto* dowLabel = new wxStaticText(&dlg, wxID_ANY, "On these days:");
    top->Add(dowLabel, 0, wxLEFT | wxRIGHT | wxTOP, pad);
    auto* dowRow = new wxBoxSizer(wxHORIZONTAL);
    const char* dayNames[7] = { "S&un", "M&on", "&Tue", "&Wed", "T&hu", "&Fri", "Sa&t" };
    wxCheckBox* dow[7];
    for (int d = 0; d < 7; ++d)
    {
        dow[d] = new wxCheckBox(&dlg, wxID_ANY, dayNames[d]);
        dow[d]->SetValue((e.weekdays & (1 << d)) != 0);
        dowRow->Add(dow[d], 0, wxRIGHT, 8);
    }
    top->Add(dowRow, 0, wxLEFT | wxRIGHT, pad);

    auto* stopRow = new wxBoxSizer(wxHORIZONTAL);
    stopRow->Add(new wxStaticText(&dlg, wxID_ANY, "St&op:"), 0,
                 wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
    auto* stop = new wxChoice(&dlg, wxID_ANY);
    stop->Append("Leave it running");
    stop->Append("At a time of day");
    stop->Append("After a number of minutes");
    stop->SetSelection((e.stopMode >= 0 && e.stopMode <= 2) ? e.stopMode : 0);
    stopRow->Add(stop, 1);
    top->Add(stopRow, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, pad);

    auto* stopTimeRow = new wxBoxSizer(wxHORIZONTAL);
    auto* stopLabel = new wxStaticText(&dlg, wxID_ANY, "Hour and m&inute:");
    auto* stopHour = spin(0, 23, e.stopHour);
    auto* stopMinute = spin(0, 59, e.stopMinute);
    stopTimeRow->Add(stopLabel, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
    stopTimeRow->Add(stopHour, 0, wxRIGHT, 6);
    stopTimeRow->Add(stopMinute, 0);
    top->Add(stopTimeRow, 0, wxLEFT | wxRIGHT | wxTOP, pad + 4);

    auto* afterRow = new wxBoxSizer(wxHORIZONTAL);
    auto* afterLabel = new wxStaticText(&dlg, wxID_ANY, "Run for this many minu&tes:");
    auto* after = spin(1, 60 * 24 * 30, e.afterMinutes > 0 ? e.afterMinutes : 60);
    afterRow->Add(afterLabel, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
    afterRow->Add(after, 0);
    top->Add(afterRow, 0, wxLEFT | wxRIGHT | wxTOP, pad + 4);

    auto* single = new wxCheckBox(&dlg, wxID_ANY, "Remo&ve this event once it has run");
    single->SetValue(e.singleUse);
    auto* enabled = new wxCheckBox(&dlg, wxID_ANY, "Event &enabled");
    enabled->SetValue(e.enabled);
    top->Add(single, 0, wxLEFT | wxRIGHT | wxTOP, pad);
    top->Add(enabled, 0, wxLEFT | wxRIGHT | wxTOP, pad);

    top->Add(OkCancel(&dlg), 0, wxEXPAND | wxALL, pad);
    dlg.SetSizerAndFit(top);
    dlg.CentreOnParent();

    // The second field of each pair has no label of its own: the label names
    // the pair, as it did on Windows, and the screen reader is told which half.
    SetAccessibleName(hour, "Hour");
    SetAccessibleName(minute, "Minute");
    SetAccessibleName(stopHour, "Stop hour");
    SetAccessibleName(stopMinute, "Stop minute");

    modeTime->SetValue(true);

    auto sync = [&] {
        const bool atTime = modeTime->GetValue();
        hour->Enable(atTime);
        minute->Enable(atTime);
        timeLabel->Enable(atTime);
        inMin->Enable(!atTime);
        inLabel->Enable(!atTime);

        // Starting a set number of minutes from now happens once, by definition.
        repeat->Enable(atTime);
        const int rep = atTime ? repeat->GetSelection() : SR_ONCE;
        const bool days = (rep == SR_WEEKDAYS);
        dowLabel->Enable(days);
        for (int d = 0; d < 7; ++d) dow[d]->Enable(days);

        const int st = stop->GetSelection();
        const bool stopTime = (st == SS_AT_TIME), stopAfter = (st == SS_AFTER);
        stopHour->Enable(stopTime);
        stopMinute->Enable(stopTime);
        stopLabel->Enable(stopTime);
        after->Enable(stopAfter);
        afterLabel->Enable(stopAfter);
    };
    sync();
    modeTime->Bind(wxEVT_RADIOBUTTON, [&](wxCommandEvent&) { sync(); });
    modeIn->Bind(wxEVT_RADIOBUTTON, [&](wxCommandEvent&) { sync(); });
    repeat->Bind(wxEVT_CHOICE, [&](wxCommandEvent&) { sync(); });
    stop->Bind(wxEVT_CHOICE, [&](wxCommandEvent&) { sync(); });

    // From the event loop, since a refusal opens a message box: see CallAfter
    // in common.h.
    dlg.Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { dlg.CallAfter([&] {
        ScheduleEvent want = e;

        const int s = session->GetSelection();
        if (s < 0 || (size_t)s >= sessionIds.size())
        {
            ErrorBox(&dlg, L"Choose the session this event should run. If the "
                           L"list is empty, make a session first.");
            session->SetFocus();
            return;
        }
        want.sessionId = sessionIds[(size_t)s];

        if (modeTime->GetValue())
        {
            want.hour = hour->GetValue();
            want.minute = minute->GetValue();
            want.repeat = repeat->GetSelection();
            if (want.repeat < 0) want.repeat = SR_ONCE;

            want.weekdays = 0;
            for (int d = 0; d < 7; ++d)
                if (dow[d]->GetValue()) want.weekdays |= (1 << d);
            if (want.repeat == SR_WEEKDAYS && want.weekdays == 0)
            {
                ErrorBox(&dlg, L"Tick at least one day of the week, or choose a "
                               L"different kind of repeat.");
                dow[0]->SetFocus();
                return;
            }

            // A one-off at a time of day means the next time that time comes
            // round, which is today if it has not been yet.
            if (want.repeat == SR_ONCE)
            {
                struct tm now = LocalIn(0);
                if (now.tm_hour > want.hour ||
                    (now.tm_hour == want.hour && now.tm_min >= want.minute))
                    now = LocalIn(24 * 60 * 60);    // tomorrow, by the calendar
                want.year = now.tm_year + 1900;
                want.month = now.tm_mon + 1;
                want.day = now.tm_mday;
            }
        }
        else
        {
            const int mins = inMin->GetValue();
            // Turned into a real date and time now, so it means the same thing
            // tomorrow as it does while the dialog is open.
            const struct tm when = LocalIn((long long)mins * 60);
            want.repeat = SR_ONCE;
            want.year = when.tm_year + 1900;
            want.month = when.tm_mon + 1;
            want.day = when.tm_mday;
            want.hour = when.tm_hour;
            want.minute = when.tm_min;
        }

        want.stopMode = stop->GetSelection();
        if (want.stopMode < 0) want.stopMode = SS_NONE;
        if (want.stopMode == SS_AT_TIME)
        {
            want.stopHour = stopHour->GetValue();
            want.stopMinute = stopMinute->GetValue();
        }
        if (want.stopMode == SS_AFTER) want.afterMinutes = after->GetValue();

        want.singleUse = single->GetValue();
        want.enabled = enabled->GetValue();

        // An event just written has not missed anything, whatever the clock
        // says about today's occurrence.
        ScheduleMarkCurrent(want);

        e = want;
        dlg.EndModal(wxID_OK);
    }); }, wxID_OK);

    LinkMnemonicLabels(&dlg);
    FocusAfterShow(session);
    return dlg.ShowModal() == wxID_OK;
}
