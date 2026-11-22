#pragma once
// ---------------------------------------------------------------------------
// What the block parameter dialogs share
//
// Private to src/ui/blockdlg_*.cpp and plugindlg.cpp. The entry points the
// rest of the program calls - EditBlockParams, EditPluginBlock,
// EditBlockActions, PromptForName, FinishBlockEdit - are declared in app.h.
// ---------------------------------------------------------------------------
#include "app.h"
#include "ui/widgets.h"

#include <wx/wx.h>

#include <vector>

// ---------------------------------------------------------------------------
// OK, Apply and Cancel on a block's parameters
//
// Every parameter dialog collects its fields in one place, Commit, and Apply
// runs that same Commit. What differs is only what happens at the end of it:
// OK closes, Apply pushes the block into the running session and stays where
// it is. There is deliberately no second copy of the reading that could drift
// out of step with the first.
//
// Applied changes stick. Cancel afterwards undoes what was done since the last
// Apply, not the Apply itself. That is what these three buttons mean in every
// other dialog that has them, and it is the only reading under which Apply is
// worth having: the point of it is to hear a change against live audio and
// keep the ones that were right. It falls out of the order things happen in:
// Commit writes into the block, and the controls hold everything since.
//
// And it beeps. The change is meant to be heard, but a setting that was
// already where you wanted it makes no audible difference, and a button that
// might have done nothing is indistinguishable from one that is broken.
// ---------------------------------------------------------------------------
class BlockDialog : public wxDialog
{
public:
    BlockDialog(wxWindow* parent, const wxString& title, Block& b);

    // Adds the buttons, sizes the dialog, puts the focus on the first control
    // and runs it modally. True for OK.
    bool Run(bool withApply = true);

protected:
    // Reads every control into the block. False when something is wrong,
    // having already said what (Refuse does both halves of that).
    virtual bool Commit() = 0;

    // Says what is wrong over this dialog, and puts the focus where it can be
    // put right. Always returns false, so a Commit can `return Refuse(...)`.
    bool Refuse(const wxString& msg, wxWindow* focus);

    // "Block e&nabled", read back into the block after every Commit.
    wxCheckBox* AddEnabled();

    Block& m_b;
    wxBoxSizer* m_body;
    Form m_form;
    wxCheckBox* m_enabled = nullptr;
    // Where the focus goes when the dialog opens, if not the first control
    // that will take it.
    wxWindow* m_first = nullptr;

private:
    void OnCommit(wxCommandEvent& e);
};

// ---------------------------------------------------------------------------
// Device pickers
//
// "System default" first, then every PipeWire device of the kind asked for,
// by its description. The default is stored as an empty id, so a block on the
// default follows it when it changes rather than staying on whichever device
// it happened to be the day the block was made.
// ---------------------------------------------------------------------------
struct DevicePicker
{
    wxChoice* choice = nullptr;
    bool render = false;
    std::vector<AudioEndpoint> endpoints;

    void Fill(const std::wstring& keepId);
    // Writes deviceId and deviceName.
    void Read(Block& b) const;
};

// ---------------------------------------------------------------------------
// The folder, template, format, bitrate, rate and depth fields. The recorder
// and the buffer ask exactly the same question about where a file goes and
// what it is, so they ask it with the same controls and the same code.
// ---------------------------------------------------------------------------
struct FileFields
{
    wxTextCtrl* folder = nullptr;
    wxButton*   browse = nullptr;
    wxTextCtrl* tmpl = nullptr;
    NoteText*   tokens = nullptr;
    wxChoice*   format = nullptr;
    wxChoice*   kbps = nullptr;
    wxChoice*   rate = nullptr;
    wxChoice*   bits = nullptr;
    wxStaticText* kbpsLabel = nullptr;
    wxStaticText* rateLabel = nullptr;
    wxStaticText* bitsLabel = nullptr;

    std::vector<int> formatValues;      // one per format row
    std::vector<int> kbpsValues, rateValues, bitsValues;

    // Builds the controls, in the Windows dialog's order, and fills them from
    // the block. `folderLabel` and `templateLabel` differ between the two
    // blocks only in their wording and their keys.
    void Build(Form& f, const Block& b, const wxString& folderLabel,
               const wxString& templateLabel, const wxString& browseTitle);
    void Read(Block& b) const;

    int SelectedFormat() const;
    int SelectedRate() const;
    int SelectedBits() const;
    int SelectedBitrate() const;
    void FillRateAndDepth(int wantRate, int wantBits);
    void FillBitrate(int want);
    // After the format changes: rate and depth from what is selected now,
    // and the bitrate after them, because the rate can shorten its list.
    void RefillRateAndDepth();
};

// ---------------------------------------------------------------------------
// The individual dialogs, one per block type or family. Each returns true for
// OK, as EditBlockParams does.
// ---------------------------------------------------------------------------
bool EditAppBlock(wxWindow* parent, Block& b);
bool EditDeviceBlock(wxWindow* parent, Block& b);
bool EditStreamBlock(wxWindow* parent, Block& b);
bool EditSystemBlock(wxWindow* parent, Block& b);
bool EditVirtualDeviceBlock(wxWindow* parent, Block& b);

bool EditGainBlock(wxWindow* parent, Block& b);
bool EditDenoiseBlock(wxWindow* parent, Block& b);
bool EditToneBlock(wxWindow* parent, Block& b);
bool EditEq10Block(wxWindow* parent, Block& b);
bool EditChannelsBlock(wxWindow* parent, Block& b);
bool EditParaBlock(wxWindow* parent, Block& b);
bool EditGateBlock(wxWindow* parent, Block& b);
bool EditCompBlock(wxWindow* parent, Block& b);
bool EditLimitBlock(wxWindow* parent, Block& b);
bool EditNormBlock(wxWindow* parent, Block& b);
bool EditClipMonBlock(wxWindow* parent, Block& b);
bool EditPitchBlock(wxWindow* parent, Block& b);

bool EditRecorderBlock(wxWindow* parent, Block& b);
bool EditBufferBlock(wxWindow* parent, Block& b);

bool EditNetRecvBlock(wxWindow* parent, Block& b);
bool EditNetSendBlock(wxWindow* parent, Block& b);

// The parametric EQ edits its block in place, so a Cancel has to put the block
// back as it was - as far back as the last Apply, and no further. These say
// which block, and where its copy is, for as long as that dialog is up;
// FinishBlockEdit moves the copy forward on every Apply.
void SetLiveEdit(Block* live, Block* saved);
