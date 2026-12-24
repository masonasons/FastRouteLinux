#include "ui/blockdlg.h"

// ---------------------------------------------------------------------------
// OK, Apply and Cancel
// ---------------------------------------------------------------------------

// The block a dialog is editing in place, and the copy its Cancel would put
// back. Only the parametric EQ works that way - everything else leaves the
// block alone until its Commit runs - and it is set only for as long as that
// one modal dialog is up.
static Block* g_editLive = nullptr;
static Block* g_editSaved = nullptr;

void SetLiveEdit(Block* live, Block* saved)
{
    g_editLive = live;
    g_editSaved = saved;
}

void FinishBlockEdit(wxWindow* dlg, bool apply)
{
    if (!dlg) return;
    if (!apply)
    {
        if (auto* d = wxDynamicCast(dlg, wxDialog)) d->EndModal(wxID_OK);
        return;
    }

    // What has been applied is no longer something Cancel can take back.
    if (g_editLive && g_editSaved) *g_editSaved = *g_editLive;

    // A short tone on the default output rather than the X bell, which a good
    // many desktops have silenced: this beep is the only thing that says the
    // Apply took when the setting was already right.
    if (ApplyBlockEdit(dlg->GetParent())) PlayBeep(880, 70);
    if (wxWindow* a = dlg->FindWindow(wxID_APPLY)) a->SetFocus();
}

BlockDialog::BlockDialog(wxWindow* parent, const wxString& title, Block& b)
    : wxDialog(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize,
               wxDEFAULT_DIALOG_STYLE),
      m_b(b),
      m_body(new wxBoxSizer(wxVERTICAL)),
      m_form(this, m_body)
{
    // Deferred, because committing can put up a message box: see the note on
    // CallAfter in common.h.
    auto commit = [this](wxCommandEvent& e)
    {
        const int id = e.GetId();
        CallAfter([this, id]
        {
            wxCommandEvent ev(wxEVT_BUTTON, id);
            OnCommit(ev);
        });
    };
    Bind(wxEVT_BUTTON, commit, wxID_OK);
    Bind(wxEVT_BUTTON, commit, wxID_APPLY);
}

wxCheckBox* BlockDialog::AddEnabled()
{
    m_enabled = m_form.Check("Block e&nabled", m_b.enabled);
    return m_enabled;
}

bool BlockDialog::Refuse(const wxString& msg, wxWindow* focus)
{
    ErrorBox(this, WS(msg));
    if (focus) focus->SetFocus();
    return false;
}

void BlockDialog::OnCommit(wxCommandEvent& e)
{
    if (!Commit()) return;
    if (m_enabled) m_b.enabled = m_enabled->GetValue();
    FinishBlockEdit(this, e.GetId() == wxID_APPLY);
}

// The first control that will take the keyboard, in creation order, which is
// the tab order. Labels and notes do not; disabled and hidden controls cannot.
static wxWindow* FirstFocusable(wxWindow* root)
{
    for (wxWindow* w : root->GetChildren())
    {
        if (w->IsTopLevel() || !w->IsShown() || !w->IsEnabled()) continue;
        if (w->AcceptsFocusFromKeyboard()) return w;
        if (wxWindow* inner = FirstFocusable(w)) return inner;
    }
    return nullptr;
}

bool BlockDialog::Run(bool withApply)
{
    AddDialogButtons(this, m_body, withApply);
    FinishLayout(this, m_body);

    // Focus lands on the first control, as it does in a Windows dialog, not
    // on whichever button GTK would pick.
    wxWindow* first = m_first ? m_first : FirstFocusable(this);
    Bind(wxEVT_INIT_DIALOG, [first](wxInitDialogEvent& e) {
        e.Skip();
        if (first) first->SetFocus();
    });
    return ShowModal() == wxID_OK;
}

// ---------------------------------------------------------------------------
// Device pickers
// ---------------------------------------------------------------------------

void DevicePicker::Fill(const std::wstring& keepId)
{
    choice->Clear();
    endpoints = EnumEndpoints(render);

    choice->Append("System default");
    int select = 0;
    for (size_t i = 0; i < endpoints.size(); ++i)
    {
        std::wstring label = endpoints[i].name;
        if (endpoints[i].isDefault) label += L" (current default)";
        choice->Append(WX(label));
        if (!keepId.empty() && endpoints[i].id == keepId) select = (int)i + 1;
    }
    choice->SetSelection(select);
}

void DevicePicker::Read(Block& b) const
{
    const int sel = choice->GetSelection();
    if (sel <= 0 || (size_t)(sel - 1) >= endpoints.size())
    {
        b.deviceId.clear();
        b.deviceName = L"System default";
        return;
    }
    b.deviceId   = endpoints[(size_t)(sel - 1)].id;
    b.deviceName = endpoints[(size_t)(sel - 1)].name;
}

// ---------------------------------------------------------------------------
// Name prompt
// ---------------------------------------------------------------------------

bool PromptForName(wxWindow* parent, const wchar_t* caption, const wchar_t* label,
                   std::wstring& name, bool allowEmpty)
{
    wxDialog dlg(parent, wxID_ANY, WX(caption));
    auto* body = new wxBoxSizer(wxVERTICAL);
    Form f(&dlg, body);
    wxTextCtrl* edit = f.Text(WX(label), WX(name), 0, 40);
    AddDialogButtons(&dlg, body, false);
    FinishLayout(&dlg, body);

    dlg.Bind(wxEVT_BUTTON, [&](wxCommandEvent&) {
        if (!allowEmpty && Trim(WS(edit->GetValue())).empty())
        {
            ErrorBox(&dlg, L"Please type a name.");
            edit->SetFocus();
            return;
        }
        dlg.EndModal(wxID_OK);
    }, wxID_OK);
    dlg.Bind(wxEVT_INIT_DIALOG, [edit](wxInitDialogEvent& e) {
        e.Skip();
        edit->SetFocus();
        edit->SelectAll();
    });

    if (dlg.ShowModal() != wxID_OK) return false;
    name = Trim(WS(edit->GetValue()));
    return true;
}

// ---------------------------------------------------------------------------
// Action hotkeys
//
// The list is the whole dialog: one row per action the block has, each row
// carrying the action and the key that does it. A row reads as a pair - the
// action, then its key - so a screen reader gets both together rather than a
// column of names and a column of keys to hold in your head at once.
//
// No Apply: this is reached from inside the Buffer block's dialog as well as
// from the block menu, so it does not always have a session window under it
// to apply to.
// ---------------------------------------------------------------------------

namespace {

class ActionsDialog : public wxDialog
{
public:
    ActionsDialog(wxWindow* parent, Block& b)
        : wxDialog(parent, wxID_ANY, "Action Hotkeys"), m_b(b),
          m_actions(BlockActionsFor(b.typeId))
    {
        for (int a = 0; a < BA_COUNT; ++a) m_keys[a] = b.actionKey[a];

        auto* body = new wxBoxSizer(wxVERTICAL);
        Form f(this, body);
        m_list = f.List("&Actions on this block, and the keys that do them:", 5);
        f.Row();
        wxButton* set = f.Button("&Set Hotkey...");
        wxButton* clear = f.Button("&Clear");
        f.EndRow();
        m_note = f.Note();
        AddDialogButtons(this, body, false);

        Fill();
        SyncNote();
        FinishLayout(this, body);

        set->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            // Deferred: see the note on CallAfter in common.h.
            wxTheApp->CallAfter([=] { SetKey(); });
        });
        clear->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { ClearKey(); });
        m_list->Bind(wxEVT_LISTBOX, [this](wxCommandEvent&) { SyncNote(); });
        m_list->Bind(wxEVT_LISTBOX_DCLICK, [this](wxCommandEvent&) { SetKey(); });
        ListKeys(m_list, [this] { SetKey(); }, [this] { ClearKey(); });
        Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            for (int a = 0; a < BA_COUNT; ++a) m_b.actionKey[a] = m_keys[a];
            EndModal(wxID_OK);
        }, wxID_OK);
        Bind(wxEVT_INIT_DIALOG, [this](wxInitDialogEvent& e) {
            e.Skip();
            m_list->SetFocus();
        });
    }

private:
    std::wstring RowText(int a) const
    {
        return FormatW(L"%s: %s", BlockActionName(a),
                       m_keys[a].Set() ? HotkeyScopeText(m_keys[a]).c_str() : L"none");
    }

    void Fill()
    {
        const int keep = m_list->GetSelection();
        if ((int)m_list->GetCount() == (int)m_actions.size())
        {
            // Rewritten in place, so the row being read keeps its place.
            for (size_t i = 0; i < m_actions.size(); ++i)
                if (m_list->GetString((unsigned)i) != WX(RowText(m_actions[i])))
                    m_list->SetString((unsigned)i, WX(RowText(m_actions[i])));
        }
        else
        {
            m_list->Clear();
            for (int a : m_actions) m_list->Append(WX(RowText(a)));
        }
        if (!m_actions.empty())
            SelectRow(m_list, keep >= 0 && keep < (int)m_actions.size() ? keep : 0);
    }

    int Selected() const
    {
        const int row = m_list->GetSelection();
        if (row < 0 || row >= (int)m_actions.size()) return -1;
        return m_actions[(size_t)row];
    }

    void SyncNote()
    {
        const int a = Selected();
        if (a < 0) { m_note->SetText(wxString()); return; }
        std::wstring note;
        if (m_keys[a].Set())
        {
            note = FormatW(L"%s will %s", HotkeyText(m_keys[a]).c_str(),
                           BlockActionDescription(a));
            if (!m_keys[a].global)
                note += L" It only works while a FastRoute window is in front.";
        }
        else
        {
            note = FormatW(L"No key is set, so nothing will %s",
                           BlockActionDescription(a));
        }
        m_note->SetText(WX(note));
    }

    void SetKey()
    {
        const int a = Selected();
        if (a < 0) return;
        Hotkey want = m_keys[a];
        if (EditHotkey(this, FormatW(L"%s on the %s block", BlockActionName(a),
                                     m_b.TypeName().c_str()),
                       want, HF_ACTION))
        {
            m_keys[a] = want;
            Fill();
            SyncNote();
        }
        m_list->SetFocus();
    }

    void ClearKey()
    {
        const int a = Selected();
        if (a < 0) return;
        m_keys[a] = Hotkey();
        Fill();
        SyncNote();
        m_list->SetFocus();
    }

    Block& m_b;
    std::vector<int> m_actions;
    Hotkey m_keys[BA_COUNT];
    wxListBox* m_list = nullptr;
    NoteText* m_note = nullptr;
};

}   // namespace

bool EditBlockActions(wxWindow* parent, Block& b)
{
    if (BlockActionsFor(b.typeId).empty()) return false;
    ActionsDialog dlg(parent, b);
    return dlg.ShowModal() == wxID_OK;
}

// ---------------------------------------------------------------------------
// Which dialog a block gets
// ---------------------------------------------------------------------------

bool EditBlockParams(wxWindow* parent, Block& b)
{
    const std::wstring& t = b.typeId;
    if (t == BT_INPUT_APP)      return EditAppBlock(parent, b);
    if (t == BT_INPUT_STREAM)   return EditStreamBlock(parent, b);
    if (t == BT_INPUT_SYSTEM)   return EditSystemBlock(parent, b);
    if (t == BT_INPUT_DEVICE || t == BT_OUTPUT_DEVICE)
        return EditDeviceBlock(parent, b);
    if (t == BT_INPUT_VSPEAKER || t == BT_OUT_VMIC)
        return EditVirtualDeviceBlock(parent, b);
    if (t == BT_INPUT_ASIO || t == BT_OUT_ASIO)
    {
        // A session from the Windows build can carry these, and they are kept
        // so the document goes back unchanged, but there is nothing here to
        // drive one with.
        InfoBox(parent, L"ASIO is a Windows audio interface, and this block only "
                        L"works in FastRoute for Windows. Its settings are kept so "
                        L"that the session still works there. On Linux, use an "
                        L"Input Device or Output Device block: PipeWire offers "
                        L"the same interface as an ordinary device.");
        return false;
    }
    if (t == BT_EFFECT_GAIN)    return EditGainBlock(parent, b);
    if (t == BT_FX_SPEEX || t == BT_FX_RNNOISE) return EditDenoiseBlock(parent, b);
    if (t == BT_FX_TONE)        return EditToneBlock(parent, b);
    if (t == BT_FX_PARA)
    {
        // Edited in place, so a Cancel has to put the block back as it was -
        // as far back as the last Apply, and no further.
        Block copy = b;
        SetLiveEdit(&b, &copy);
        const bool ok = EditParaBlock(parent, b);
        SetLiveEdit(nullptr, nullptr);
        if (ok) return true;
        b = copy;
        return false;
    }
    if (t == BT_FX_EQ10)        return EditEq10Block(parent, b);
    if (t == BT_FX_CHANNELS)    return EditChannelsBlock(parent, b);
    if (t == BT_FX_COMP)        return EditCompBlock(parent, b);
    if (t == BT_FX_GATE)        return EditGateBlock(parent, b);
    if (t == BT_FX_LIMIT)       return EditLimitBlock(parent, b);
    if (t == BT_FX_PITCH)       return EditPitchBlock(parent, b);
    if (t == BT_INPUT_NET)      return EditNetRecvBlock(parent, b);
    if (t == BT_OUT_NET)        return EditNetSendBlock(parent, b);
    if (t == BT_FX_NORM)        return EditNormBlock(parent, b);
    if (t == BT_FX_BUFFER)      return EditBufferBlock(parent, b);
    if (t == BT_FX_CLIPMON)     return EditClipMonBlock(parent, b);
    if (t == BT_FX_PLUGIN)      return EditPluginBlock(parent, b);
    if (t == BT_OUT_RECORDER)   return EditRecorderBlock(parent, b);
    InfoBox(parent, L"This block has no parameters.");
    return false;
}
