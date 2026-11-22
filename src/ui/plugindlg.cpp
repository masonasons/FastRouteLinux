#include "ui/blockdlg.h"
#include "plugins/plugins.h"

#include <algorithm>
#include <functional>
#include <memory>

#ifdef __WXGTK__
#include <gtk/gtk.h>
#include <gdk/gdkx.h>
#endif

// ---------------------------------------------------------------------------
// A plugin block's parameters, and the plugin's own editor
//
// The parameter list is the point of this dialog. A plugin's own window is a
// picture of knobs: usable if you can see it, and nothing at all if you cannot.
// So every parameter the plugin declares is listed as text, with its value
// spelled the way the plugin spells it, and edited with a slider or a choice
// like any other setting in FastRoute. The editor is a button next to it, for
// the parts of a plugin its parameter list does not describe.
//
// The dialog loads its own copy of the plugin rather than reaching into the
// one the audio graph is running. That means changes are heard when OK or
// Apply is pressed rather than while the slider moves - the same as every
// other block dialog here - and it keeps the audio thread out of a dialog's
// lifetime.
// ---------------------------------------------------------------------------

namespace {

const int kSliderRange = 1000;

// ---------------------------------------------------------------------------
// The editor window
//
// A frame with one child window the size the plugin asks for, whose X11
// window id is what the plugin is handed to put its own view inside. Both
// formats embed that way on Linux: CLAP's "x11" window API and VST3's
// kPlatformTypeX11EmbedWindowID.
//
// The parameter dialog is modal, and GTK keeps a modal dialog's input to
// itself by grabbing within its window group. The editor is opened from that
// dialog and has to be usable alongside it, so it goes in a window group of
// its own, which the grab does not reach. (The plugin's own X window gets its
// input from the X server directly and was never subject to the grab; what
// the group buys is Escape, and the frame's close button.)
// ---------------------------------------------------------------------------
class EditorFrame : public wxFrame
{
public:
    EditorFrame(wxWindow* owner, PluginInstance* plugin, const wxString& title)
        : wxFrame(owner, wxID_ANY, title, wxDefaultPosition, wxDefaultSize,
                  wxCAPTION | wxSYSTEM_MENU | wxCLOSE_BOX | wxFRAME_FLOAT_ON_PARENT),
          m_plugin(plugin), m_pump(this), m_sizer(this)
    {
        m_host = new wxWindow(this, wxID_ANY, wxDefaultPosition, wxSize(640, 400));
        auto* s = new wxBoxSizer(wxVERTICAL);
        s->Add(m_host, 1, wxEXPAND);
        SetSizer(s);
        SetClientSize(640, 400);

        Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent&) { CloseNow(); });
        // Escape closes it, as it closes a dialog. Only while the frame
        // itself has the keyboard: a key that goes to the plugin's own
        // window is the plugin's.
        Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent& e) {
            if (e.GetKeyCode() == WXK_ESCAPE && e.GetModifiers() == wxMOD_NONE) CloseNow();
            else e.Skip();
        });
        // The plugin's file descriptors and timers are serviced from an
        // application-wide timer as well; this keeps the editor responsive
        // whether or not that one is running, and pumping twice in a tick
        // does nothing the second time.
        m_pump.Bind(wxEVT_TIMER, [](wxTimerEvent&) { PluginsPumpMainThread(); });
        // A plugin may ask to be a different size at any time - a panel that
        // folds out, a zoom setting - and says so through EditorSize.
        m_sizer.Bind(wxEVT_TIMER, [this](wxTimerEvent&) { FollowSize(); });
    }

    // Puts the plugin's view in the window and shows it. False, with `err`
    // set, when there is no window the plugin can be given or it refused.
    bool Open(std::wstring* err)
    {
        unsigned long xid = 0;
#ifdef __WXGTK__
        GtkWidget* top = GetHandle();
        GtkWindowGroup* group = gtk_window_group_new();
        gtk_window_group_add_window(group, GTK_WINDOW(top));
        g_object_unref(group);      // the window holds it now

        GtkWidget* host = m_host->GetHandle();
        gtk_widget_realize(host);
        GdkWindow* gw = m_host->GTKGetDrawingWindow();
        if (!gw) gw = gtk_widget_get_window(host);
        if (gw && GDK_IS_X11_WINDOW(gw))
        {
            // A client-side GDK window has no X window of its own to give.
            gdk_window_ensure_native(gw);
            xid = (unsigned long)gdk_x11_window_get_xid(gw);
            // The plugin talks to the X server on a connection of its own,
            // so the window has to exist on the server - not merely in GDK's
            // queue of requests - before it is named to the plugin. Without
            // this a plugin can be handed a window id the server has not
            // heard of yet, and comes up as a stray top level instead.
            gdk_display_sync(gdk_window_get_display(gw));
        }
#endif
        if (!xid)
        {
            if (err) *err = L"Plugin editors need an X11 display. FastRoute is "
                            L"running on Wayland without XWayland, so the plugin's "
                            L"own window cannot be shown; its parameters are all in "
                            L"the list.";
            return false;
        }

        int w = 640, h = 400;
        if (!m_plugin->OpenEditor(xid, &w, &h, err))
        {
            if (err && err->empty()) *err = L"The plugin's editor would not open.";
            return false;
        }
        m_open = true;

        // The plugin says how big it wants to be; the frame is sized around
        // that rather than the other way round.
        Resize(w, h);
        Show();
        Raise();
        m_pump.Start(10);
        m_sizer.Start(250);
        return true;
    }

    bool IsOpen() const { return m_open; }

    // The plugin is told to let go before the window it is sitting in
    // disappears, not after.
    void CloseNow()
    {
        m_pump.Stop();
        m_sizer.Stop();
        if (m_open && m_plugin) m_plugin->CloseEditor();
        m_open = false;
        if (m_onClosed) m_onClosed();
        Destroy();
    }

    void OnClosed(std::function<void()> f) { m_onClosed = std::move(f); }

private:
    void Resize(int w, int h)
    {
        if (w <= 0 || h <= 0) return;
        m_host->SetMinSize(wxSize(w, h));
        m_host->SetSize(w, h);
        SetClientSize(w, h);
        Layout();
    }

    void FollowSize()
    {
        int w = 0, h = 0;
        if (!m_open || !m_plugin->EditorSize(&w, &h)) return;
        const wxSize have = m_host->GetSize();
        if (w != have.x || h != have.y) Resize(w, h);
    }

    PluginInstance* m_plugin;
    wxWindow* m_host = nullptr;
    wxTimer m_pump, m_sizer;
    bool m_open = false;
    std::function<void()> m_onClosed;
};

// ---------------------------------------------------------------------------
// The parameter dialog
// ---------------------------------------------------------------------------
class PluginDialog : public BlockDialog
{
public:
    PluginDialog(wxWindow* parent, Block& b, PluginInstance* plugin)
        : BlockDialog(parent, "Plugin Block", b), m_plugin(plugin)
    {
        if (m_plugin) m_params = m_plugin->Params();

        Form& f = m_form;
        m_name = f.Note();
        m_list = f.List("&Parameters:", 8);

        m_valueLabel = f.Label("&Value:");
        Body()->Add(m_valueLabel, 0, wxTOP, FromDIP(6));
        auto* line = new wxBoxSizer(wxHORIZONTAL);
        m_slider = new SpeakingSlider(this, 0, kSliderRange, 0,
                                      [this](int pos) { return SliderText(pos); },
                                      kSliderRange / 20);
        m_choice = new wxChoice(this, wxID_ANY, wxDefaultPosition,
                                wxSize(FromDIP(260), -1));
        m_readout = new PlainText(this, wxString(), wxST_NO_AUTORESIZE);
        m_readout->SetMinSize(wxSize(FromDIP(190), -1));
        m_slider->SetReadout(m_readout);
        line->Add(m_slider, 1, wxALIGN_CENTER_VERTICAL);
        line->Add(m_choice, 1, wxALIGN_CENTER_VERTICAL);
        line->Add(m_readout, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, FromDIP(8));
        Body()->Add(line, 0, wxEXPAND | wxTOP, FromDIP(3));
        LinkLabel(m_valueLabel, m_slider);
        LinkLabel(m_valueLabel, m_choice);

        f.Row();
        m_editorBtn = f.Button("&Open plugin editor...");
        m_reset = f.Button("&Reset to defaults");
        f.EndRow();
        AddEnabled();

        if (!m_plugin)
        {
            m_name->SetText(WX(FormatW(
                L"%s could not be loaded from %s. Its settings are kept, so if the "
                L"plugin comes back this block will work again.",
                b.plugName.empty() ? L"This plugin" : b.plugName.c_str(),
                b.plugPath.c_str())));
            m_list->Disable();
            m_editorBtn->Disable();
            m_reset->Disable();
            m_slider->Show(false);
            m_choice->Show(false);
            return;
        }

        const PluginDesc& d = m_plugin->Desc();
        m_name->SetText(WX(FormatW(L"%s%s%s, %s, %d parameters.", d.name.c_str(),
                                   d.vendor.empty() ? L"" : L" by ", d.vendor.c_str(),
                                   PlugFormatName(d.format), (int)m_params.size())));

        // Whatever the block last had is put back before anything is shown,
        // so the list reads as the settings rather than as the defaults.
        for (const auto& kv : b.plugParams) m_plugin->SetParam(kv.first, kv.second);

        FillList();
        SyncValueControls();
        m_editorBtn->Enable(m_plugin->HasEditor());
        if (m_params.empty()) m_readout->SetLabel("none");

        m_list->Bind(wxEVT_LISTBOX, [this](wxCommandEvent&) { SyncValueControls(); });
        m_slider->Bind(wxEVT_SLIDER, [this](wxCommandEvent& e) { e.Skip(); ApplyFromControls(); });
        m_choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { ApplyFromControls(); });
        m_editorBtn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            // Deferred: see the note on CallAfter in common.h.
            wxTheApp->CallAfter([=] { OpenEditor(); });
        });
        m_reset->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            for (const PlugParam& p : m_params) m_plugin->SetParam(p.id, p.defaultValue);
            FillList();
            SyncValueControls();
            m_list->SetFocus();
        });
        // Cancel and Escape: the plugin lets go of its window before the
        // dialog goes, as with OK.
        Bind(wxEVT_BUTTON, [this](wxCommandEvent& e) { CloseEditorWindow(); e.Skip(); },
             wxID_CANCEL);
        // A plugin's own editor may have moved a parameter this dialog has on
        // screen; the list is read again whenever the dialog comes back to the
        // front.
        Bind(wxEVT_ACTIVATE, [this](wxActivateEvent& e) {
            e.Skip();
            if (e.GetActive() && m_editor) RefreshAll();
        });
    }

    ~PluginDialog() override { CloseEditorWindow(); }

    void CloseEditorWindow()
    {
        if (m_editor)
        {
            EditorFrame* ed = m_editor;
            m_editor = nullptr;
            ed->OnClosed(nullptr);
            ed->CloseNow();
        }
    }

private:
    wxBoxSizer* Body() { return m_body; }

    int Selected() const
    {
        const int sel = m_list->GetSelection();
        return (sel == wxNOT_FOUND || (size_t)sel >= m_params.size()) ? -1 : sel;
    }

    wxString RowText(size_t i) const
    {
        const PlugParam& p = m_params[i];
        const double v = m_plugin ? m_plugin->GetParam(p.id) : p.defaultValue;
        const std::wstring text = m_plugin ? m_plugin->ParamText(p.id, v)
                                           : FormatW(L"%.3f", v);
        return WX(FormatW(L"%s: %s", p.name.c_str(), text.c_str()));
    }

    void FillList()
    {
        const int keep = m_list->GetSelection();
        m_list->Freeze();
        m_list->Clear();
        for (size_t i = 0; i < m_params.size(); ++i) m_list->Append(RowText(i));
        m_list->Thaw();
        if (!m_params.empty())
            SelectRow(m_list, keep >= 0 && keep < (int)m_params.size() ? keep : 0);
    }

    // Rows rewritten only where they changed, so a reader is not interrupted
    // by a list being rebuilt underneath it.
    void RefreshAll()
    {
        for (size_t i = 0; i < m_params.size(); ++i)
        {
            const wxString t = RowText(i);
            if (m_list->GetString((unsigned)i) != t) m_list->SetString((unsigned)i, t);
        }
        SyncValueControls();
    }

    double SliderValue(int pos) const
    {
        const int i = Selected();
        if (i < 0) return 0.0;
        const PlugParam& p = m_params[(size_t)i];
        return p.minValue + (p.maxValue - p.minValue) * (double)pos / (double)kSliderRange;
    }

    // The plugin's own spelling of the value - "-6.0 dB", "Low pass" - is
    // what the slider reports, not the position of the thumb along its
    // thousand steps.
    wxString SliderText(int pos) const
    {
        const int i = Selected();
        if (i < 0 || !m_plugin) return wxString();
        return WX(m_plugin->ParamText(m_params[(size_t)i].id, SliderValue(pos)));
    }

    // Shows the right control for whichever parameter is selected: a choice
    // for a choice, a slider for a quantity. The other is hidden rather than
    // left there, so tabbing never lands on a control that does nothing.
    void SyncValueControls()
    {
        const int sel = Selected();
        if (sel < 0 || !m_plugin)
        {
            m_slider->Show(false);
            m_choice->Show(false);
            m_readout->SetLabel(wxString());
            Layout();
            return;
        }

        const PlugParam& p = m_params[(size_t)sel];
        const double v = m_plugin->GetParam(p.id);
        const wxString label = WX(FormatW(L"&Value of %s:", p.name.c_str()));
        if (m_valueLabel->GetLabel() != label)
        {
            m_valueLabel->SetLabel(label);
            NameControl(m_slider, label);
        }
        const double span = p.maxValue - p.minValue;

        if (p.stepped && p.steps > 0 && p.steps <= 64)
        {
            m_slider->Show(false);
            m_choice->Show(true);
            m_choice->Clear();
            for (int k = 0; k <= p.steps; ++k)
            {
                const double step = p.minValue + span * (double)k / (double)p.steps;
                m_choice->Append(WX(m_plugin->ParamText(p.id, step)));
            }
            int at = span > 0.0 ? (int)((v - p.minValue) / span * (double)p.steps + 0.5) : 0;
            at = std::min(std::max(at, 0), p.steps);
            m_choice->SetSelection(at);
            m_readout->SetLabel(WX(m_plugin->ParamText(p.id, v)));
            Layout();
            return;
        }

        m_choice->Show(false);
        m_slider->Show(true);
        int pos = span > 0.0 ? (int)((v - p.minValue) / span * kSliderRange + 0.5) : 0;
        m_slider->SetValue(std::min(std::max(pos, 0), kSliderRange));
        Layout();
    }

    void ApplyFromControls()
    {
        const int sel = Selected();
        if (sel < 0 || !m_plugin) return;
        const PlugParam& p = m_params[(size_t)sel];
        double v = p.defaultValue;
        if (m_choice->IsShown())
        {
            const int at = m_choice->GetSelection();
            if (at == wxNOT_FOUND || p.steps <= 0) return;
            v = p.minValue + (p.maxValue - p.minValue) * (double)at / (double)p.steps;
        }
        else
        {
            v = SliderValue(m_slider->GetValue());
        }
        m_plugin->SetParam(p.id, v);
        if (m_choice->IsShown()) m_readout->SetLabel(WX(m_plugin->ParamText(p.id, v)));
        else m_slider->UpdateReadout();
        const wxString t = RowText((size_t)sel);
        if (m_list->GetString((unsigned)sel) != t) m_list->SetString((unsigned)sel, t);
    }

    void OpenEditor()
    {
        if (!m_plugin) return;
        if (m_editor) { m_editor->Raise(); return; }
        if (!m_plugin->HasEditor())
        {
            InfoBox(this, L"This plugin has no editor of its own. Its parameters are "
                          L"all in the list.");
            return;
        }
        auto* ed = new EditorFrame(this, m_plugin, WX(m_b.plugName + L" - FastRoute"));
        std::wstring err;
        if (!ed->Open(&err))
        {
            ed->Destroy();
            ErrorBox(this, err.empty() ? std::wstring(L"The plugin's editor would not open.")
                                       : err);
            return;
        }
        m_editor = ed;
        ed->OnClosed([this] {
            m_editor = nullptr;
            // Whatever was changed in the plugin's window is what the
            // plugin now says it is set to.
            RefreshAll();
        });
    }

    // Reads every parameter out of the plugin and into the block. This is
    // what makes an edit stick, and it is also how the plugin's own editor is
    // read back: whatever it changed is simply what the plugin now says it is
    // set to.
    void Harvest()
    {
        if (!m_plugin) return;
        m_b.plugParams.clear();
        for (const PlugParam& p : m_params)
            m_b.plugParams.push_back({ p.id, m_plugin->GetParam(p.id) });
    }

    bool Commit() override
    {
        // The plugin's own editor may have changed things this dialog never
        // saw, so everything is read back rather than only what was touched
        // here. Apply leaves that editor open: the whole point of applying is
        // to keep working, and taking the plugin's own window away mid-edit
        // would be the opposite of that. OK closes it, in the destructor.
        Harvest();
        return true;
    }

    PluginInstance* m_plugin;
    std::vector<PlugParam> m_params;
    EditorFrame* m_editor = nullptr;

    NoteText* m_name = nullptr;
    wxListBox* m_list = nullptr;
    wxStaticText* m_valueLabel = nullptr;
    SpeakingSlider* m_slider = nullptr;
    wxChoice* m_choice = nullptr;
    wxStaticText* m_readout = nullptr;
    wxButton* m_editorBtn = nullptr;
    wxButton* m_reset = nullptr;
};

}   // namespace

bool EditPluginBlock(wxWindow* parent, Block& b)
{
    PluginDesc d;
    d.format = b.plugFormat == 1 ? PlugFormat::Vst3 : PlugFormat::Clap;
    d.path = b.plugPath;
    d.uid = b.plugUid;
    d.name = b.plugName;

    std::wstring err;
    std::unique_ptr<PluginInstance> plugin = LoadPlugin(d, &err);
    if (plugin)
    {
        // A plugin has to be running before it will answer about its
        // parameters in any useful way, so it is started here at the rate the
        // session would use. Nothing is fed through it.
        std::wstring startErr;
        if (!plugin->Start(kDefaultRate, kMaxRenderBlock, &startErr))
            LogError(FormatW(L"%s would not start for its settings dialog. %s",
                             d.name.c_str(), startErr.c_str()));
    }
    else if (!err.empty())
    {
        LogError(err);
    }

    bool ok = false;
    {
        PluginDialog dlg(parent, b, plugin.get());
        ok = dlg.Run();
        dlg.CloseEditorWindow();
    }
    if (plugin) plugin->Stop();
    return ok;
}
