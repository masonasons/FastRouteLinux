#include "ui/blockdlg.h"

#include <wx/dirdlg.h>

// ---------------------------------------------------------------------------
// The recorder, and the buffer, which saves the same way.
// ---------------------------------------------------------------------------

static const wchar_t* const kTokenHelp =
    L"Use {session}, {block}, {index}, {date}, {time}, {datetime} and {n}. "
    L"{index} is the block's place in the pipeline, and a / in the template "
    L"makes a folder. Leave the folder blank for FastRoute in your Music folder.";

// ---------------------------------------------------------------------------
// File fields
// ---------------------------------------------------------------------------

static bool PickFolder(wxWindow* owner, std::wstring& path, const wxString& title)
{
    // Starting from where the field points, when that is somewhere real; the
    // dialog otherwise opens at the home folder, which is a fine place to
    // start looking from.
    wxString start;
    if (!path.empty())
    {
        const std::wstring resolved = ResolveRecordFolder(path);
        if (DirectoryExists(resolved)) start = WX(resolved);
    }
    wxDirDialog dlg(owner, title, start, wxDD_DEFAULT_STYLE);
    if (dlg.ShowModal() != wxID_OK) return false;
    path = WS(dlg.GetPath());
    return true;
}

void FileFields::Build(Form& f, const Block& b, const wxString& folderLabel,
                       const wxString& templateLabel, const wxString& browseTitle)
{
    wxWindow* dlg = f.Parent();

    f.Row();
    folder = f.Text(folderLabel, WX(b.folder));
    browse = f.Button("Br&owse...");
    f.EndRow();

    tmpl = f.Text(templateLabel,
                  b.nameTemplate.empty() ? wxString("{session} {date} {time}")
                                         : WX(b.nameTemplate));
    tokens = f.Note(WX(kTokenHelp));

    f.Row();
    format = f.Choice("&Format:", 22);
    kbps = f.Choice("&Bitrate:", 22);
    kbpsLabel = f.LastLabel();
    f.EndRow();

    f.Row();
    rate = f.Choice("Sam&ple rate:", 22);
    rateLabel = f.LastLabel();
    bits = f.Choice("Bit &depth:", 22);
    bitsLabel = f.LastLabel();
    f.EndRow();

    // Which formats this machine can actually encode. A format with no
    // encoder here is left out of the list entirely rather than offered and
    // then refused at run time, so the row is not the stored value.
    int fsel = 0;
    for (int i = 0; i < kRecFormatCount; ++i)
    {
        const RecFormat fmt = (RecFormat)i;
        if (!RecFormatAvailable(fmt)) continue;
        if (i == b.recFormat) fsel = (int)formatValues.size();
        formatValues.push_back(i);
        format->Append(WX(RecFormatName(fmt)));
    }
    if (!formatValues.empty()) format->SetSelection(fsel);

    FillRateAndDepth(b.recRateHz, b.recBits);
    FillBitrate(b.bitrateKbps);

    browse->Bind(wxEVT_BUTTON, [this, dlg, browseTitle](wxCommandEvent&) {
            // Deferred: see the note on CallAfter in common.h.
            wxTheApp->CallAfter([=] {
        std::wstring path = WS(folder->GetValue());
        if (PickFolder(dlg, path, browseTitle)) folder->SetValue(WX(path));
        folder->SetFocus();
    });
        });
    format->Bind(wxEVT_CHOICE, [this](wxCommandEvent& e) {
        e.Skip();
        RefillRateAndDepth();
    });
    // Changing the rate can shorten what bitrates are left, for Ogg.
    rate->Bind(wxEVT_CHOICE, [this](wxCommandEvent& e) {
        e.Skip();
        FillBitrate(SelectedBitrate());
    });
}

int FileFields::SelectedFormat() const
{
    const int sel = format->GetSelection();
    if (sel < 0 || (size_t)sel >= formatValues.size()) return 0;
    return formatValues[(size_t)sel];
}

// Which rate and depth the two lists are on. Nothing is read from a list that
// the format has disabled: it still holds whatever the last format put there,
// and storing that would quietly change a setting nobody touched.
int FileFields::SelectedRate() const
{
    if (!rate->IsEnabled()) return 0;
    const int sel = rate->GetSelection();
    if (sel < 0 || (size_t)sel >= rateValues.size()) return 0;
    return rateValues[(size_t)sel];
}

int FileFields::SelectedBits() const
{
    if (!bits->IsEnabled()) return 0;
    const int sel = bits->GetSelection();
    if (sel < 0 || (size_t)sel >= bitsValues.size()) return 0;
    return bitsValues[(size_t)sel];
}

int FileFields::SelectedBitrate() const
{
    const int sel = kbps->GetSelection();
    if (sel < 0 || (size_t)sel >= kbpsValues.size()) return 192;
    return kbpsValues[(size_t)sel];
}

// The sample rate and bit depth, which depend on the format: the lossy
// formats have no bit depth at all, and Opus writes 48 kHz whatever it is
// handed. Refilled whenever the format changes, so what is in the list is
// always something the file can actually be written as rather than something
// that fails when you press run.
void FileFields::FillRateAndDepth(int wantRate, int wantBits)
{
    const RecFormat fmt = (RecFormat)SelectedFormat();

    rate->Clear();
    rateValues.clear();
    rate->Append("The session's own rate");
    rateValues.push_back(0);
    int rsel = 0;

    // Empty means the format takes anything, so the choice is ours to make.
    static const int kAnyRates[] = { 8000, 11025, 16000, 22050, 24000, 32000,
                                     44100, 48000, 88200, 96000, 176400, 192000 };
    std::vector<int> rates = RecFormatRates(fmt);
    if (rates.empty()) rates.assign(std::begin(kAnyRates), std::end(kAnyRates));
    for (int hz : rates)
    {
        if (hz == wantRate) rsel = (int)rateValues.size();
        rate->Append(wxString::Format("%d Hz", hz));
        rateValues.push_back(hz);
    }
    rate->SetSelection(rsel);
    // One rate on offer is not a choice, and a list that can only be set to
    // what it already says would be a control that does nothing.
    rate->Enable(rates.size() > 1);
    rateLabel->Enable(rates.size() > 1);

    bits->Clear();
    bitsValues.clear();
    const std::vector<int>& depths = RecFormatDepths(fmt);
    bits->Append("16 bit, the default");
    bitsValues.push_back(0);
    int bsel = 0;
    for (int d : depths)
    {
        if (d == 16) continue;      // already there, as the default
        if (d == wantBits) bsel = (int)bitsValues.size();
        bits->Append(d == 32 ? wxString("32 bit float") : wxString::Format("%d bit", d));
        bitsValues.push_back(d);
    }
    bits->SetSelection(bsel);
    bits->Enable(!depths.empty());
    bitsLabel->Enable(!depths.empty());
}

// The bitrates the chosen format can be written at, at the chosen rate.
// libvorbis refuses 192 kbps at 22050 Hz, so for Ogg this list shortens as
// the rate comes down - and a bitrate that cannot be written must not be
// something the dialog let you pick.
void FileFields::FillBitrate(int want)
{
    const RecFormat fmt = (RecFormat)SelectedFormat();
    const std::vector<int> list = RecFormatBitrates(fmt, SelectedRate());

    kbps->Clear();
    kbpsValues.clear();
    int sel = 0, bestDelta = -1;
    for (size_t i = 0; i < list.size(); ++i)
    {
        kbps->Append(wxString::Format("%d kbps", list[i]));
        kbpsValues.push_back(list[i]);
        // Nearest to what the block asked for, so narrowing the list moves
        // the selection as little as it can rather than back to the start.
        const int delta = list[i] > want ? list[i] - want : want - list[i];
        if (bestDelta < 0 || delta < bestDelta) { bestDelta = delta; sel = (int)i; }
    }
    if (!list.empty()) kbps->SetSelection(sel);

    const bool lossy = !list.empty();
    kbps->Enable(lossy);
    kbpsLabel->Enable(lossy);
}

// Rebuilt from what is selected now rather than from the block, so a rate
// still on offer after the format changed stays chosen and one that is not
// falls back to the session's rather than to something silently different.
void FileFields::RefillRateAndDepth()
{
    const int r = SelectedRate();
    const int d = SelectedBits();
    const int k = SelectedBitrate();
    FillRateAndDepth(r, d);
    FillBitrate(k);
}

void FileFields::Read(Block& b) const
{
    b.folder = Trim(WS(folder->GetValue()));
    b.nameTemplate = Trim(WS(tmpl->GetValue()));
    b.recFormat = SelectedFormat();
    // Left alone when the format has no bitrate, so switching a block to WAV
    // and back does not lose the bitrate it was set to.
    if (kbps->IsEnabled()) b.bitrateKbps = SelectedBitrate();
    b.recRateHz = SelectedRate();
    b.recBits = SelectedBits();
}

namespace {

// ---------------------------------------------------------------------------
// Recorder
// ---------------------------------------------------------------------------

class RecorderDialog : public BlockDialog
{
public:
    RecorderDialog(wxWindow* parent, Block& b) : BlockDialog(parent, "Recorder Block", b)
    {
        Form& f = m_form;
        m_file.Build(f, b, "Save &recordings to:", "File name &template:",
                     "Choose where recordings are saved");

        m_mode = f.Choice("Recording &mode:");
        m_mode->Append("The mix, in one file");
        m_mode->Append("Each input block, in a file of its own");
        m_mode->Append("Both: the mix, and each input block");
        m_mode->SetSelection(b.recMode >= RM_MIXED && b.recMode <= RM_BOTH ? b.recMode : RM_MIXED);
        m_modeNote = f.Note();

        m_gate = f.Check("&Skip silence, writing nothing while it is quiet", b.skipSilence);
        // The gate only ever cuts, so its range stops at -20 dB.
        m_level = f.Slider("&Level:", -80, -20,
                           std::min(std::max(b.silenceDb, -80), -20), SignedDbFormat(), 3);
        m_levelLabel = f.LastLabel();
        // One past the seconds range is "always": the gate opens once and
        // never shuts, so the threshold only decides when to start. The top
        // of the slider is not a duration, so it does not read as one.
        m_hold = f.Slider("&Keep going for:", 0, kHoldMaxSec + 1,
                          b.silenceHoldSec == kHoldAlways ? kHoldMaxSec + 1 : b.silenceHoldSec,
                          [](int v) {
                              return v > kHoldMaxSec ? wxString("always")
                                                     : wxString::Format("%d s", v);
                          }, 5);
        m_holdLabel = f.LastLabel();

        f.Row();
        m_split = f.Choice("Start ne&w file:", 26);
        m_split->Append("Never");
        m_split->Append("After a number of minutes");
        m_split->Append("After a number of megabytes");
        m_split->SetSelection(b.splitMode >= 0 && b.splitMode <= 2 ? b.splitMode : 0);
        m_splitValue = f.InlineText("&Every:",
                                    wxString::Format("%d", b.splitMode == 2 ? b.splitMb
                                                                            : b.splitMinutes), 6);
        m_splitLabel = f.LastLabel();
        m_splitUnits = new PlainText(this, wxString());
        f.Sizer()->GetItem(f.Sizer()->GetItemCount() - 1)->GetSizer()
            ->Add(m_splitUnits, 1, wxALIGN_CENTER_VERTICAL);
        f.EndRow();

        m_volume = f.Volume(b.volumePct);
        AddEnabled();
        Sync();

        m_file.format->Bind(wxEVT_CHOICE, [this](wxCommandEvent& e) { e.Skip(); Sync(); });
        m_mode->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { Sync(); });
        m_split->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { Sync(); });
        m_gate->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) { Sync(); });
    }

private:
    int Mode() const
    {
        const int m = m_mode->GetSelection();
        return (m >= RM_MIXED && m <= RM_BOTH) ? m : RM_MIXED;
    }

    void Sync()
    {
        // What the mode means, which is not obvious from three words in a
        // list. The part worth knowing is that a track is not a slice of the
        // mix: it is taken at the input block, so nothing below that block is
        // in it.
        const int mode = Mode();
        m_modeNote->SetText(
            mode == RM_MIXED
            ? "One file, of the audio reaching this block - every input above it, "
              "through every effect above it."
            : mode == RM_TRACKS
            ? "A file per input block above this one, named after the block, taken "
              "at that block's own volume and before any effect below it. No file "
              "of the mix. Skipping silence and splitting by size are not applied "
              "to tracks: they would cut each file in a different place, and "
              "tracks are worth having because they line up."
            : "The mix in one file, and a file per input block above this one as "
              "well. The tracks are taken at each block's own volume, before any "
              "effect below it, so they are not slices of the mixed file.");

        // The gate does not reach the tracks, so with no mixed file to apply
        // it to there is nothing for it to do.
        const bool anyMix = mode != RM_TRACKS;
        m_gate->Enable(anyMix);
        const bool gate = anyMix && m_gate->GetValue();
        m_level->Enable(gate);
        m_levelLabel->Enable(gate);
        m_hold->Enable(gate);
        m_holdLabel->Enable(gate);

        const int split = m_split->GetSelection();
        m_splitValue->Enable(split > 0);
        m_splitLabel->Enable(split > 0);
        m_splitUnits->SetLabel(split == 1 ? "minutes of recorded audio"
                             : split == 2 ? "megabytes on disk" : "");
    }

    bool Commit() override
    {
        int splitMode = m_split->GetSelection();
        if (splitMode < 0 || splitMode > 2) splitMode = 0;
        long v = 0;
        if (splitMode)
        {
            const long hi = (splitMode == 1) ? 1440 : 4000;
            if (!m_splitValue->GetValue().Trim().Trim(false).ToLong(&v) || v < 1 || v > hi)
                return Refuse(WX(FormatW(L"Type how many %s each file should hold, from %d to %d.",
                                         splitMode == 1 ? L"minutes" : L"megabytes", 1, (int)hi)),
                              m_splitValue);
        }

        m_file.Read(m_b);
        m_b.recMode = Mode();
        m_b.skipSilence = m_gate->GetValue();
        m_b.silenceDb = m_level->GetValue();
        const int hold = m_hold->GetValue();
        m_b.silenceHoldSec = (hold > kHoldMaxSec) ? kHoldAlways : hold;
        m_b.splitMode = splitMode;
        if (splitMode == 1) m_b.splitMinutes = (int)v;
        else if (splitMode == 2) m_b.splitMb = (int)v;
        m_b.volumePct = m_volume->GetValue();
        return true;
    }

    FileFields m_file;
    wxChoice* m_mode = nullptr;
    NoteText* m_modeNote = nullptr;
    wxCheckBox* m_gate = nullptr;
    SpeakingSlider* m_level = nullptr;
    SpeakingSlider* m_hold = nullptr;
    wxStaticText* m_levelLabel = nullptr;
    wxStaticText* m_holdLabel = nullptr;
    wxChoice* m_split = nullptr;
    wxTextCtrl* m_splitValue = nullptr;
    wxStaticText* m_splitLabel = nullptr;
    wxStaticText* m_splitUnits = nullptr;
    SpeakingSlider* m_volume = nullptr;
};

// ---------------------------------------------------------------------------
// Buffer
// ---------------------------------------------------------------------------

class BufferDialog : public BlockDialog
{
public:
    BufferDialog(wxWindow* parent, Block& b) : BlockDialog(parent, "Buffer Block", b)
    {
        Form& f = m_form;
        m_seconds = f.Slider("&How much audio to keep:", kBufSecondsMin, kBufSecondsMax,
                             b.bufSeconds, [](int s) { return WX(DurationText(s)); }, 30);
        m_step = f.Slider("How far one &rewind or fast forward moves:",
                          kBufStepMin, kBufStepMax, b.bufStepSec, SuffixFormat(" s"), 5);
        m_file.Build(f, b, "Save the buffer &to:", "File name t&emplate:",
                     "Choose where the buffer is saved");

        f.Row();
        wxButton* actions = f.Button("Action Hot&keys...");
        m_note = f.Note();
        f.EndRow();
        AddEnabled();
        SyncNote();

        actions->Bind(wxEVT_BUTTON, [this, actions](wxCommandEvent&) {
            // Deferred: see the note on CallAfter in common.h.
            wxTheApp->CallAfter([=] {
            // The keys are not a parameter of the running block, so they are
            // written straight into it rather than waiting for OK; the
            // session window saves them along with everything else.
            if (EditBlockActions(this, m_b)) SyncNote();
            actions->SetFocus();
        });
        });
    }

private:
    void SyncNote()
    {
        int bound = 0;
        for (int a = 0; a < BA_COUNT; ++a) if (m_b.actionKey[a].Set()) ++bound;
        m_note->SetText(bound
            ? wxString::Format("%d of 4 actions have a key.", bound)
            : wxString("No action has a key yet, so there is no way to rewind this "
                       "block while it is running."));
    }

    bool Commit() override
    {
        m_b.bufSeconds = m_seconds->GetValue();
        m_b.bufStepSec = m_step->GetValue();
        m_file.Read(m_b);
        return true;
    }

    SpeakingSlider* m_seconds = nullptr;
    SpeakingSlider* m_step = nullptr;
    FileFields m_file;
    NoteText* m_note = nullptr;
};

}   // namespace

bool EditRecorderBlock(wxWindow* parent, Block& b)
{
    RecorderDialog dlg(parent, b);
    return dlg.Run();
}

bool EditBufferBlock(wxWindow* parent, Block& b)
{
    BufferDialog dlg(parent, b);
    return dlg.Run();
}
