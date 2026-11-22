#include "ui/blockdlg.h"

#include <cmath>

// ---------------------------------------------------------------------------
// The effect blocks: gain, the two denoisers, bass and treble, the two
// equalisers, the channel mixer, the gate, compressor and limiter, the
// normaliser, the clipping monitor and the pitch shifter.
// ---------------------------------------------------------------------------

namespace {

wxString Fmt(const std::wstring& s) { return WX(s); }

// ---------------------------------------------------------------------------
// Gain
// ---------------------------------------------------------------------------

class GainDialog : public BlockDialog
{
public:
    GainDialog(wxWindow* parent, Block& b) : BlockDialog(parent, "Gain Effect Block", b)
    {
        m_volume = m_form.Slider("&Gain applied to everything above this block:",
                                 0, 150, b.volumePct, SuffixFormat("%"), 10);
        AddEnabled();
    }
private:
    bool Commit() override { m_b.volumePct = m_volume->GetValue(); return true; }
    SpeakingSlider* m_volume = nullptr;
};

// ---------------------------------------------------------------------------
// Denoise
// ---------------------------------------------------------------------------

class DenoiseDialog : public BlockDialog
{
public:
    DenoiseDialog(wxWindow* parent, Block& b)
        : BlockDialog(parent, b.typeId == BT_FX_SPEEX ? "Speex Denoise Block"
                                                      : "RNNoise Denoise Block", b),
          m_speex(b.typeId == BT_FX_SPEEX)
    {
        // RNNoise has no strength control of its own: the model decides how
        // much to remove, so only the mix is meaningful there. The control is
        // not made at all rather than hidden, so nothing in the tab order is
        // a control that does nothing.
        if (m_speex)
            m_suppress = m_form.Slider("Noise &suppression:", 3, 45, b.suppressDb,
                                       SuffixFormat(" dB"), 6);
        m_mix = m_form.Slider("&Mix, dry to fully denoised:", 0, 100, b.mixPct,
                              SuffixFormat("%"), 10);
        AddEnabled();
    }
private:
    bool Commit() override
    {
        if (m_suppress) m_b.suppressDb = m_suppress->GetValue();
        m_b.mixPct = m_mix->GetValue();
        return true;
    }
    bool m_speex;
    SpeakingSlider* m_suppress = nullptr;
    SpeakingSlider* m_mix = nullptr;
};

// ---------------------------------------------------------------------------
// Bass and treble
// ---------------------------------------------------------------------------

class ToneDialog : public BlockDialog
{
public:
    ToneDialog(wxWindow* parent, Block& b) : BlockDialog(parent, "Bass and Treble Block", b)
    {
        m_bass = m_form.Slider("&Bass, low shelf at 100 Hz:", -15, 15, b.bassDb,
                               SignedDbFormat(), 3);
        m_treble = m_form.Slider("&Treble, high shelf at 4 kHz:", -15, 15, b.trebleDb,
                                 SignedDbFormat(), 3);
        AddEnabled();
    }
private:
    bool Commit() override
    {
        m_b.bassDb = m_bass->GetValue();
        m_b.trebleDb = m_treble->GetValue();
        return true;
    }
    SpeakingSlider* m_bass = nullptr;
    SpeakingSlider* m_treble = nullptr;
};

// ---------------------------------------------------------------------------
// Ten band graphic EQ
//
// Two columns of five, as on Windows, but the tab order runs down the bands
// from 31 Hz to 16 kHz, because that is the order they mean something in.
// ---------------------------------------------------------------------------

class Eq10Dialog : public BlockDialog
{
public:
    Eq10Dialog(wxWindow* parent, Block& b) : BlockDialog(parent, "10 Band EQ Block", b)
    {
        m_form.Note("Gain for each band, from -12 to +12 dB:");
        auto* cols = new wxBoxSizer(wxHORIZONTAL);
        auto* left = new wxBoxSizer(wxVERTICAL);
        auto* right = new wxBoxSizer(wxVERTICAL);
        cols->Add(left, 1, wxRIGHT, FromDIP(16));
        cols->Add(right, 1);
        m_body->Add(cols, 0, wxEXPAND);
        Form fl(this, left), fr(this, right);
        for (int i = 0; i < kEqBands; ++i)
        {
            Form& f = i < kEqBands / 2 ? fl : fr;
            const int v = std::min(std::max(b.eqDb[i], -12), 12);
            m_band[i] = f.Slider(Fmt(EqBandLabel(i)) + ":", -12, 12, v,
                                 SignedDbFormat(), 3);
        }
        wxButton* reset = m_form.Button("Reset to &Flat");
        AddEnabled();

        reset->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            for (int i = 0; i < kEqBands; ++i) m_band[i]->SetValue(0);
            m_band[0]->SetFocus();
        });
    }
private:
    bool Commit() override
    {
        for (int i = 0; i < kEqBands; ++i) m_b.eqDb[i] = m_band[i]->GetValue();
        return true;
    }
    SpeakingSlider* m_band[kEqBands] = {};
};

// ---------------------------------------------------------------------------
// Channel mixer
// ---------------------------------------------------------------------------

class ChannelsDialog : public BlockDialog
{
public:
    ChannelsDialog(wxWindow* parent, Block& b) : BlockDialog(parent, "Channel Mixer Block", b)
    {
        Form& f = m_form;
        // Pan says where the channel is - "hard left", "centre" - because a
        // position is a place, not a number. PanText is the model's spelling,
        // so the slider and the block's one-line summary say the same words.
        auto pan = [](int v) { return WX(PanText(v)); };
        static const char* const kVol[kMixChannels] = {
            "Left channel &volume:", "Right channel vol&ume:" };
        static const char* const kPan[kMixChannels] = {
            "Left channel &pan:", "Ri&ght channel pan:" };
        for (int c = 0; c < kMixChannels; ++c)
        {
            m_vol[c] = f.Slider(kVol[c], kChanGainMin, kChanGainMax, b.chanGainDb[c],
                                SuffixFormat(" dB"), 6);
            m_pan[c] = f.Slider(kPan[c], kChanPanMin, kChanPanMax, b.chanPan[c], pan, 10);
        }
        f.Note("The defaults - each channel hard over on its own side - change nothing.");
        wxButton* reset = f.Button("Rese&t channels");
        m_width = f.Slider("Stereo &width:", 0, 200, b.widthPct, SuffixFormat("%"), 10);
        f.Note("0% is mono, 100% leaves the channels as they are, and 200% doubles "
               "the difference between them.");
        m_swap = f.Check("&Reverse the left and right channels", b.swapChannels);
        m_centre = f.Check("&Cancel the centre, which removes most lead vocals",
                           b.centreCancel);
        f.Note("What centre cancel leaves behind is out of phase between the two "
               "channels, so it disappears if the audio is later summed to mono.");
        AddEnabled();

        reset->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            // Back to the identity, which is the setting somebody who has got
            // lost in four sliders is trying to find their way back to.
            const Block def;
            for (int c = 0; c < kMixChannels; ++c)
            {
                m_vol[c]->SetValue(def.chanGainDb[c]);
                m_pan[c]->SetValue(def.chanPan[c]);
            }
            m_vol[0]->SetFocus();
        });
    }
private:
    bool Commit() override
    {
        for (int c = 0; c < kMixChannels; ++c)
        {
            m_b.chanGainDb[c] = m_vol[c]->GetValue();
            m_b.chanPan[c] = m_pan[c]->GetValue();
        }
        m_b.widthPct = m_width->GetValue();
        m_b.swapChannels = m_swap->GetValue();
        m_b.centreCancel = m_centre->GetValue();
        return true;
    }
    SpeakingSlider* m_vol[kMixChannels] = {};
    SpeakingSlider* m_pan[kMixChannels] = {};
    SpeakingSlider* m_width = nullptr;
    wxCheckBox* m_swap = nullptr;
    wxCheckBox* m_centre = nullptr;
};

// ---------------------------------------------------------------------------
// Four band parametric EQ
//
// One band at a time rather than sixteen controls at once. Each row of the
// list is a whole band written out - "Band 2: Peaking at 500 Hz, +3 dB, Q 1.0"
// - so a reader gets the setting from the row instead of having to visit four
// controls to find out what it says, and the four controls below edit whatever
// is selected.
//
// The bands are written into the block as they are edited, which is why this
// is the one dialog EditBlockParams keeps a copy for.
// ---------------------------------------------------------------------------

const int kPeqFreqSteps = 1000;

// A frequency slider has to be logarithmic. Half of what anyone listens to
// lives below 1 kHz, and a linear 20 Hz to 20 kHz slider puts all of it in the
// first twentieth of the travel.
int PeqHzToPos(int hz)
{
    if (hz <= kParaHzMin) return 0;
    if (hz >= kParaHzMax) return kPeqFreqSteps;
    const double span = std::log((double)kParaHzMax / (double)kParaHzMin);
    return (int)(kPeqFreqSteps * std::log((double)hz / (double)kParaHzMin) / span + 0.5);
}

int PeqPosToHz(int pos)
{
    if (pos <= 0) return kParaHzMin;
    if (pos >= kPeqFreqSteps) return kParaHzMax;
    const double span = std::log((double)kParaHzMax / (double)kParaHzMin);
    double hz = kParaHzMin * std::exp(span * (double)pos / (double)kPeqFreqSteps);
    // Rounded to something worth reading out. 4970 Hz is not a setting anyone
    // means, and a readout that says it is noise rather than precision.
    int step = 1;
    if (hz >= 10000) step = 100;
    else if (hz >= 1000) step = 50;
    else if (hz >= 100) step = 5;
    int v = (int)((hz / step) + 0.5) * step;
    if (v < kParaHzMin) v = kParaHzMin;
    if (v > kParaHzMax) v = kParaHzMax;
    return v;
}

class ParaDialog : public BlockDialog
{
public:
    ParaDialog(wxWindow* parent, Block& b) : BlockDialog(parent, "4 Band Parametric EQ Block", b)
    {
        Form& f = m_form;
        m_list = f.List("&Bands:", kParaBands);
        m_type = f.Choice("&Shape:", 24);
        m_typeLabel = f.LastLabel();
        for (int t = 0; t < PT_COUNT; ++t) m_type->Append(WX(ParaTypeName(t)));

        m_freq = f.Slider("&Frequency:", 0, kPeqFreqSteps, PeqHzToPos(b.paraHz[0]),
                          [](int pos) { return WX(ParaHzText(PeqPosToHz(pos))); },
                          kPeqFreqSteps / 20);
        m_freqLabel = f.LastLabel();
        m_gain = f.Slider("&Gain:", kParaGainMin, kParaGainMax, b.paraGainDb[0],
                          SignedDbFormat(), 3);
        m_gainLabel = f.LastLabel();
        m_q = f.Slider("&Q, how narrow the band is:", kParaQMin, kParaQMax, b.paraQ[0],
                       [](int v) { return wxString::Format("%.1f", (double)v / 10.0); }, 5);
        m_qLabel = f.LastLabel();

        f.Row();
        wxButton* reset = f.Button("&Reset all bands");
        AddEnabled();
        f.EndRow();

        FillList(0);
        SyncControls();

        m_list->Bind(wxEVT_LISTBOX, [this](wxCommandEvent&) { SyncControls(); });
        m_type->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
            const int i = Band();
            const int sel = m_type->GetSelection();
            if (sel != wxNOT_FOUND) m_b.paraType[i] = sel;
            SyncControls();
            RefreshRow(i);
        });
        m_freq->Bind(wxEVT_SLIDER, [this](wxCommandEvent& e) {
            e.Skip();
            m_b.paraHz[Band()] = PeqPosToHz(m_freq->GetValue());
            RefreshRow(Band());
        });
        m_gain->Bind(wxEVT_SLIDER, [this](wxCommandEvent& e) {
            e.Skip();
            m_b.paraGainDb[Band()] = m_gain->GetValue();
            RefreshRow(Band());
        });
        m_q->Bind(wxEVT_SLIDER, [this](wxCommandEvent& e) {
            e.Skip();
            m_b.paraQ[Band()] = m_q->GetValue();
            RefreshRow(Band());
        });
        reset->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            const Block fresh;
            for (int i = 0; i < kParaBands; ++i)
            {
                m_b.paraType[i]   = fresh.paraType[i];
                m_b.paraHz[i]     = fresh.paraHz[i];
                m_b.paraGainDb[i] = fresh.paraGainDb[i];
                m_b.paraQ[i]      = fresh.paraQ[i];
            }
            FillList(0);
            SyncControls();
            m_list->SetFocus();
        });
    }

private:
    int Band() const
    {
        const int sel = m_list->GetSelection();
        return (sel == wxNOT_FOUND || sel >= kParaBands) ? 0 : sel;
    }

    void FillList(int select)
    {
        m_list->Clear();
        for (int i = 0; i < kParaBands; ++i) m_list->Append(WX(ParaBandText(m_b, i)));
        SelectRow(m_list, select);
    }

    // Rewrites one row in place, keeping the selection.
    void RefreshRow(int i)
    {
        const wxString t = WX(ParaBandText(m_b, i));
        if (m_list->GetString((unsigned)i) != t) m_list->SetString((unsigned)i, t);
    }

    // Shows the selected band in the four controls, and greys out what does
    // not apply: a pass filter has no gain, and an off band has nothing at all.
    void SyncControls()
    {
        const int i = Band();
        const int type = m_b.paraType[i];
        const bool on = (type != PT_OFF);
        const bool gain = ParaTypeUsesGain(type);

        m_type->SetSelection(type);
        m_freq->SetValue(PeqHzToPos(m_b.paraHz[i]));
        m_gain->SetValue(m_b.paraGainDb[i]);
        m_q->SetValue(m_b.paraQ[i]);

        m_freq->Enable(on);
        m_freqLabel->Enable(on);
        m_q->Enable(on);
        m_qLabel->Enable(on);
        m_gain->Enable(on && gain);
        m_gainLabel->Enable(on && gain);
    }

    bool Commit() override
    {
        // The bands were written as they were edited, so there is nothing to
        // collect here but the enabled flag, which the base class reads.
        return true;
    }

    wxListBox* m_list = nullptr;
    wxChoice* m_type = nullptr;
    wxStaticText* m_typeLabel = nullptr;
    SpeakingSlider* m_freq = nullptr;
    SpeakingSlider* m_gain = nullptr;
    SpeakingSlider* m_q = nullptr;
    wxStaticText* m_freqLabel = nullptr;
    wxStaticText* m_gainLabel = nullptr;
    wxStaticText* m_qLabel = nullptr;
};

// ---------------------------------------------------------------------------
// Noise gate
// ---------------------------------------------------------------------------

class GateDialog : public BlockDialog
{
public:
    GateDialog(wxWindow* parent, Block& b) : BlockDialog(parent, "Noise Gate Block", b)
    {
        Form& f = m_form;
        m_thresh = f.Slider("&Threshold, below which the gate shuts:",
                            kGateThreshMin, kGateThreshMax, b.gateThreshDb, SuffixFormat(" dB"), 3);
        m_range = f.Slider("&Cut applied while it is shut:",
                           kGateRangeMin, kGateRangeMax, b.gateRangeDb, SuffixFormat(" dB"), 3);
        m_attack = f.Slider("Attac&k, how fast it opens:",
                            kGateAttackMin, kGateAttackMax, b.gateAttackMs, SuffixFormat(" ms"), 5);
        m_hold = f.Slider("&Hold, how long it stays open after the sound stops:",
                          kGateHoldMin, kGateHoldMax, b.gateHoldMs, SuffixFormat(" ms"), 50);
        m_release = f.Slider("Re&lease, how fast it shuts afterwards:",
                             kGateReleaseMin, kGateReleaseMax, b.gateReleaseMs, SuffixFormat(" ms"), 50);
        m_look = f.Slider("L&ookahead, how early it starts opening:",
                          kGateLookaheadMin, kGateLookaheadMax, b.gateLookaheadMs, SuffixFormat(" ms"), 5);
        f.Note("The gate opens at the threshold but does not shut until the sound has "
               "fallen 3 dB below it, so a signal sitting on the line does not switch "
               "it on and off. A cut of 0 dB turns the gate off. The lookahead delays "
               "the audio by its own length, which is how the gate can be open before "
               "the sound arrives; set it at least as long as the attack, or the "
               "attack will still be running when the sound gets there.");
        AddEnabled();
    }
private:
    bool Commit() override
    {
        m_b.gateThreshDb = m_thresh->GetValue();
        m_b.gateRangeDb = m_range->GetValue();
        m_b.gateAttackMs = m_attack->GetValue();
        m_b.gateHoldMs = m_hold->GetValue();
        m_b.gateReleaseMs = m_release->GetValue();
        m_b.gateLookaheadMs = m_look->GetValue();
        return true;
    }
    SpeakingSlider *m_thresh = nullptr, *m_range = nullptr, *m_attack = nullptr,
                   *m_hold = nullptr, *m_release = nullptr, *m_look = nullptr;
};

// ---------------------------------------------------------------------------
// Compressor
// ---------------------------------------------------------------------------

class CompDialog : public BlockDialog
{
public:
    CompDialog(wxWindow* parent, Block& b) : BlockDialog(parent, "Compressor Block", b)
    {
        Form& f = m_form;
        m_thresh = f.Slider("&Threshold, the level reduction starts at:",
                            kCompThreshMin, kCompThreshMax, b.compThreshDb, SuffixFormat(" dB"), 3);
        m_ratio = f.Slider("&Ratio, how much of what is over it gets through:",
                           kCompRatioMin, kCompRatioMax, b.compRatio, SuffixFormat(":1"), 1);
        m_attack = f.Slider("Atta&ck, how fast it takes hold:",
                            kCompAttackMin, kCompAttackMax, b.compAttackMs, SuffixFormat(" ms"), 5);
        m_release = f.Slider("Re&lease, how fast it lets go again:",
                             kCompReleaseMin, kCompReleaseMax, b.compReleaseMs, SuffixFormat(" ms"), 50);
        m_auto = f.Check("A&utomatic makeup gain", b.compAutoMakeup);
        // The makeup readout says the figure either way. On automatic the
        // slider is unavailable rather than hidden, so moving past it still
        // says what the setting is instead of the control simply not being
        // there.
        m_makeup = f.Slider("&Makeup gain, added after the reduction:",
                            0, kCompMakeupMax, b.compMakeupDb,
                            [this](int v) {
                                if (m_auto && m_auto->GetValue())
                                    return WX(FormatW(L"%+.0f dB, worked out", AutoDb()));
                                return wxString::Format("%+d dB", v);
                            }, 3);
        m_makeupLabel = f.LastLabel();
        AddEnabled();
        MakeupState();

        // Threshold and ratio are what the automatic figure is worked out
        // from, so it is refreshed on any of them.
        for (SpeakingSlider* s : { m_thresh, m_ratio })
            s->Bind(wxEVT_SLIDER, [this](wxCommandEvent& e) { e.Skip(); MakeupState(); });
        m_auto->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) { MakeupState(); });
    }
private:
    double AutoDb() const
    {
        return AutoMakeupDb((double)m_thresh->GetValue(), (double)m_ratio->GetValue());
    }

    void MakeupState()
    {
        const bool automatic = m_auto->GetValue();
        m_makeup->Enable(!automatic);
        m_makeupLabel->Enable(!automatic);
        m_makeup->UpdateReadout();
    }

    bool Commit() override
    {
        m_b.compThreshDb = m_thresh->GetValue();
        m_b.compRatio = m_ratio->GetValue();
        m_b.compAttackMs = m_attack->GetValue();
        m_b.compReleaseMs = m_release->GetValue();
        m_b.compMakeupDb = m_makeup->GetValue();
        m_b.compAutoMakeup = m_auto->GetValue();
        return true;
    }
    SpeakingSlider *m_thresh = nullptr, *m_ratio = nullptr, *m_attack = nullptr,
                   *m_release = nullptr, *m_makeup = nullptr;
    wxCheckBox* m_auto = nullptr;
    wxStaticText* m_makeupLabel = nullptr;
};

// ---------------------------------------------------------------------------
// Limiter
// ---------------------------------------------------------------------------

class LimitDialog : public BlockDialog
{
public:
    LimitDialog(wxWindow* parent, Block& b) : BlockDialog(parent, "Limiter Block", b)
    {
        Form& f = m_form;
        m_ceil = f.Slider("&Ceiling, which nothing is allowed above:",
                          kLimCeilingMin, kLimCeilingMax, b.limCeilingDb, SuffixFormat(" dB"), 1);
        m_release = f.Slider("&Release, how fast the level comes back:",
                             kLimReleaseMin, kLimReleaseMax, b.limReleaseMs, SuffixFormat(" ms"), 25);
        m_look = f.Slider("&Lookahead, which is also the delay it adds:",
                          kLimLookaheadMin, kLimLookaheadMax, b.limLookaheadMs, SuffixFormat(" ms"), 1);
        f.Note("Lookahead holds the audio back so the level is already down when a "
               "peak arrives. At zero there is nothing to look ahead at and the "
               "ceiling is enforced by clipping.");
        AddEnabled();
    }
private:
    bool Commit() override
    {
        m_b.limCeilingDb = m_ceil->GetValue();
        m_b.limReleaseMs = m_release->GetValue();
        m_b.limLookaheadMs = m_look->GetValue();
        return true;
    }
    SpeakingSlider *m_ceil = nullptr, *m_release = nullptr, *m_look = nullptr;
};

// ---------------------------------------------------------------------------
// Normaliser
// ---------------------------------------------------------------------------

class NormDialog : public BlockDialog
{
public:
    NormDialog(wxWindow* parent, Block& b) : BlockDialog(parent, "Normaliser Block", b)
    {
        Form& f = m_form;
        m_target = f.Slider("&Target level, which the loudest part is brought to:",
                            kNormTargetMin, kNormTargetMax, b.normTargetDb, SuffixFormat(" dB"), 2);
        m_look = f.Slider("&Lookahead, which is also the delay it adds:",
                          kNormLookaheadMin, kNormLookaheadMax, b.normLookaheadMs, SuffixFormat(" ms"), 10);
        m_max = f.Slider("&Maximum boost, the most it will ever turn up:",
                         kNormMaxGainMin, kNormMaxGainMax, b.normMaxGainDb, SuffixFormat(" dB"), 2);
        m_release = f.Slider("&Release, how fast the gain comes back up:",
                             kNormReleaseMin, kNormReleaseMax, b.normReleaseMs, SuffixFormat(" ms"), 250);
        f.Note("The gain follows the signal so the loudest part sits on the target. "
               "Lookahead holds the audio back so the level is already down when a "
               "peak arrives. Maximum boost is what stops a quiet passage being "
               "lifted until the room tone is loud.");
        AddEnabled();
    }
private:
    bool Commit() override
    {
        m_b.normTargetDb = m_target->GetValue();
        m_b.normLookaheadMs = m_look->GetValue();
        m_b.normMaxGainDb = m_max->GetValue();
        m_b.normReleaseMs = m_release->GetValue();
        return true;
    }
    SpeakingSlider *m_target = nullptr, *m_look = nullptr, *m_max = nullptr,
                   *m_release = nullptr;
};

// ---------------------------------------------------------------------------
// Clipping monitor
// ---------------------------------------------------------------------------

class ClipMonDialog : public BlockDialog
{
public:
    ClipMonDialog(wxWindow* parent, Block& b) : BlockDialog(parent, "Clipping Monitor Block", b)
    {
        Form& f = m_form;
        // The threshold reads as "full scale" at 0 rather than "0 dB", which
        // is the same number said in the way people actually mean it.
        m_thresh = f.Slider("&Level that counts as clipping:",
                            kClipThreshMin, kClipThreshMax, b.clipThreshDb,
                            [](int db) {
                                return db == 0 ? wxString("full scale")
                                               : wxString::Format("%d dB", db);
                            }, 1);
        m_interval = f.Slider("Least time &between beeps:",
                              kClipIntervalMin, kClipIntervalMax, b.clipIntervalS,
                              SuffixFormat(" s"), 1);
        f.Note("This block does not change the audio: it listens and beeps. The beep "
               "goes to the default output device, not into this session, so nothing "
               "downstream hears it - unless the session is itself capturing system "
               "audio or this application.");
        AddEnabled();
    }
private:
    bool Commit() override
    {
        m_b.clipThreshDb = m_thresh->GetValue();
        m_b.clipIntervalS = m_interval->GetValue();
        return true;
    }
    SpeakingSlider *m_thresh = nullptr, *m_interval = nullptr;
};

// ---------------------------------------------------------------------------
// Pitch shifter
// ---------------------------------------------------------------------------

class PitchDialog : public BlockDialog
{
public:
    PitchDialog(wxWindow* parent, Block& b) : BlockDialog(parent, "Pitch Shifter Block", b)
    {
        Form& f = m_form;
        m_semis = f.Slider("&Semitones, whole notes up or down:",
                           kPitchSemitonesMin, kPitchSemitonesMax, b.pitchSemitones,
                           SuffixFormat(" semitones"), 12);
        m_cents = f.Slider("&Cents, the hundredths in between:",
                           kPitchCentsMin, kPitchCentsMax, b.pitchCents,
                           SuffixFormat(" cents"), 10);
        m_quality = f.Choice("&Quality, which is also the delay it adds:");
        for (int q = 0; q < kPitchQualityCount; ++q) m_quality->Append(WX(PitchQualityName(q)));
        int q = b.pitchQuality;
        if (q < 0 || q >= kPitchQualityCount) q = PQ_BEST;
        m_quality->SetSelection(q);
        m_summary = f.Note();
        f.Note("Moving the pitch without moving the speed means working a window at "
               "a time, and the block cannot say anything about a sound until it has "
               "a whole window of it - so the delay is the window, and the quality "
               "setting is really a choice of how much delay to spend. At no shift "
               "at all nothing is built and nothing is delayed.");
        AddEnabled();
        Summary();

        for (SpeakingSlider* s : { m_semis, m_cents })
            s->Bind(wxEVT_SLIDER, [this](wxCommandEvent& e) { e.Skip(); Summary(); });
        m_quality->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { Summary(); });
    }
private:
    // The two sliders are one number, so the line under them says what the
    // number actually comes to. Reading "3 semitones" and "-50 cents" back
    // separately leaves whoever is listening to work out that it is two and a
    // half semitones up, every time either slider moves.
    void Summary()
    {
        const int semis = m_semis->GetValue();
        const int cents = m_cents->GetValue();
        const int q = m_quality->GetSelection();
        std::wstring line = PitchText(semis, cents);
        if (semis != 0 || cents != 0)
            line += FormatW(L", delaying by about %d ms",
                            PitchQualityMs(q < 0 ? PQ_BEST : q));
        else
            line += L", so the block does nothing and delays nothing";
        m_summary->SetText(WX(line));
    }

    bool Commit() override
    {
        m_b.pitchSemitones = m_semis->GetValue();
        m_b.pitchCents = m_cents->GetValue();
        const int q = m_quality->GetSelection();
        if (q >= 0) m_b.pitchQuality = q;
        return true;
    }
    SpeakingSlider *m_semis = nullptr, *m_cents = nullptr;
    wxChoice* m_quality = nullptr;
    NoteText* m_summary = nullptr;
};

template <class D> bool RunDialog(wxWindow* parent, Block& b)
{
    D dlg(parent, b);
    return dlg.Run();
}

}   // namespace

bool EditGainBlock(wxWindow* p, Block& b)     { return RunDialog<GainDialog>(p, b); }
bool EditDenoiseBlock(wxWindow* p, Block& b)  { return RunDialog<DenoiseDialog>(p, b); }
bool EditToneBlock(wxWindow* p, Block& b)     { return RunDialog<ToneDialog>(p, b); }
bool EditEq10Block(wxWindow* p, Block& b)     { return RunDialog<Eq10Dialog>(p, b); }
bool EditChannelsBlock(wxWindow* p, Block& b) { return RunDialog<ChannelsDialog>(p, b); }
bool EditParaBlock(wxWindow* p, Block& b)     { return RunDialog<ParaDialog>(p, b); }
bool EditGateBlock(wxWindow* p, Block& b)     { return RunDialog<GateDialog>(p, b); }
bool EditCompBlock(wxWindow* p, Block& b)     { return RunDialog<CompDialog>(p, b); }
bool EditLimitBlock(wxWindow* p, Block& b)    { return RunDialog<LimitDialog>(p, b); }
bool EditNormBlock(wxWindow* p, Block& b)     { return RunDialog<NormDialog>(p, b); }
bool EditClipMonBlock(wxWindow* p, Block& b)  { return RunDialog<ClipMonDialog>(p, b); }
bool EditPitchBlock(wxWindow* p, Block& b)    { return RunDialog<PitchDialog>(p, b); }
