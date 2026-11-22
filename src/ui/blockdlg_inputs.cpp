#include "ui/blockdlg.h"

// ---------------------------------------------------------------------------
// The input blocks: application, device (both directions), stream URL, system
// audio, and the Linux-only virtual speaker and virtual microphone.
// ---------------------------------------------------------------------------

namespace {

bool HasName(const std::vector<std::wstring>& names, const std::wstring& n)
{
    for (const std::wstring& e : names) if (IEquals(e, n)) return true;
    return false;
}

// ---------------------------------------------------------------------------
// Application input block
// ---------------------------------------------------------------------------

class AppDialog : public BlockDialog
{
public:
    AppDialog(wxWindow* parent, Block& b)
        : BlockDialog(parent, "Application Input Block", b)
    {
        Form& f = m_form;
        m_named  = f.Radio("Capture the application chosen &below",
                           b.appSource != AS_FOREGROUND && b.appSource != AS_FOLLOW, true);
        m_front  = f.Radio("Capture whatever is in front when this block &starts",
                           b.appSource == AS_FOREGROUND, false);
        m_follow = f.Radio("&Follow whatever is in front, switching as it changes",
                           b.appSource == AS_FOLLOW, false);

        m_listLabel = f.Label("Ca&pture these applications:");
        m_list = new wxCheckListBox(this, wxID_ANY, wxDefaultPosition,
                                    wxSize(FromDIP(460), GetCharHeight() * 10));
        f.Add(m_list, m_listLabel, 1);

        f.Row();
        m_add = f.Button("A&dd Application...");
        m_refresh = f.Button("&Refresh");
        m_all = f.Check("S&how every running program", false);
        f.EndRow();

        m_note = f.Note();
        m_wait = f.Check("&Wait for them to start rather than refusing to run",
                         b.appWaitForStart);
        AddEnabled();
        m_volume = f.Volume(b.volumePct);

        Fill(AppTargets(b));
        ModeState();
        CountNote();

        for (wxRadioButton* r : { m_named, m_front, m_follow })
            r->Bind(wxEVT_RADIOBUTTON, [this](wxCommandEvent&) { ModeState(); CountNote(); });
        m_list->Bind(wxEVT_CHECKLISTBOX, [this](wxCommandEvent&) { CountNote(); });
        m_add->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            // Deferred: see the note on CallAfter in common.h.
            wxTheApp->CallAfter([=] { OnAdd(); });
        });
        m_refresh->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            // The ticks are what is kept, not the highlighted row: refreshing
            // must not quietly drop a choice because its program stopped.
            Fill(Ticked());
            CountNote();
            m_list->SetFocus();
        });
        m_wait->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) {
            // Only the note changes: what to wait for is the list, and the
            // list is the same either way.
            CountNote();
        });
        m_all->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) {
            // Focus stays on the checkbox that was just toggled. The list is
            // just above, and being moved there instead would make it hard to
            // tell what the checkbox had done.
            Fill(Ticked());
            CountNote();
        });
    }

private:
    // A row per program: what it is called, what the person using it calls it,
    // and whether it is playing, merely running, or neither. The state is
    // spelled out rather than left to the order of the rows, because the order
    // of the rows is not something a screen reader conveys.
    void Fill(const std::vector<std::wstring>& ticked)
    {
        m_apps = AppCandidates(ticked, m_all->GetValue());
        m_list->Freeze();
        m_list->Clear();
        for (size_t i = 0; i < m_apps.size(); ++i)
        {
            const AppCandidate& a = m_apps[i];
            std::wstring label = a.exeName;
            if (!a.displayName.empty() && !IEquals(a.displayName, a.exeName))
            {
                // A window title can be a whole sentence, and the part that
                // says which program this is comes at the start of it.
                std::wstring title = a.displayName;
                if (title.size() > 60) title = title.substr(0, 57) + L"...";
                label += L" (" + title + L")";
            }
            label += a.playing ? L" - playing audio"
                   : a.running ? L" - running"
                               : L" - not running";
            m_list->Append(WX(label));
            if (HasName(ticked, a.exeName)) m_list->Check((unsigned)i, true);
        }
        m_list->Thaw();
        if (!m_apps.empty()) SelectRow(m_list, 0);
    }

    // The ticked names, in the order the rows are in.
    std::vector<std::wstring> Ticked() const
    {
        std::vector<std::wstring> out;
        for (size_t i = 0; i < m_apps.size() && i < m_list->GetCount(); ++i)
            if (m_list->IsChecked((unsigned)i)) out.push_back(m_apps[i].exeName);
        return out;
    }

    int Mode() const
    {
        if (m_follow->GetValue()) return AS_FOLLOW;
        if (m_front->GetValue()) return AS_FOREGROUND;
        return AS_NAMED;
    }

    // The application list only means anything when the block is pointed at
    // a name. In the other two modes it is left unavailable rather than
    // hidden, so moving past it still says the choice is there and why it is
    // not in use.
    void ModeState()
    {
        const bool named = Mode() == AS_NAMED;
        for (wxWindow* w : std::initializer_list<wxWindow*>{
                 m_list, m_listLabel, m_add, m_all, m_wait, m_refresh })
            w->Enable(named);
    }

    // How many are ticked, said plainly, because a list of checkboxes does not
    // tell you its own total and more than one is the point of the thing.
    void CountNote()
    {
        const size_t n = Ticked().size();
        const bool wait = m_wait->GetValue();
        std::wstring note;
        if (Mode() != AS_NAMED)
            note = L"This block goes by whatever is in front, so the list above is "
                   L"not used. A block that goes by what is in front ignores the "
                   L"panel, the desktop and the window switcher, and never "
                   L"captures FastRoute itself.";
        else if (n == 0)
            note = L"Nothing ticked. The list is what is playing now, then what has "
                   L"a window on screen. For a program with neither, tick Show "
                   L"every running program; for one that is not started yet, use "
                   L"Add Application and type its name.";
        else if (n == 1)
            note = wait
                ? L"One application, captured with its child processes. The session "
                  L"will run whether or not it is started yet, and will pick it up "
                  L"when it launches."
                : L"One application, captured with its child processes.";
        else
            note = FormatW(L"%d applications, each captured with its child "
                           L"processes and mixed together in this one block. One "
                           L"of them not running is not a problem: it joins the "
                           L"mix when it starts.%s", (int)n,
                           wait ? L" Nor is none of them running, since this block "
                                  L"is set to wait."
                                : L"");
        m_note->SetText(WX(note));
    }

    void OnAdd()
    {
        // For something that is not playing anything yet, which is the
        // ordinary case for a games block: none of them is running when the
        // session is being put together.
        std::wstring name;
        if (!PromptForName(this, L"Add Application",
                           L"Program &file name, such as firefox:", name))
            return;
        std::vector<std::wstring> keep = Ticked();
        if (!HasName(keep, name)) keep.push_back(name);
        Fill(keep);
        CountNote();
        m_list->SetFocus();
    }

    bool Commit() override
    {
        const int mode = Mode();
        const std::vector<std::wstring> picked = Ticked();

        // Only a block that goes by name needs any. The other two work it out
        // for themselves, and refusing them here would mean an empty list
        // stopping a block that never reads it.
        if (picked.empty() && mode == AS_NAMED)
            return Refuse("No application is ticked. Tick one or more in the list, or use "
                          "Add Application to name one that is not playing anything yet. "
                          "You can also point this block at whatever is in front instead, "
                          "which needs no list at all.", m_list);

        // Kept whichever mode is chosen, so switching back to the list finds
        // what was picked before. processName stays as the first of them: it
        // is what a FastRoute without this feature would read.
        if (!picked.empty())
        {
            m_b.appNames = picked;
            m_b.processName = picked[0];
            m_b.processId = 0;
        }
        m_b.appSource = mode;
        m_b.appWaitForStart = m_wait->GetValue();
        m_b.volumePct = m_volume->GetValue();
        return true;
    }

    std::vector<AppCandidate> m_apps;     // one per row, in row order
    wxRadioButton* m_named = nullptr;
    wxRadioButton* m_front = nullptr;
    wxRadioButton* m_follow = nullptr;
    wxStaticText* m_listLabel = nullptr;
    wxCheckListBox* m_list = nullptr;
    wxButton* m_add = nullptr;
    wxButton* m_refresh = nullptr;
    wxCheckBox* m_all = nullptr;
    NoteText* m_note = nullptr;
    wxCheckBox* m_wait = nullptr;
    SpeakingSlider* m_volume = nullptr;
};

// ---------------------------------------------------------------------------
// Input / output device block
// ---------------------------------------------------------------------------

class DeviceDialog : public BlockDialog
{
public:
    DeviceDialog(wxWindow* parent, Block& b, bool render)
        : BlockDialog(parent, render ? "Output Device Block" : "Input Device Block", b)
    {
        Form& f = m_form;
        m_dev.render = render;
        f.Row();
        m_dev.choice = f.Choice(render ? "Output &device:" : "Input &device:", 40);
        wxButton* refresh = f.Button("Re&fresh");
        f.EndRow();
        m_dev.Fill(b.deviceId);
        AddEnabled();
        m_volume = f.Volume(b.volumePct);

        refresh->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            m_dev.Fill(m_b.deviceId);
            m_dev.choice->SetFocus();
        });
    }

private:
    bool Commit() override
    {
        m_dev.Read(m_b);
        m_b.volumePct = m_volume->GetValue();
        return true;
    }

    DevicePicker m_dev;
    SpeakingSlider* m_volume = nullptr;
};

// ---------------------------------------------------------------------------
// Stream URL block
// ---------------------------------------------------------------------------

class StreamDialog : public BlockDialog
{
public:
    StreamDialog(wxWindow* parent, Block& b)
        : BlockDialog(parent, "Stream URL Block", b)
    {
        Form& f = m_form;
        m_url = f.Text("&Stream address:", WX(b.url));
        f.Note("Ogg Vorbis and Opus are decoded by FastRoute; MP3, AAC, FLAC and "
               "the rest by FFmpeg. An http or https address.");
        m_buffer = f.Slider("&Buffer:", 200, 10000, b.bufferMs, SuffixFormat(" ms"), 500);
        f.Note("A bigger buffer rides out a worse connection, and is that much more delay.");
        m_reconnect = f.Check("&Reconnect automatically if the stream drops", b.reconnect);

        m_retry = f.InlineText("&Wait this long before trying again, in seconds:",
                               wxString::Format("%d", b.retrySeconds), 8);
        m_retryLabel = f.LastLabel();

        m_volume = f.Volume(b.volumePct);
        AddEnabled();
        Sync();

        m_reconnect->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) { Sync(); });
    }

private:
    void Sync()
    {
        const bool on = m_reconnect->GetValue();
        m_retry->Enable(on);
        m_retryLabel->Enable(on);
    }

    bool Commit() override
    {
        const std::wstring want = Trim(WS(m_url->GetValue()));
        if (want.empty())
            return Refuse("Type the address of the stream, starting with "
                          "http:// or https://.", m_url);
        const std::wstring low = WLower(want);
        if (low.compare(0, 7, L"http://") != 0 && low.compare(0, 8, L"https://") != 0)
            return Refuse("FastRoute opens http:// and https:// addresses. "
                          "For a file already on this machine, use a player "
                          "application and capture it with an Application block.",
                          m_url);

        long retry = 0;
        const bool got = m_retry->GetValue().Trim().Trim(false).ToLong(&retry);
        if (m_reconnect->GetValue() && (!got || retry < 1 || retry > 3600))
            return Refuse("Type how long to wait before trying again, from "
                          "1 to 3600 seconds.", m_retry);

        m_b.url = want;
        m_b.bufferMs = m_buffer->GetValue();
        m_b.reconnect = m_reconnect->GetValue();
        if (got && retry >= 1 && retry <= 3600) m_b.retrySeconds = (int)retry;
        m_b.volumePct = m_volume->GetValue();
        return true;
    }

    wxTextCtrl* m_url = nullptr;
    SpeakingSlider* m_buffer = nullptr;
    wxCheckBox* m_reconnect = nullptr;
    wxStaticText* m_retryLabel = nullptr;
    wxTextCtrl* m_retry = nullptr;
    SpeakingSlider* m_volume = nullptr;
};

// ---------------------------------------------------------------------------
// System audio block
//
// The exclusions are a real list with checkboxes rather than a text box of
// names: Space toggles a row, the checked state is part of what a screen
// reader reads out, and the applications currently making sound are already
// in the list to be picked from.
// ---------------------------------------------------------------------------

class SystemDialog : public BlockDialog
{
public:
    SystemDialog(wxWindow* parent, Block& b)
        : BlockDialog(parent, "System Audio Block", b)
    {
        Form& f = m_form;
        m_dev.render = true;
        f.Row();
        m_dev.choice = f.Choice("Capture what is playing on this &device:", 40);
        wxButton* refresh = f.Button("Re&fresh");
        f.EndRow();
        m_dev.Fill(b.deviceId);

        m_list = f.CheckList("&Exclude these applications:", 8);
        wxButton* add = f.Button("Add A&pplication...");
        f.Note("With nothing excluded the device is captured whole, from its "
               "monitor. Excluding an application captures the others "
               "individually instead - the ones playing to this device, not "
               "everything on the machine. An application playing to two "
               "devices at once still arrives whole.");
        m_volume = f.Volume(b.volumePct);
        AddEnabled();

        Fill(b.excludeApps);

        refresh->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            // Keep what is ticked: refreshing is for picking up an
            // application that has started since, not for starting again.
            std::vector<std::wstring> keep = Ticked();
            m_dev.Fill(CurrentDeviceId());
            Fill(keep);
            m_list->SetFocus();
        });
        add->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            // Deferred: see the note on CallAfter in common.h.
            wxTheApp->CallAfter([=] {
            std::wstring name;
            if (!PromptForName(this, L"Exclude Application",
                               L"Program &file name, such as firefox:", name))
                return;
            std::vector<std::wstring> keep = Ticked();
            if (!HasName(keep, name)) keep.push_back(name);
            Fill(keep);
            m_list->SetFocus();
        });
        });
    }

private:
    std::wstring CurrentDeviceId() const
    {
        Block probe;
        m_dev.Read(probe);
        return probe.deviceId;
    }

    void Fill(const std::vector<std::wstring>& checked)
    {
        m_names.clear();
        // Everything playing right now, plus any name already excluded that
        // is not - an application you excluded yesterday should not vanish
        // off the list because it happens not to be running today.
        for (const AudioProcess& p : EnumAudioProcesses())
            if (!p.exeName.empty() && !HasName(m_names, p.exeName))
                m_names.push_back(p.exeName);
        for (const std::wstring& e : checked)
            if (!HasName(m_names, e)) m_names.push_back(e);

        m_list->Freeze();
        m_list->Clear();
        for (size_t i = 0; i < m_names.size(); ++i)
        {
            m_list->Append(WX(m_names[i]));
            if (HasName(checked, m_names[i])) m_list->Check((unsigned)i, true);
        }
        m_list->Thaw();
        if (!m_names.empty()) SelectRow(m_list, 0);
    }

    std::vector<std::wstring> Ticked() const
    {
        std::vector<std::wstring> out;
        for (size_t i = 0; i < m_names.size() && i < m_list->GetCount(); ++i)
            if (m_list->IsChecked((unsigned)i)) out.push_back(m_names[i]);
        return out;
    }

    bool Commit() override
    {
        m_dev.Read(m_b);
        m_b.excludeApps = Ticked();
        m_b.volumePct = m_volume->GetValue();
        return true;
    }

    DevicePicker m_dev;
    std::vector<std::wstring> m_names;    // one per row, in row order
    wxCheckListBox* m_list = nullptr;
    SpeakingSlider* m_volume = nullptr;
};

// ---------------------------------------------------------------------------
// Virtual Speaker and Virtual Microphone blocks
//
// The Linux answer to a virtual audio cable, one end at a time. Short on
// purpose: the device's name is the only question that is new, and blank is
// a good answer to it.
// ---------------------------------------------------------------------------

class VirtualDialog : public BlockDialog
{
public:
    VirtualDialog(wxWindow* parent, Block& b, bool speaker)
        : BlockDialog(parent, speaker ? "Virtual Speaker Block"
                                      : "Virtual Microphone Block", b)
    {
        Form& f = m_form;
        f.Note(speaker
            ? "This block is a speaker other programs can play into. It appears "
              "in their list of output devices while the session runs, and "
              "whatever they play into it is this block's input."
            : "This block is a microphone other programs can record from. It "
              "appears in their list of input devices while the session runs, "
              "and what they hear is the audio reaching this block.");
        m_name = f.Text(speaker ? "&Name other programs see it by:"
                                : "&Name other programs see it by:",
                        WX(b.virtualName), 0, 40);
        f.Note("Leave the name blank to name it after this block, or after the "
               "session when the block has no name of its own.");
        m_volume = f.Volume(b.volumePct);
        AddEnabled();
    }

private:
    bool Commit() override
    {
        m_b.virtualName = Trim(WS(m_name->GetValue()));
        m_b.volumePct = m_volume->GetValue();
        return true;
    }

    wxTextCtrl* m_name = nullptr;
    SpeakingSlider* m_volume = nullptr;
};

}   // namespace

bool EditAppBlock(wxWindow* parent, Block& b)
{
    AppDialog dlg(parent, b);
    return dlg.Run();
}

bool EditDeviceBlock(wxWindow* parent, Block& b)
{
    DeviceDialog dlg(parent, b, b.typeId == BT_OUTPUT_DEVICE);
    return dlg.Run();
}

bool EditStreamBlock(wxWindow* parent, Block& b)
{
    StreamDialog dlg(parent, b);
    return dlg.Run();
}

bool EditSystemBlock(wxWindow* parent, Block& b)
{
    SystemDialog dlg(parent, b);
    return dlg.Run();
}

bool EditVirtualDeviceBlock(wxWindow* parent, Block& b)
{
    VirtualDialog dlg(parent, b, b.typeId == BT_INPUT_VSPEAKER);
    return dlg.Run();
}
