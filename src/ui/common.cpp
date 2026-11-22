#include "ui/common.h"

#include <wx/dirdlg.h>
#include <wx/filename.h>
#include <wx/spinctrl.h>

#include <gtk/gtk.h>
#ifdef GDK_WINDOWING_X11
#include <gdk/gdkx.h>
#endif
// Xlib defines Status as a macro, which would break Engine::Status.
#ifdef Status
#undef Status
#endif

// ---------------------------------------------------------------------------
// Errors
//
// Every error the application reports goes through here: a message box when
// there is a window to put one over, and always the error log, so there is one
// place to go back to after the box has been dismissed.
// ---------------------------------------------------------------------------

void ErrorBox(wxWindow* owner, const std::wstring& msg)
{
    LogError(msg);
    if (!wxTheApp) return;
    wxMessageBox(W(msg), "FastRoute", wxOK | wxICON_ERROR, owner ? owner : g_mainWnd);
}

void InfoBox(wxWindow* owner, const std::wstring& msg)
{
    if (!wxTheApp) return;
    wxMessageBox(W(msg), "FastRoute", wxOK | wxICON_INFORMATION, owner ? owner : g_mainWnd);
}

bool AskYesNo(wxWindow* parent, const std::wstring& question)
{
    return wxMessageBox(W(question), "FastRoute", wxYES_NO | wxICON_QUESTION,
                        parent) == wxYES;
}

// ---------------------------------------------------------------------------
// Labels, for the screen reader
// ---------------------------------------------------------------------------

// The widget in a control that takes the focus: its own, or one inside it (a
// slider's scale, a list's tree view inside its scrolled window).
static GtkWidget* FocusTarget(GtkWidget* w)
{
    if (!w) return nullptr;
    if (gtk_widget_get_can_focus(w) && !GTK_IS_SCROLLED_WINDOW(w)) return w;
    if (!GTK_IS_CONTAINER(w)) return nullptr;
    GList* children = gtk_container_get_children(GTK_CONTAINER(w));
    GtkWidget* found = nullptr;
    for (GList* c = children; c && !found; c = c->next)
        found = FocusTarget(GTK_WIDGET(c->data));
    g_list_free(children);
    return found;
}

void LinkMnemonicLabels(wxWindow* root)
{
    // As on Windows, a label with a mnemonic ("&Sessions:") names the control
    // that follows it. wxWidgets links it to the control's outer widget, which
    // for a list box, a multi-line text or a tree is a scrolled window around
    // what takes the focus: the screen reader then finds no name on what has
    // focus. Name that too.
    const wxWindowList& children = root->GetChildren();
    for (auto it = children.begin(); it != children.end(); ++it)
    {
        auto* text = wxDynamicCast(*it, wxStaticText);
        if (!text) continue;
        wxString mnemonic = text->GetLabel();
        mnemonic.Replace("&&", "");
        if (mnemonic.Find('&') == wxNOT_FOUND) continue;
        GtkWidget* label = text->GetHandle();
        if (!label || !GTK_IS_LABEL(label)) continue;
        GtkWidget* current = gtk_label_get_mnemonic_widget(GTK_LABEL(label));
        for (auto next = std::next(it); next != children.end(); ++next)
        {
            wxWindow* w = *next;
            if (wxDynamicCast(w, wxStaticText)) break;   // another label first
            if (!w->AcceptsFocus() && !w->AcceptsFocusFromKeyboard()) continue;
            GtkWidget* focus = FocusTarget(w->GetConnectWidget());
            if (!focus) focus = FocusTarget(w->GetHandle());
            if (focus && focus != current)
            {
                // wxWidgets sets the mnemonic again when it builds the tab
                // order, so the name goes on the accessible itself, which stays.
                AtkObject* target = gtk_widget_get_accessible(focus);
                AtkObject* source = gtk_widget_get_accessible(label);
                if (target && source)
                {
                    atk_object_add_relationship(target, ATK_RELATION_LABELLED_BY, source);
                    atk_object_add_relationship(source, ATK_RELATION_LABEL_FOR, target);
                    // A list or a text field has no name of its own, and not
                    // every screen reader follows the relation: the label's
                    // words, without the mnemonic, go on as its name too.
                    const char* had = atk_object_get_name(target);
                    if (!had || !*had)
                        atk_object_set_name(target, text->GetLabelText().utf8_str());
                }
                if (!current) gtk_label_set_mnemonic_widget(GTK_LABEL(label), focus);
            }
            else if (focus && !current)
                gtk_label_set_mnemonic_widget(GTK_LABEL(label), focus);
            break;
        }
    }
    for (wxWindow* child : children) LinkMnemonicLabels(child);
}

void SetAccessibleName(wxWindow* w, const wxString& name)
{
    if (!w) return;
    GtkWidget* focus = FocusTarget(w->GetConnectWidget());
    if (!focus) focus = FocusTarget(w->GetHandle());
    if (!focus) focus = w->GetHandle();
    if (!focus) return;
    AtkObject* acc = gtk_widget_get_accessible(focus);
    if (acc) atk_object_set_name(acc, name.utf8_str());
}

// ---------------------------------------------------------------------------

wxTextCtrl* MakeReadOnlyText(wxWindow* parent, int lines)
{
    auto* t = new wxTextCtrl(parent, wxID_ANY, wxEmptyString, wxDefaultPosition,
                             wxDefaultSize,
                             wxTE_MULTILINE | wxTE_READONLY | wxTE_WORDWRAP);
    const int h = t->GetCharHeight() * (lines + 1);
    t->SetMinSize(wxSize(-1, h));
    return t;
}

void SetTextIfChanged(wxTextCtrl* t, const wxString& text)
{
    if (t && t->GetValue() != text) t->ChangeValue(text);
}

void SetLabelIfChanged(wxStaticText* t, const wxString& text)
{
    if (t && t->GetLabelText() != text)
    {
        // Set as text rather than as a label, so an ampersand in a session's
        // name is shown rather than taken for a mnemonic.
        t->SetLabelText(text);
        if (t->GetParent()) t->GetParent()->Layout();
    }
}

void SelectListRow(wxListBox* list, int i)
{
    const int count = (int)list->GetCount();
    if (count == 0) return;
    if (i < 0) i = 0;
    if (i >= count) i = count - 1;
    // The row a screen reader is on is GTK's cursor, which is not the same
    // thing as the selection: SetSelection alone leaves the reader on the
    // old row while the highlight moves. Setting the cursor selects the row
    // as well, in a single selection list.
    if (list->m_treeview)
    {
        GtkTreeView* tv = GTK_TREE_VIEW(list->m_treeview);
        GtkTreePath* at = nullptr;
        gtk_tree_view_get_cursor(tv, &at, nullptr);
        const bool there = at && gtk_tree_path_get_depth(at) > 0 &&
                           gtk_tree_path_get_indices(at)[0] == i;
        if (at) gtk_tree_path_free(at);
        if (!there || list->GetSelection() != i)
        {
            GtkTreePath* path = gtk_tree_path_new_from_indices(i, -1);
            gtk_tree_view_set_cursor(tv, path, nullptr, FALSE);
            gtk_tree_path_free(path);
        }
    }
    if (list->GetSelection() != i) list->SetSelection(i);
    list->EnsureVisible(i);
}

void SyncListBox(wxListBox* list, const std::vector<wxString>& rows)
{
    const int keep = list->GetSelection();
    const int want = (int)rows.size();

    // Rows are only ever added or taken off the end here: a removal in the
    // middle comes out as the rows below it changing text, which is what a
    // list read a row at a time would say anyway.
    while ((int)list->GetCount() > want) list->Delete(list->GetCount() - 1);
    for (int i = 0; i < want; ++i)
    {
        if (i < (int)list->GetCount())
        {
            if (list->GetString(i) != rows[(size_t)i]) list->SetString(i, rows[(size_t)i]);
        }
        else
            list->Append(rows[(size_t)i]);
    }
    if (want > 0) SelectListRow(list, keep < 0 ? 0 : keep);
}

const wxIcon& AppIcon()
{
    static wxIcon icon;
    static bool tried = false;
    if (!tried)
    {
        tried = true;
        const wxString path = W(ExeDir()) + "/fastroute.png";
        if (wxFileName::FileExists(path))
        {
            wxBitmap bmp(path, wxBITMAP_TYPE_PNG);
            if (bmp.IsOk()) icon.CopyFromBitmap(bmp);
        }
    }
    return icon;
}

void PresentWindow(wxWindow* w, unsigned long xTime)
{
    if (!w) return;
    auto* tlw = wxDynamicCast(wxGetTopLevelParent(w), wxTopLevelWindow);
    if (!tlw) return;
    if (!tlw->IsShown()) tlw->Show();
    if (tlw->IsIconized()) tlw->Iconize(false);
    tlw->Raise();

    GtkWidget* gw = tlw->GetHandle();
    if (gw && GTK_IS_WINDOW(gw))
    {
        guint32 when = (guint32)xTime;
#ifdef GDK_WINDOWING_X11
        GdkWindow* gdkw = gtk_widget_get_window(gw);
        if (!when && gdkw && GDK_IS_X11_WINDOW(gdkw))
            when = gdk_x11_get_server_time(gdkw);
#endif
        if (when) gtk_window_present_with_time(GTK_WINDOW(gw), when);
        else      gtk_window_present(GTK_WINDOW(gw));
    }
}

void FocusAfterShow(wxWindow* w)
{
    if (!w) return;
    w->SetFocus();
    // Queued on the control itself, so it is dropped if the control goes
    // before the loop gets to it.
    w->CallAfter([w] { w->SetFocus(); });
}

bool IsContextMenuKey(const wxKeyEvent& e)
{
    const int k = e.GetKeyCode();
    if (k == WXK_MENU || k == WXK_WINDOWS_MENU) return e.GetModifiers() == wxMOD_NONE;
    return k == WXK_F10 && e.GetModifiers() == wxMOD_SHIFT;
}

void PopupAt(wxWindow* ctl, wxMenu& menu, bool fromKeyboard)
{
    if (!fromKeyboard)
    {
        ctl->PopupMenu(&menu);
        return;
    }
    // There is no row rectangle to be had from a GTK list box, so the menu
    // goes at the top left of the control. Where it is drawn matters little:
    // it takes the keyboard either way.
    ctl->PopupMenu(&menu, wxPoint(8, 8));
}

bool PickFolder(wxWindow* owner, std::wstring& path, const wxString& title)
{
    wxDirDialog dlg(owner, title, W(path), wxDD_DEFAULT_STYLE | wxDD_DIR_MUST_EXIST);
    if (dlg.ShowModal() != wxID_OK) return false;
    path = WStr(dlg.GetPath());
    return true;
}

bool IsTextField(wxWindow* w)
{
    if (!w) return false;
    if (wxDynamicCast(w, wxTextCtrl)) return true;
    if (auto* c = wxDynamicCast(w, wxComboBox)) return c != nullptr;
    // A spin control carries an entry of its own.
    if (w->GetClassInfo() && w->GetClassInfo()->IsKindOf(wxCLASSINFO(wxSpinCtrl))) return true;
    return false;
}
