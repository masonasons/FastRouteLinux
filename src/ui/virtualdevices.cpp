#include "ui/common.h"

#include <wx/spinctrl.h>

#include "audio/virtual.h"

// ---------------------------------------------------------------------------
// Virtual devices
//
// The Linux answer to a virtual audio cable: speakers other programs can play
// into, microphones they can record from, and cables that join one to the
// other, which outlive any one session. They are PipeWire nodes, made and
// unmade by the backend (audio/virtual.h); what is here is the list and the
// questions.
//
// A list box of devices, each row saying everything about one device, and
// Add, Edit and Remove beside it. Every change is saved to the document and
// handed to PipeWire straight away, so what the list says is what other
// programs see.
// ---------------------------------------------------------------------------

namespace {

std::wstring DeviceRow(const VirtualDevice& d)
{
    std::wstring row = d.name.empty() ? std::wstring(L"(unnamed)") : d.name;
    row += L", ";
    row += VirtualDeviceKindName(d.kind);
    row += FormatW(L", %d channel%s", d.channels, d.channels == 1 ? L"" : L"s");
    row += d.keep ? L", kept when FastRoute is not running"
                  : L", only while FastRoute runs";
    if (!d.enabled) row += L", disabled";
    // Said when PipeWire has not got it, which is the one thing the list
    // would otherwise give no hint of.
    else if (!VirtualDeviceLive(d)) row += L", not present in PipeWire";
    return row;
}

// Asks for one device's name, kind, channels and whether it is kept. True on
// OK. `adding` changes the title and lets the kind be chosen; an existing
// device keeps its kind, because a speaker that became a microphone would
// leave every block pointed at it pointing at the wrong end.
bool EditVirtualDevice(wxWindow* parent, VirtualDevice& d, bool adding)
{
    wxDialog dlg(parent, wxID_ANY, adding ? "Add a Virtual Device" : "Virtual Device");
    auto* top = new wxBoxSizer(wxVERTICAL);
    const int pad = 10;

    top->Add(new wxStaticText(&dlg, wxID_ANY,
                              "&Name, as other programs will show it:"),
             0, wxLEFT | wxRIGHT | wxTOP, pad);
    auto* name = new wxTextCtrl(&dlg, wxID_ANY, W(d.name));
    name->SetMinSize(wxSize(360, -1));
    top->Add(name, 0, wxEXPAND | wxLEFT | wxRIGHT, pad);

    top->Add(new wxStaticText(&dlg, wxID_ANY, "&Kind:"), 0, wxLEFT | wxRIGHT | wxTOP, pad);
    auto* kind = new wxChoice(&dlg, wxID_ANY);
    for (int k = 0; k < kVirtualDeviceKindCount; ++k) kind->Append(W(VirtualDeviceKindName(k)));
    kind->SetSelection((d.kind >= 0 && d.kind < kVirtualDeviceKindCount) ? d.kind : VD_CABLE);
    kind->Enable(adding);
    top->Add(kind, 0, wxEXPAND | wxLEFT | wxRIGHT, pad);

    auto* note = new wxStaticText(&dlg, wxID_ANY, wxEmptyString);
    note->SetMinSize(wxSize(360, -1));
    top->Add(note, 0, wxLEFT | wxRIGHT | wxTOP, pad);

    top->Add(new wxStaticText(&dlg, wxID_ANY, "&Channels:"), 0, wxLEFT | wxRIGHT | wxTOP, pad);
    auto* channels = new wxSpinCtrl(&dlg, wxID_ANY, wxEmptyString, wxDefaultPosition,
                                    wxDefaultSize, wxSP_ARROW_KEYS, 1, 8,
                                    d.channels >= 1 && d.channels <= 8 ? d.channels : 2);
    top->Add(channels, 0, wxLEFT | wxRIGHT, pad);

    auto* keep = new wxCheckBox(&dlg, wxID_ANY,
                                "&Keep this device when FastRoute is not running");
    keep->SetValue(d.keep);
    top->Add(keep, 0, wxLEFT | wxRIGHT | wxTOP, pad);
    auto* enabled = new wxCheckBox(&dlg, wxID_ANY, "&Enabled");
    enabled->SetValue(d.enabled);
    top->Add(enabled, 0, wxLEFT | wxRIGHT | wxTOP, pad);

    auto* row = new wxBoxSizer(wxHORIZONTAL);
    row->AddStretchSpacer();
    auto* ok = new wxButton(&dlg, wxID_OK, "OK");
    auto* cancel = new wxButton(&dlg, wxID_CANCEL, "Cancel");
    row->Add(ok, 0, wxRIGHT, 6);
    row->Add(cancel, 0);
    ok->SetDefault();
    dlg.SetEscapeId(wxID_CANCEL);
    top->Add(row, 0, wxEXPAND | wxALL, pad);

    auto sayKind = [&] {
        std::wstring text;
        switch (kind->GetSelection())
        {
        case VD_SPEAKER:
            text = L"An output device. Programs play into it, and an Input Device "
                   L"block in a session can record what they played.";
            break;
        case VD_MIC:
            text = L"An input device. An Output Device block in a session plays "
                   L"into it, and programs record from it as a microphone.";
            break;
        default:
            text = L"An output device and an input device joined together: what "
                   L"is played into one end comes out of the other, like a "
                   L"loopback cable.";
            break;
        }
        note->SetLabelText(W(text));
        note->Wrap(360);
        dlg.Layout();
        dlg.Fit();
    };
    kind->Bind(wxEVT_CHOICE, [&](wxCommandEvent&) { sayKind(); });

    dlg.SetSizer(top);
    sayKind();
    dlg.CentreOnParent();

    // From the event loop, since a refusal opens a message box: see CallAfter
    // in common.h.
    dlg.Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { dlg.CallAfter([&] {
        const std::wstring n = Trim(WStr(name->GetValue()));
        if (n.empty())
        {
            ErrorBox(&dlg, L"Type a name for the device. It is what other programs "
                           L"will call it in their device lists.");
            name->SetFocus();
            return;
        }
        for (const VirtualDevice& other : g_store.settings.virtualDevices)
        {
            if (IEquals(other.name, n) && (adding || other.nodeName != d.nodeName))
            {
                ErrorBox(&dlg, FormatW(L"There is already a virtual device called %s. "
                                       L"Two devices with one name could not be "
                                       L"told apart in another program's list.",
                                       n.c_str()));
                name->SetFocus();
                return;
            }
        }
        d.name = n;
        if (adding) d.kind = kind->GetSelection();
        d.channels = channels->GetValue();
        d.keep = keep->GetValue();
        d.enabled = enabled->GetValue();
        dlg.EndModal(wxID_OK);
    }); }, wxID_OK);

    LinkMnemonicLabels(&dlg);
    FocusAfterShow(name);
    return dlg.ShowModal() == wxID_OK;
}

class VirtualDevicesDialog : public wxDialog
{
public:
    explicit VirtualDevicesDialog(wxWindow* parent)
        : wxDialog(parent, wxID_ANY, "Virtual Devices", wxDefaultPosition, wxDefaultSize,
                   wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
    {
        auto* top = new wxBoxSizer(wxVERTICAL);
        auto* intro = new wxStaticText(this, wxID_ANY,
            "Devices FastRoute adds to the system, which other programs see as "
            "ordinary speakers and microphones. A cable is one of each, joined.");
        intro->Wrap(460);
        top->Add(intro, 0, wxLEFT | wxRIGHT | wxTOP, 10);

        top->Add(new wxStaticText(this, wxID_ANY, "&Virtual devices:"), 0,
                 wxLEFT | wxRIGHT | wxTOP, 10);
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        m_list = new wxListBox(this, wxID_ANY, wxDefaultPosition, wxSize(420, 160),
                               0, nullptr, wxLB_SINGLE);
        row->Add(m_list, 1, wxEXPAND | wxRIGHT, 6);
        auto* buttons = new wxBoxSizer(wxVERTICAL);
        auto* add = new wxButton(this, wxID_ANY, "&Add...");
        m_edit = new wxButton(this, wxID_ANY, "&Edit...");
        m_remove = new wxButton(this, wxID_ANY, "&Remove");
        buttons->Add(add, 0, wxEXPAND | wxBOTTOM, 4);
        buttons->Add(m_edit, 0, wxEXPAND | wxBOTTOM, 4);
        buttons->Add(m_remove, 0, wxEXPAND);
        row->Add(buttons, 0);
        top->Add(row, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);

        auto* bottom = new wxBoxSizer(wxHORIZONTAL);
        bottom->AddStretchSpacer();
        auto* close = new wxButton(this, wxID_CANCEL, "Close");
        bottom->Add(close, 0);
        top->Add(bottom, 0, wxEXPAND | wxALL, 10);
        SetEscapeId(wxID_CANCEL);
        close->SetDefault();

        SetSizerAndFit(top);
        CentreOnParent();

        // Each of these can open a dialog, so each runs from the event loop:
        // see CallAfter in common.h.
        add->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { CallAfter([this] { Add(); }); });
        m_edit->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { CallAfter([this] { Edit(); }); });
        m_remove->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { CallAfter([this] { Remove(); }); });
        m_list->Bind(wxEVT_LISTBOX_DCLICK, [this](wxCommandEvent&) { CallAfter([this] { Edit(); }); });
        m_list->Bind(wxEVT_LISTBOX, [this](wxCommandEvent&) { SyncButtons(); });
        m_list->Bind(wxEVT_KEY_DOWN, [this](wxKeyEvent& e) {
            const int k = e.GetKeyCode();
            if (e.GetModifiers() == wxMOD_NONE && (k == WXK_DELETE || k == WXK_NUMPAD_DELETE))
            {
                CallAfter([this] { Remove(); });
                return;
            }
            // GTK's list activates a row on Space too; Space only selects here.
            if (e.GetModifiers() == wxMOD_NONE && k == WXK_SPACE) return;
            e.Skip();
        });

        Fill();
        LinkMnemonicLabels(this);
        FocusAfterShow(m_list->GetCount() ? (wxWindow*)m_list : (wxWindow*)add);
    }

private:
    void Fill()
    {
        std::vector<wxString> rows;
        for (const VirtualDevice& d : g_store.settings.virtualDevices)
            rows.push_back(W(DeviceRow(d)));
        SyncListBox(m_list, rows);
        SyncButtons();
    }

    void SyncButtons()
    {
        const bool has = m_list->GetSelection() != wxNOT_FOUND;
        m_edit->Enable(has);
        m_remove->Enable(has);
    }

    // Saves the document and hands the list to PipeWire. Said when PipeWire
    // refuses, since a device that is in the list but not on the system is
    // exactly the thing nobody could otherwise work out.
    void Commit()
    {
        std::wstring err;
        if (!g_store.Save(&err)) ErrorBox(this, err);
        std::wstring syncErr;
        if (!VirtualDevicesSync(g_store.settings.virtualDevices, &syncErr))
            ErrorBox(this, syncErr.empty()
                ? std::wstring(L"The virtual devices could not be brought up to date "
                               L"in PipeWire.")
                : syncErr);
    }

    void Add()
    {
        VirtualDevice d;
        d.name = FormatW(L"FastRoute %zu", g_store.settings.virtualDevices.size() + 1);
        if (!EditVirtualDevice(this, d, true)) { m_list->SetFocus(); return; }
        // Made once, from the first name, and kept: renaming a device later
        // must not orphan the blocks that point at it.
        d.nodeName = MakeVirtualNodeName(d.name, g_store.settings.virtualDevices);
        g_store.settings.virtualDevices.push_back(d);
        Commit();
        Fill();
        SelectListRow(m_list, (int)g_store.settings.virtualDevices.size() - 1);
        SyncButtons();
        m_list->SetFocus();
    }

    void Edit()
    {
        const int i = m_list->GetSelection();
        if (i < 0 || (size_t)i >= g_store.settings.virtualDevices.size()) return;
        VirtualDevice d = g_store.settings.virtualDevices[(size_t)i];
        if (!EditVirtualDevice(this, d, false)) { m_list->SetFocus(); return; }
        g_store.settings.virtualDevices[(size_t)i] = d;
        Commit();
        Fill();
        SelectListRow(m_list, i);
        m_list->SetFocus();
    }

    void Remove()
    {
        const int i = m_list->GetSelection();
        if (i < 0 || (size_t)i >= g_store.settings.virtualDevices.size()) return;
        const VirtualDevice& d = g_store.settings.virtualDevices[(size_t)i];
        if (!AskYesNo(this, FormatW(L"Remove the virtual device %s? Any program using "
                                    L"it will lose it, and so will any block pointed "
                                    L"at it.", d.name.c_str())))
        {
            m_list->SetFocus();
            return;
        }
        g_store.settings.virtualDevices.erase(g_store.settings.virtualDevices.begin() + i);
        Commit();
        Fill();
        SelectListRow(m_list, i);
        SyncButtons();
        m_list->SetFocus();
    }

    wxListBox* m_list = nullptr;
    wxButton* m_edit = nullptr;
    wxButton* m_remove = nullptr;
};

}   // namespace

void ShowVirtualDevicesDialog(wxWindow* parent)
{
    VirtualDevicesDialog dlg(parent);
    dlg.ShowModal();
}
