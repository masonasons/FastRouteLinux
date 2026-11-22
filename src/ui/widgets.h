#pragma once
// ---------------------------------------------------------------------------
// Shared control helpers for FastRoute's dialogs
//
// The Windows build laid its dialogs out in a resource script and read them
// with GetDlgItem; this is what takes that place. Three things in here matter
// more than the rest, and all three are about what a screen reader hears:
//
//  * A control is named by the label in front of it. Windows does that by
//    itself from the order of the controls; GTK does it from a label's
//    mnemonic widget, which wxWidgets points at a control's outer widget - a
//    box round a slider, a scrolled window round a list - rather than at the
//    part that takes the focus. LinkLabel names the part that takes the focus,
//    directly, so the name does not depend on what wxWidgets does later.
//
//  * A slider says what it is set to, "250 Hz" or "hard left", rather than a
//    bare position. SpeakingSlider does that through the slider's own
//    accessible value text, which is what Orca and Linda read when the value
//    changes, and writes the same words into the readout beside it.
//
//  * Up and Page Up raise a slider and Down and Page Down lower it, whatever
//    the toolkit's own opinion of a horizontal slider is.
//
// Form lays controls out top to bottom in the order they are created, which is
// also the tab order and the order a reader meets them in - so a dialog reads
// the way the Windows one's resource script did.
//
// Everything here is UI thread only.
// ---------------------------------------------------------------------------
#include <wx/wx.h>
#include <wx/checklst.h>

#include <functional>
#include <string>

// ---- strings ----------------------------------------------------------------
// The model keeps std::wstring; wxString converts both ways without loss.
inline wxString WX(const std::wstring& s) { return wxString(s); }
inline std::wstring WS(const wxString& s) { return s.ToStdWstring(); }

// "&Volume:" -> "Volume:". "&&" stays a literal ampersand.
wxString StripMnemonic(const wxString& label);

// ---- labels -----------------------------------------------------------------

// Makes `label` the name a screen reader gives `control`: an accessible
// labelled-by relation on the widget that takes the focus (and on the combo
// box itself for a wxChoice, which is what Linda and Orca present), the
// label's mnemonic, and for the controls whose accessible name is otherwise
// empty - sliders, text fields, lists - that name set outright. Also sets the
// control's wx name. Call it once the control exists; the order in which the
// two were created is still what decides the tab order.
void LinkLabel(wxStaticText* label, wxWindow* control);

// Names a control that has no visible label of its own.
void NameControl(wxWindow* control, const wxString& name);

// Static text that is never a label: a slider's readout, a note under a group
// of controls. wxWidgets otherwise makes every static text the mnemonic label
// of whatever focusable control follows it, and GTK then reports the control
// as labelled by it - a combo box after a readout would be read as "100%".
class PlainText : public wxStaticText
{
public:
    PlainText(wxWindow* parent, const wxString& text, long style = 0);
protected:
    bool GTKWidgetNeedsMnemonic() const override { return false; }
};

// A note: plain text wrapped to a width, which can be rewritten as the dialog
// changes ("Nothing ticked...", "2 of 4 actions have a key"). SetText wraps
// the new words and grows the dialog if they no longer fit.
class NoteText : public PlainText
{
public:
    NoteText(wxWindow* parent, const wxString& text, int wrapPx);
    void SetText(const wxString& text);
private:
    int m_wrapPx;
};

// ---- sliders ----------------------------------------------------------------

// A slider whose value is spoken as words. The formatter turns a position into
// what it means - "-6 dB", "hard left", "250 Hz", "always" - and that string
// is both the accessible value text a screen reader reads when the slider
// moves and the text of the readout beside it, set together so the two can
// never disagree. (The Windows build did the same with an MSAA annotation in
// SetSliderReadout.)
//
// Keys: Up, Right and Page Up raise the value; Down, Left and Page Down lower
// it; Home and End go to the minimum and the maximum.
//
// wxEVT_SLIDER fires on every change made from the keyboard or the mouse,
// after the readout has been rewritten, so a handler that reads ValueText()
// gets the new words. SetValue does not fire it, as with any wx control.
class SpeakingSlider : public wxSlider
{
public:
    using Formatter = std::function<wxString(int value)>;

    // `page` is how far Page Up and Page Down move; 0 picks a tenth of the
    // range. The formatter may be empty, which reads the plain number.
    SpeakingSlider(wxWindow* parent, int lo, int hi, int value,
                   Formatter fmt = Formatter(), int page = 0);
    ~SpeakingSlider() override;

    // The text beside the slider that shows the same words. Optional; the
    // Form helpers make one.
    void SetReadout(wxStaticText* readout);
    wxStaticText* Readout() const { return m_readout; }

    void SetFormatter(Formatter fmt);
    // The words for the current value.
    wxString ValueText() const;
    // Rewrites the readout. Needed only when what the formatter says has
    // changed without the value moving - the compressor's worked out makeup
    // gain follows the threshold slider, not its own.
    void UpdateReadout();

    // Clamps, moves the thumb and rewrites the readout. No event.
    void SetValue(int value) override;
    void SetRange(int lo, int hi) override;

    // The readout goes with the slider: greyed with it, hidden with it.
    bool Enable(bool enable = true) override;
    bool Show(bool show = true) override;

    // Moves the value as a key would: clamped, then wxEVT_SLIDER if it moved.
    void StepBy(int by);
    // A key the slider should act on, as a wx key code. False for any other.
    bool HandleKey(int wxKeyCode);

private:
    void OnChanged(wxCommandEvent& e);

    Formatter m_fmt;
    wxStaticText* m_readout = nullptr;
    void* m_scale = nullptr;       // the GtkScale inside wxWidgets' box
};

// "%d" followed by a suffix: "250 ms", "4:1", "75%".
SpeakingSlider::Formatter SuffixFormat(const wxString& suffix);
// "+3 dB", "0 dB", "-6 dB". The sign is spelled out because 0 sits in the
// middle of these sliders, and "3 dB" either side of it is two settings.
SpeakingSlider::Formatter SignedDbFormat();

// The volume every input and output block has, 0 to 150%. The Windows build's
// SetupVolumeSlider / ReadVolumeSlider pair is the constructor and GetValue.
SpeakingSlider* MakeVolumeSlider(wxWindow* parent, int value);
// A dB slider from -limit to +limit, three dB to the page, value clamped.
SpeakingSlider* MakeDbSlider(wxWindow* parent, int limit, int value);

// ---- lists ------------------------------------------------------------------

// Enter and Delete on a list do what the dialog's buttons do: Enter is
// "change this one" and Delete "clear this one". Either may be empty. Enter
// is taken before the dialog can turn it into its default button. (Without
// this, a wxListBox on GTK answers Enter with wxEVT_LISTBOX_DCLICK and then
// presses the default button as well.)
void ListKeys(wxWindow* list, std::function<void()> onEnter,
              std::function<void()> onDelete);

// Selects a row the way the keyboard would: the selection and the cursor
// together. wxListBox::SetSelection moves only the selection, and GTK's list
// keeps its cursor - where the arrow keys move from, and the row a reader is
// told about when the list takes the focus - wherever it was, which after a
// refill is often the last row. No wxEVT_LISTBOX is sent.
void SelectRow(wxListBox* list, int row);

// ---- layout -----------------------------------------------------------------

// Builds a dialog's body top to bottom. Every helper creates its label (when
// it has one) and then its control, links the two, and returns the control.
// A dialog keeps the controls it needs to read back; the labels it can forget.
//
// Row() starts a horizontal run: until EndRow(), each labelled control goes
// into a column of its own beside the last, as the Windows dialogs put Format
// beside Bitrate. Tab order is still creation order, left to right.
class Form
{
public:
    Form(wxWindow* parent, wxBoxSizer* sizer);

    wxWindow*   Parent() const { return m_parent; }
    wxBoxSizer* Sizer()  const { return m_sizer; }

    // A label on its own, linked to nothing yet: for a control built by hand,
    // pass both to LinkLabel.
    wxStaticText* Label(const wxString& text);
    // Wrapping text that names nothing: a note, a summary.
    NoteText* Note(const wxString& text = wxString());

    wxTextCtrl* Text(const wxString& label, const wxString& value,
                     long style = 0, int widthChars = 0);
    // A short field on the same line as its label: "Every: [30]".
    wxTextCtrl* InlineText(const wxString& label, const wxString& value,
                           int widthChars);
    wxChoice* Choice(const wxString& label, int widthChars = 0);
    wxListBox* List(const wxString& label, int rows = 6);
    wxCheckListBox* CheckList(const wxString& label, int rows = 6);
    wxCheckBox* Check(const wxString& label, bool value);
    // `first` starts a new group.
    wxRadioButton* Radio(const wxString& label, bool value, bool first);
    wxButton* Button(const wxString& label, wxWindowID id = wxID_ANY);

    // A labelled slider with its readout to the right.
    SpeakingSlider* Slider(const wxString& label, int lo, int hi, int value,
                           SpeakingSlider::Formatter fmt, int page = 0);
    // "&Volume:", 0 to 150%.
    SpeakingSlider* Volume(int value);

    void Row();
    void EndRow();
    // Adds a control built elsewhere, with its own label if it has one.
    void Add(wxWindow* control, wxStaticText* label = nullptr, int proportion = 0);
    void Space(int px = 6);

    // The label the last labelled helper made, for a dialog that greys a
    // label along with its control.
    wxStaticText* LastLabel() const { return m_lastLabel; }

    // How wide a note wraps, in pixels.
    int WrapWidth() const { return m_wrap; }
    void SetWrapWidth(int px) { m_wrap = px; }

private:
    wxSizer* Target();
    void Place(wxStaticText* label, wxWindow* control, int proportion,
               int flags = wxEXPAND);

    wxWindow*   m_parent;
    wxBoxSizer* m_sizer;
    wxBoxSizer* m_row = nullptr;
    wxStaticText* m_lastLabel = nullptr;
    int         m_wrap;
};

// Apply, OK and Cancel along the bottom of a dialog, in that order (which is
// the tab order, as on Windows). OK is the default button and Cancel is the
// escape one. `apply` false leaves Apply out. Returns the row's sizer, already
// added to `body`.
wxSizer* AddDialogButtons(wxDialog* dlg, wxBoxSizer* body, bool apply);

// Sets the dialog's size from its sizer and centres it on its parent.
void FinishLayout(wxDialog* dlg, wxBoxSizer* body);
