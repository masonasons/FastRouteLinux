#include "ui/widgets.h"

#include <algorithm>

#ifdef __WXGTK__
#include <gtk/gtk.h>
#endif

// ---------------------------------------------------------------------------
// Strings
// ---------------------------------------------------------------------------

wxString StripMnemonic(const wxString& label)
{
    wxString out;
    out.reserve(label.length());
    for (size_t i = 0; i < label.length(); ++i)
    {
        if (label[i] == '&')
        {
            // "&&" is an ampersand that is meant; a lone one marks the key.
            if (i + 1 < label.length() && label[i + 1] == '&') { out += '&'; ++i; }
            continue;
        }
        out += label[i];
    }
    return out;
}

// ---------------------------------------------------------------------------
// Labels
//
// On Windows a static control names whatever control follows it, and a
// screen reader asks the control for its name and gets the static's text.
// GTK names a control after the labels whose mnemonic widget it is, and
// wxWidgets points a label's mnemonic at the next control's outer widget when
// it builds the tab order - which for a slider is a box with the scale inside
// it, so the scale that takes the focus has no name at all. It also rebuilds
// the tab order, and repoints the mnemonics, every time a control is enabled.
//
// So the name goes on the accessible of the widget that takes the focus, as a
// labelled-by relation (which GTK then leaves alone) and, where the toolkit
// would otherwise give it no name, as the name itself. A combo box is the one
// exception: GTK 3 names a combo box after its current choice, which is how a
// reader knows what it is set to, so it gets the relation and keeps its name.
// ---------------------------------------------------------------------------

#ifdef __WXGTK__
// The widget in a control that takes the focus: its own, or one inside it.
// A scrolled window can take the focus too, but the list or text inside it is
// what is read.
static GtkWidget* FindFocusable(GtkWidget* w)
{
    if (!w) return nullptr;
    if (gtk_widget_get_can_focus(w) && !GTK_IS_SCROLLED_WINDOW(w)) return w;
    if (!GTK_IS_CONTAINER(w)) return nullptr;
    GList* children = gtk_container_get_children(GTK_CONTAINER(w));
    GtkWidget* found = nullptr;
    for (GList* c = children; c && !found; c = c->next)
        found = FindFocusable(GTK_WIDGET(c->data));
    g_list_free(children);
    return found;
}

static GtkWidget* AccessibleTarget(wxWindow* control)
{
    GtkWidget* outer = control->GetHandle();
    if (outer && GTK_IS_COMBO_BOX(outer)) return outer;
    GtkWidget* t = FindFocusable(control->GetConnectWidget());
    if (!t) t = FindFocusable(outer);
    return t ? t : outer;
}

// Whether the toolkit leaves this kind of widget unnamed, so that the name has
// to be set rather than merely related.
static bool WantsExplicitName(GtkWidget* w)
{
    return GTK_IS_RANGE(w) || GTK_IS_ENTRY(w) || GTK_IS_TEXT_VIEW(w) ||
           GTK_IS_TREE_VIEW(w);
}
#endif

void NameControl(wxWindow* control, const wxString& name)
{
    if (!control) return;
    const wxString plain = StripMnemonic(name);
    control->SetName(plain);
#ifdef __WXGTK__
    GtkWidget* target = AccessibleTarget(control);
    if (!target || GTK_IS_COMBO_BOX(target)) return;
    if (AtkObject* acc = gtk_widget_get_accessible(target))
        atk_object_set_name(acc, plain.utf8_str());
#endif
}

void LinkLabel(wxStaticText* label, wxWindow* control)
{
    if (!label || !control) return;
    const wxString plain = StripMnemonic(label->GetLabel());
    control->SetName(plain);
#ifdef __WXGTK__
    GtkWidget* lw = label->GetHandle();
    GtkWidget* target = AccessibleTarget(control);
    if (!lw || !target) return;
    if (GTK_IS_LABEL(lw)) gtk_label_set_mnemonic_widget(GTK_LABEL(lw), target);

    AtkObject* source = gtk_widget_get_accessible(lw);
    AtkObject* acc = gtk_widget_get_accessible(target);
    if (source && acc)
    {
        atk_object_add_relationship(acc, ATK_RELATION_LABELLED_BY, source);
        atk_object_add_relationship(source, ATK_RELATION_LABEL_FOR, acc);
        if (WantsExplicitName(target)) atk_object_set_name(acc, plain.utf8_str());
    }
#endif
}

PlainText::PlainText(wxWindow* parent, const wxString& text, long style)
    : wxStaticText(parent, wxID_ANY, text, wxDefaultPosition, wxDefaultSize, style)
{
}

NoteText::NoteText(wxWindow* parent, const wxString& text, int wrapPx)
    : PlainText(parent, wxString()), m_wrapPx(wrapPx)
{
    SetText(text);
}

void NoteText::SetText(const wxString& text)
{
    // Rewriting a note with the words it already has would still be a change
    // a reader might announce.
    if (GetLabel() == text) return;
    SetLabel(text);
    Wrap(m_wrapPx);
    InvalidateBestSize();

    wxWindow* top = wxGetTopLevelParent(this);
    if (!top || !top->GetSizer()) return;
    top->Layout();
    // Grow, never shrink: a dialog that jumps about as a note gets shorter
    // is worse than one with a little room to spare.
    const wxSize need = top->GetSizer()->GetMinSize();
    const wxSize have = top->GetClientSize();
    if (need.y > have.y || need.x > have.x)
        top->SetClientSize(std::max(need.x, have.x), std::max(need.y, have.y));
}

// ---------------------------------------------------------------------------
// What a slider says its value is
//
// A GtkScale reports its position as its accessible value, and a position is
// not a parameter. The parametric frequency slider sits at 685 for 2 kHz,
// because 685 is where the thumb is on a logarithmic scale of a thousand
// steps. A pan hard left reports -100. A gain reports -6 with no dB after it.
// The readout beside the slider says the right thing in every case, but that
// readout is not what gets read when the arrow key moves the thumb: the reader
// reads the control that has focus, and the control says where the thumb is.
//
// AT-SPI has a place for the words: the Value interface's Text, which ATK
// fills from AtkValue's get_value_and_text. GTK 3's scale leaves it empty, so
// Linda and Orca fall back to the number. That one function is replaced here
// - on the scale accessible's class, once, and answering only for scales that
// belong to a SpeakingSlider; every other scale gets GTK's own answer - with
// one that asks the slider's formatter.
//
// The value change event itself is GTK's: the scale's accessible already
// raises one when the adjustment moves, and nothing here raises another. The
// words are worked out when the reader asks for them, from the value the
// scale has then, so there is no window in which they can be the old ones.
// ---------------------------------------------------------------------------

#ifdef __WXGTK__
static const char* const kSliderKey = "fastroute-speaking-slider";

static void (*s_gtkValueAndText)(AtkValue*, gdouble*, gchar**) = nullptr;

static void SliderValueAndText(AtkValue* obj, gdouble* value, gchar** text)
{
    if (s_gtkValueAndText) s_gtkValueAndText(obj, value, text);
    else if (text) *text = nullptr;

    GtkWidget* w = gtk_accessible_get_widget(GTK_ACCESSIBLE(obj));
    if (!w) return;
    if (!s_gtkValueAndText && value && GTK_IS_RANGE(w))
        *value = gtk_range_get_value(GTK_RANGE(w));

    SpeakingSlider* s = static_cast<SpeakingSlider*>(
        g_object_get_data(G_OBJECT(w), kSliderKey));
    if (!s || !text) return;
    g_free(*text);
    *text = g_strdup(s->ValueText().utf8_str());
}

static void HookScaleAccessible(GtkWidget* scale)
{
    AtkObject* acc = gtk_widget_get_accessible(scale);
    if (!acc || !ATK_IS_VALUE(acc)) return;
    gpointer klass = G_OBJECT_GET_CLASS(acc);
    AtkValueIface* iface = static_cast<AtkValueIface*>(
        g_type_interface_peek(klass, ATK_TYPE_VALUE));
    if (!iface || iface->get_value_and_text == SliderValueAndText) return;
    s_gtkValueAndText = iface->get_value_and_text;
    iface->get_value_and_text = SliderValueAndText;
}

// The keys reach the scale before wxWidgets sees them - its handlers are on
// the box - and the scale's own key bindings would act on them first, so they
// are taken here, on the scale, ahead of the bindings.
static gboolean ScaleKey(GtkWidget*, GdkEventKey* ev, gpointer data)
{
    const guint mods = ev->state & (GDK_SHIFT_MASK | GDK_CONTROL_MASK |
                                    GDK_MOD1_MASK | GDK_SUPER_MASK);
    if (mods) return FALSE;
    int k = 0;
    switch (ev->keyval)
    {
    case GDK_KEY_Up:        case GDK_KEY_KP_Up:        k = WXK_UP; break;
    case GDK_KEY_Down:      case GDK_KEY_KP_Down:      k = WXK_DOWN; break;
    case GDK_KEY_Left:      case GDK_KEY_KP_Left:      k = WXK_LEFT; break;
    case GDK_KEY_Right:     case GDK_KEY_KP_Right:     k = WXK_RIGHT; break;
    case GDK_KEY_Page_Up:   case GDK_KEY_KP_Page_Up:   k = WXK_PAGEUP; break;
    case GDK_KEY_Page_Down: case GDK_KEY_KP_Page_Down: k = WXK_PAGEDOWN; break;
    case GDK_KEY_Home:      case GDK_KEY_KP_Home:      k = WXK_HOME; break;
    case GDK_KEY_End:       case GDK_KEY_KP_End:       k = WXK_END; break;
    default: return FALSE;
    }
    return static_cast<SpeakingSlider*>(data)->HandleKey(k) ? TRUE : FALSE;
}

// Alt and the label's letter. wxWidgets points the mnemonic at the box round
// the scale, which cannot take the focus, so the box passes it on.
static gboolean BoxMnemonic(GtkWidget*, gboolean, gpointer scale)
{
    gtk_widget_grab_focus(GTK_WIDGET(scale));
    return TRUE;
}
#endif

SpeakingSlider::SpeakingSlider(wxWindow* parent, int lo, int hi, int value,
                               Formatter fmt, int page)
    : wxSlider(parent, wxID_ANY, std::min(std::max(value, lo), hi), lo, hi,
               wxDefaultPosition, wxSize(parent->FromDIP(260), -1),
               wxSL_HORIZONTAL),
      m_fmt(std::move(fmt))
{
    SetLineSize(1);
    SetPageSize(page > 0 ? page : std::max(1, (hi - lo) / 10));

#ifdef __WXGTK__
    GtkWidget* box = GetHandle();
    GtkWidget* scale = FindFocusable(box);
    if (scale && GTK_IS_SCALE(scale))
    {
        m_scale = scale;
        g_object_set_data(G_OBJECT(scale), kSliderKey, this);
        HookScaleAccessible(scale);
        g_signal_connect(scale, "key-press-event", G_CALLBACK(ScaleKey), this);
        if (box != scale)
            g_signal_connect(box, "mnemonic-activate", G_CALLBACK(BoxMnemonic), scale);
    }
#endif

    Bind(wxEVT_SLIDER, &SpeakingSlider::OnChanged, this);
}

SpeakingSlider::~SpeakingSlider()
{
#ifdef __WXGTK__
    // The accessible can outlive the window by a moment, and a reader asking
    // it for its value then must not reach a slider that has gone.
    if (m_scale) g_object_set_data(G_OBJECT(m_scale), kSliderKey, nullptr);
#endif
}

void SpeakingSlider::SetReadout(wxStaticText* readout)
{
    m_readout = readout;
    UpdateReadout();
}

void SpeakingSlider::SetFormatter(Formatter fmt)
{
    m_fmt = std::move(fmt);
    UpdateReadout();
}

wxString SpeakingSlider::ValueText() const
{
    const int v = GetValue();
    return m_fmt ? m_fmt(v) : wxString::Format("%d", v);
}

void SpeakingSlider::UpdateReadout()
{
    if (!m_readout) return;
    const wxString t = ValueText();
    if (m_readout->GetLabel() != t) m_readout->SetLabel(t);
}

void SpeakingSlider::SetValue(int value)
{
    value = std::min(std::max(value, GetMin()), GetMax());
    wxSlider::SetValue(value);
    UpdateReadout();
}

void SpeakingSlider::SetRange(int lo, int hi)
{
    wxSlider::SetRange(lo, hi);
    UpdateReadout();
}

bool SpeakingSlider::Enable(bool enable)
{
    if (m_readout) m_readout->Enable(enable);
    return wxSlider::Enable(enable);
}

bool SpeakingSlider::Show(bool show)
{
    if (m_readout) m_readout->Show(show);
    return wxSlider::Show(show);
}

void SpeakingSlider::OnChanged(wxCommandEvent& e)
{
    UpdateReadout();
    e.Skip();      // the dialog wants to hear about it too
}

// Sliders: up raises the value, down lowers it.
//
// GtkRange takes its key directions from its geometry and its own idea of
// which way is forward, and a horizontal scale also wants Left and Right for
// itself. Rather than rely on what one theme or one GTK release does with
// them, the keys that move the value are handled here, so that every key that
// moves a value moves it the way its name says - nobody turns a volume up by
// pressing Down, and driving a slider blind, one arrow at a time with the
// reader saying the new value after each, a control that disagrees with the
// word for it is worse than merely surprising.
bool SpeakingSlider::HandleKey(int k)
{
    const int page = std::max(1, GetPageSize());
    switch (k)
    {
    case WXK_UP: case WXK_RIGHT:   StepBy(+1); return true;
    case WXK_DOWN: case WXK_LEFT:  StepBy(-1); return true;
    case WXK_PAGEUP:               StepBy(+page); return true;
    case WXK_PAGEDOWN:             StepBy(-page); return true;
    case WXK_HOME:                 StepBy(GetMin() - GetValue()); return true;
    case WXK_END:                  StepBy(GetMax() - GetValue()); return true;
    }
    return false;
}

void SpeakingSlider::StepBy(int by)
{
    const int was = GetValue();
    const int now = std::min(std::max(was + by, GetMin()), GetMax());
    if (now == was) return;     // at an end, which is not a change

    SetValue(now);

    // What a mouse drag would have sent, so a dialog needs one handler.
    wxCommandEvent ev(wxEVT_SLIDER, GetId());
    ev.SetInt(now);
    ev.SetEventObject(this);
    ProcessWindowEvent(ev);
}

SpeakingSlider::Formatter SuffixFormat(const wxString& suffix)
{
    return [suffix](int v) { return wxString::Format("%d", v) + suffix; };
}

SpeakingSlider::Formatter SignedDbFormat()
{
    return [](int v) { return wxString::Format("%+d dB", v); };
}

SpeakingSlider* MakeVolumeSlider(wxWindow* parent, int value)
{
    return new SpeakingSlider(parent, 0, 150, value, SuffixFormat("%"), 10);
}

SpeakingSlider* MakeDbSlider(wxWindow* parent, int limit, int value)
{
    return new SpeakingSlider(parent, -limit, limit, value, SignedDbFormat(), 3);
}

// ---------------------------------------------------------------------------
// Lists
// ---------------------------------------------------------------------------

#ifdef __WXGTK__
namespace {
struct ListKeyHandlers
{
    std::function<void()> onEnter, onDelete;
};

// GtkWidget's "event" signal comes before "key-press-event", and so before
// every handler on that - which is where wxWidgets' GTK list box answers
// Enter itself, by sending a double click and then pressing the dialog's
// default button, before any wx key event is sent at all. A list whose Enter
// means "change this one" would also close the dialog.
gboolean ListKeyEvent(GtkWidget*, GdkEvent* ev, gpointer data)
{
    if (ev->type != GDK_KEY_PRESS) return FALSE;
    const GdkEventKey* k = &ev->key;
    if (k->state & (GDK_SHIFT_MASK | GDK_CONTROL_MASK | GDK_MOD1_MASK | GDK_SUPER_MASK))
        return FALSE;
    auto* h = static_cast<ListKeyHandlers*>(data);
    switch (k->keyval)
    {
    case GDK_KEY_Return: case GDK_KEY_KP_Enter: case GDK_KEY_ISO_Enter:
        if (!h->onEnter) return FALSE;
        h->onEnter();
        return TRUE;
    case GDK_KEY_Delete: case GDK_KEY_KP_Delete:
        if (!h->onDelete) return FALSE;
        h->onDelete();
        return TRUE;
    }
    return FALSE;
}

void FreeListKeys(gpointer data, GClosure*)
{
    delete static_cast<ListKeyHandlers*>(data);
}
}   // namespace
#endif

void ListKeys(wxWindow* list, std::function<void()> onEnter,
              std::function<void()> onDelete)
{
    if (!list) return;
#ifdef __WXGTK__
    GtkWidget* target = FindFocusable(list->GetConnectWidget());
    if (!target) target = list->GetHandle();
    auto* h = new ListKeyHandlers{ std::move(onEnter), std::move(onDelete) };
    g_signal_connect_data(target, "event", G_CALLBACK(ListKeyEvent), h,
                          FreeListKeys, GConnectFlags(0));
#else
    list->Bind(wxEVT_KEY_DOWN, [onEnter, onDelete](wxKeyEvent& e) {
        const int k = e.GetKeyCode();
        if (e.GetModifiers() == wxMOD_NONE)
        {
            if ((k == WXK_RETURN || k == WXK_NUMPAD_ENTER) && onEnter) { onEnter(); return; }
            if ((k == WXK_DELETE || k == WXK_NUMPAD_DELETE) && onDelete) { onDelete(); return; }
        }
        e.Skip();
    });
#endif
}

void SelectRow(wxListBox* list, int row)
{
    if (!list) return;
    if (row < 0 || row >= (int)list->GetCount())
    {
        list->SetSelection(wxNOT_FOUND);
        return;
    }
    list->SetSelection(row);
#ifdef __WXGTK__
    GtkWidget* tw = list->GetConnectWidget();
    if (!tw || !GTK_IS_TREE_VIEW(tw)) return;
    GtkTreeView* tree = GTK_TREE_VIEW(tw);
    // wxWidgets listens to the selection with the list as its data; quiet
    // while the cursor moves, since the row is already the selected one.
    GtkTreeSelection* sel = gtk_tree_view_get_selection(tree);
    g_signal_handlers_block_matched(sel, G_SIGNAL_MATCH_DATA, 0, 0, nullptr, nullptr, list);
    GtkTreePath* path = gtk_tree_path_new_from_indices(row, -1);
    gtk_tree_view_set_cursor(tree, path, nullptr, FALSE);
    gtk_tree_path_free(path);
    g_signal_handlers_unblock_matched(sel, G_SIGNAL_MATCH_DATA, 0, 0, nullptr, nullptr, list);
#endif
}

// ---------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------

Form::Form(wxWindow* parent, wxBoxSizer* sizer)
    : m_parent(parent), m_sizer(sizer), m_wrap(parent->FromDIP(460))
{
}

wxSizer* Form::Target()
{
    return m_row ? static_cast<wxSizer*>(m_row) : static_cast<wxSizer*>(m_sizer);
}

void Form::Place(wxStaticText* label, wxWindow* control, int proportion, int flags)
{
    const int gap = m_parent->FromDIP(3);
    if (m_row)
    {
        // A column of its own: the label over the control, beside the last.
        auto* col = new wxBoxSizer(wxVERTICAL);
        if (label) col->Add(label, 0, wxBOTTOM, gap);
        if (control) col->Add(control, 0, wxEXPAND);
        m_row->Add(col, 1, wxRIGHT | wxALIGN_BOTTOM, m_parent->FromDIP(12));
        return;
    }
    if (label) m_sizer->Add(label, 0, wxTOP, m_parent->FromDIP(6));
    if (control) m_sizer->Add(control, proportion, flags | wxTOP, gap);
}

wxStaticText* Form::Label(const wxString& text)
{
    m_lastLabel = new wxStaticText(m_parent, wxID_ANY, text);
    return m_lastLabel;
}

NoteText* Form::Note(const wxString& text)
{
    auto* n = new NoteText(m_parent, text, m_row ? m_wrap / 2 : m_wrap);
    if (m_row) m_row->Add(n, 1, wxRIGHT | wxALIGN_CENTER_VERTICAL, m_parent->FromDIP(12));
    else m_sizer->Add(n, 0, wxEXPAND | wxTOP, m_parent->FromDIP(6));
    return n;
}

wxTextCtrl* Form::Text(const wxString& label, const wxString& value, long style,
                       int widthChars)
{
    wxStaticText* l = Label(label);
    wxSize size = wxDefaultSize;
    if (widthChars > 0) size.x = m_parent->GetCharWidth() * widthChars;
    auto* t = new wxTextCtrl(m_parent, wxID_ANY, value, wxDefaultPosition, size, style);
    LinkLabel(l, t);
    Place(l, t, 0, widthChars > 0 ? 0 : wxEXPAND);
    return t;
}

wxTextCtrl* Form::InlineText(const wxString& label, const wxString& value,
                             int widthChars)
{
    wxStaticText* l = Label(label);
    auto* t = new wxTextCtrl(m_parent, wxID_ANY, value, wxDefaultPosition,
                             wxSize(m_parent->GetCharWidth() * std::max(widthChars, 4), -1));
    LinkLabel(l, t);
    auto* line = new wxBoxSizer(wxHORIZONTAL);
    line->Add(l, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, m_parent->FromDIP(8));
    line->Add(t, 0, wxALIGN_CENTER_VERTICAL);
    if (m_row) m_row->Add(line, 0, wxRIGHT | wxALIGN_BOTTOM, m_parent->FromDIP(12));
    else m_sizer->Add(line, 0, wxTOP, m_parent->FromDIP(6));
    return t;
}

wxChoice* Form::Choice(const wxString& label, int widthChars)
{
    wxStaticText* l = Label(label);
    wxSize size = wxDefaultSize;
    if (widthChars > 0) size.x = m_parent->GetCharWidth() * widthChars;
    auto* c = new wxChoice(m_parent, wxID_ANY, wxDefaultPosition, size);
    LinkLabel(l, c);
    Place(l, c, 0, widthChars > 0 ? 0 : wxEXPAND);
    return c;
}

wxListBox* Form::List(const wxString& label, int rows)
{
    wxStaticText* l = Label(label);
    auto* list = new wxListBox(m_parent, wxID_ANY, wxDefaultPosition,
                               wxSize(-1, m_parent->GetCharHeight() * (rows + 1)),
                               0, nullptr, wxLB_SINGLE);
    LinkLabel(l, list);
    Place(l, list, 1);
    return list;
}

wxCheckListBox* Form::CheckList(const wxString& label, int rows)
{
    wxStaticText* l = Label(label);
    auto* list = new wxCheckListBox(m_parent, wxID_ANY, wxDefaultPosition,
                                    wxSize(-1, m_parent->GetCharHeight() * (rows + 1)));
    LinkLabel(l, list);
    Place(l, list, 1);
    return list;
}

wxCheckBox* Form::Check(const wxString& label, bool value)
{
    auto* c = new wxCheckBox(m_parent, wxID_ANY, label);
    c->SetValue(value);
    c->SetName(StripMnemonic(label));
    Place(nullptr, c, 0, 0);
    return c;
}

wxRadioButton* Form::Radio(const wxString& label, bool value, bool first)
{
    auto* r = new wxRadioButton(m_parent, wxID_ANY, label, wxDefaultPosition,
                                wxDefaultSize, first ? wxRB_GROUP : 0);
    r->SetValue(value);
    r->SetName(StripMnemonic(label));
    Place(nullptr, r, 0, 0);
    return r;
}

wxButton* Form::Button(const wxString& label, wxWindowID id)
{
    auto* b = new wxButton(m_parent, id, label);
    b->SetName(StripMnemonic(label));
    if (m_row) m_row->Add(b, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, m_parent->FromDIP(8));
    else m_sizer->Add(b, 0, wxTOP, m_parent->FromDIP(6));
    return b;
}

SpeakingSlider* Form::Slider(const wxString& label, int lo, int hi, int value,
                             SpeakingSlider::Formatter fmt, int page)
{
    wxStaticText* l = Label(label);
    auto* s = new SpeakingSlider(m_parent, lo, hi, value, std::move(fmt), page);
    auto* readout = new PlainText(m_parent, wxString(), wxST_NO_AUTORESIZE);
    readout->SetMinSize(wxSize(m_parent->FromDIP(190), -1));
    s->SetReadout(readout);
    LinkLabel(l, s);

    auto* line = new wxBoxSizer(wxHORIZONTAL);
    line->Add(s, 1, wxALIGN_CENTER_VERTICAL);
    line->Add(readout, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, m_parent->FromDIP(8));

    const int gap = m_parent->FromDIP(3);
    if (m_row)
    {
        auto* col = new wxBoxSizer(wxVERTICAL);
        col->Add(l, 0, wxBOTTOM, gap);
        col->Add(line, 0, wxEXPAND);
        m_row->Add(col, 1, wxRIGHT, m_parent->FromDIP(12));
    }
    else
    {
        m_sizer->Add(l, 0, wxTOP, m_parent->FromDIP(6));
        m_sizer->Add(line, 0, wxEXPAND | wxTOP, gap);
    }
    return s;
}

SpeakingSlider* Form::Volume(int value)
{
    return Slider("&Volume:", 0, 150, value, SuffixFormat("%"), 10);
}

void Form::Row()
{
    EndRow();
    m_row = new wxBoxSizer(wxHORIZONTAL);
    m_sizer->Add(m_row, 0, wxEXPAND | wxTOP, m_parent->FromDIP(6));
}

void Form::EndRow()
{
    m_row = nullptr;
}

void Form::Add(wxWindow* control, wxStaticText* label, int proportion)
{
    if (label) LinkLabel(label, control);
    Place(label, control, proportion, proportion ? wxEXPAND : 0);
}

void Form::Space(int px)
{
    Target()->AddSpacer(m_parent->FromDIP(px));
}

wxSizer* AddDialogButtons(wxDialog* dlg, wxBoxSizer* body, bool apply)
{
    auto* row = new wxBoxSizer(wxHORIZONTAL);
    row->AddStretchSpacer(1);
    const int gap = dlg->FromDIP(6);
    if (apply)
    {
        auto* a = new wxButton(dlg, wxID_APPLY, "&Apply");
        row->Add(a, 0, wxLEFT, gap);
    }
    auto* ok = new wxButton(dlg, wxID_OK, "OK");
    auto* cancel = new wxButton(dlg, wxID_CANCEL, "Cancel");
    row->Add(ok, 0, wxLEFT, gap);
    row->Add(cancel, 0, wxLEFT, gap);
    ok->SetDefault();
    dlg->SetAffirmativeId(wxID_OK);
    dlg->SetEscapeId(wxID_CANCEL);
    body->Add(row, 0, wxEXPAND | wxTOP, dlg->FromDIP(12));
    return row;
}

void FinishLayout(wxDialog* dlg, wxBoxSizer* body)
{
    auto* outer = new wxBoxSizer(wxVERTICAL);
    outer->Add(body, 1, wxEXPAND | wxALL, dlg->FromDIP(12));
    dlg->SetSizerAndFit(outer);
    dlg->CentreOnParent();
#ifdef __WXGTK__
    // wxWidgets' dialogs are plain GTK windows, which report themselves as
    // frames. A screen reader reads a dialog's text when it opens - the notes
    // under the controls, which is where these dialogs explain themselves -
    // and it knows to because the role says dialog.
    if (GtkWidget* w = dlg->GetHandle())
        if (AtkObject* acc = gtk_widget_get_accessible(w))
            atk_object_set_role(acc, ATK_ROLE_DIALOG);
#endif
}
