#include "ui/blockdlg.h"
#include "audio/net.h"
#include "audio/netcodec.h"

#include <memory>

// ---------------------------------------------------------------------------
// Net Receive and Net Send, and the Opus settings Net Send opens.
// ---------------------------------------------------------------------------

namespace {

// A port field: blank or a number from 1 to 65535. Blank is the protocol's
// own default, stored as 0.
int ReadPort(wxTextCtrl* t)
{
    long v = 0;
    wxString s = t->GetValue();
    s.Trim().Trim(false);
    if (s.empty() || !s.ToLong(&v) || v < 1 || v > 65535) return 0;
    return (int)v;
}

// ---------------------------------------------------------------------------
// Net Receive
//
// The list is the point of this dialog. A sender announces itself, so nobody
// should have to know an address to listen to one: the list fills itself in
// while the dialog is open, and choosing a row fills in everything underneath
// it. The address and port are still there for a sender that does not
// announce - a VBAN host, or one across a subnet where multicast does not
// reach - but they are the fallback rather than the way in.
// ---------------------------------------------------------------------------

const int kNetListEveryMs = 700;

class NetRecvDialog : public BlockDialog
{
public:
    NetRecvDialog(wxWindow* parent, Block& b)
        : BlockDialog(parent, "Net Receive Block", b), m_timer(this)
    {
        Form& f = m_form;
        m_protocol = f.Choice("&Protocol:", 24);
        for (int p = 0; p < kNetProtocolCount; ++p) m_protocol->Append(WX(NetProtocolName(p)));
        int protocol = b.netProtocol;
        if (protocol < 0 || protocol >= kNetProtocolCount) protocol = NP_FASTROUTE;
        m_protocol->SetSelection(protocol);

        m_found = f.List("Senders &found on the network:", 5);
        wxButton* again = f.Button("&Search again");

        f.Row();
        m_address = f.Text("Machine sending it, if it is not in the &list:", WX(b.netAddress));
        m_port = f.Text("P&ort:", b.netPort > 0 ? wxString::Format("%d", b.netPort)
                                                 : wxString(), 0, 8);
        f.EndRow();
        m_name = f.Text("Stream na&me:", WX(b.netStreamName));
        m_buffer = f.Slider("&Buffer, how much it holds back before playing:",
                            kNetBufferMsMin, kNetBufferMsMax, b.netBufferMs,
                            SuffixFormat(" ms"), 25);
        m_note = f.Note();
        AddEnabled();

        // The listener owns a thread and a socket, and the dialog is the only
        // reason either exists: it lives exactly as long as the dialog.
        m_chosenId = b.netSourceId;
        m_listener.reset(new net::Listener());
        FillFound();
        Note();

        Bind(wxEVT_TIMER, [this](wxTimerEvent&) { FillFound(); });
        m_timer.Start(kNetListEveryMs);

        m_found->Bind(wxEVT_LISTBOX, [this](wxCommandEvent&) { TakeChoice(); });
        m_found->Bind(wxEVT_LISTBOX_DCLICK, [this](wxCommandEvent&) { TakeChoice(); });
        again->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            if (m_listener)
            {
                m_listener->Poke();
                FillFound();
            }
            m_found->SetFocus();
        });
        m_protocol->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { Note(); });
    }

    ~NetRecvDialog() override
    {
        m_timer.Stop();
        m_listener.reset();
    }

private:
    // Rebuilt rather than patched, because peers come and go. What has to
    // survive a rebuild is the selection: a list that reshuffled under
    // somebody reading it by arrow key would be unusable, which is why
    // Listener::Peers sorts.
    void FillFound()
    {
        // What is selected now, by identity rather than by row.
        unsigned int selectedId = 0;
        const int sel = m_found->GetSelection();
        if (sel >= 0 && (size_t)sel < m_shown.size()) selectedId = m_shown[(size_t)sel].streamId;
        if (!selectedId) selectedId = m_chosenId;

        std::vector<net::Peer> peers = m_listener ? m_listener->Peers()
                                                  : std::vector<net::Peer>();
        // Nothing changed, so nothing is touched. Rewriting an identical list
        // every second would move the caret and interrupt a reader mid-line.
        if (m_filled && peers.size() == m_shown.size())
        {
            bool same = true;
            for (size_t i = 0; i < peers.size(); ++i)
                if (peers[i].streamId != m_shown[i].streamId ||
                    peers[i].from != m_shown[i].from ||
                    peers[i].codec != m_shown[i].codec ||
                    peers[i].rate != m_shown[i].rate)
                    same = false;
            if (same) return;
        }
        m_filled = true;

        m_found->Freeze();
        m_found->Clear();
        m_shown = peers;
        int reselect = -1;
        for (size_t i = 0; i < peers.size(); ++i)
        {
            m_found->Append(WX(peers[i].Label()));
            if (selectedId && peers[i].streamId == selectedId) reselect = (int)i;
        }
        if (peers.empty())
            m_found->Append("nothing has announced itself yet");
        else if (reselect >= 0)
            SelectRow(m_found, reselect);
        m_found->Thaw();
    }

    void Note()
    {
        std::wstring note;
        if (m_protocol->GetSelection() == NP_VBAN)
            note = L"VBAN senders are found by being asked rather than by "
                   L"announcing themselves, so the list holds the hosts that "
                   L"answered. One host can send several streams to the same port, "
                   L"and they are told apart by name, so the stream name is what "
                   L"decides which one this block takes. Leave it blank to take "
                   L"whatever arrives.";
        else
            note = L"A FastRoute sender announces itself twice a second, so the "
                   L"list fills itself in. Choosing a row fills in the rest. The "
                   L"name is what is followed rather than the address: a sender "
                   L"that is restarted is still the same stream.";
        note += L" Name the machine that is sending and this block asks it for "
                L"the audio, so no port has to be opened on this side. Leave it "
                L"blank for a sender on a group, which is joined instead. The "
                L"buffer is how unevenly the network is allowed to deliver before "
                L"it is audible; more of it is more delay.";
        m_note->SetText(WX(note));
    }

    // Choosing a row fills in everything under it, so that the address, the
    // port and the name all say what was chosen rather than having to be
    // copied across by hand.
    void TakeChoice()
    {
        const int sel = m_found->GetSelection();
        if (sel < 0 || (size_t)sel >= m_shown.size()) return;
        const net::Peer& p = m_shown[(size_t)sel];
        m_chosenId = p.streamId;
        m_name->ChangeValue(WX(p.name));
        // A sender on a group is joined on that group; one that offered no
        // group can only be taken from wherever it was heard.
        m_address->ChangeValue(WX(net::AddrText(p.group ? p.group : p.from)));
        m_port->ChangeValue(wxString::Format("%d", p.port ? (int)p.port : (int)net::kDataPort));
    }

    bool Commit() override
    {
        const int protocol = m_protocol->GetSelection();
        if (protocol >= 0) m_b.netProtocol = protocol;
        m_b.netAddress = Trim(WS(m_address->GetValue()));
        m_b.netStreamName = Trim(WS(m_name->GetValue()));
        m_b.netPort = ReadPort(m_port);
        m_b.netBufferMs = m_buffer->GetValue();
        m_b.netSourceId = m_chosenId;
        return true;
    }

    wxTimer m_timer;
    std::unique_ptr<net::Listener> m_listener;
    std::vector<net::Peer> m_shown;
    unsigned int m_chosenId = 0;
    bool m_filled = false;

    wxChoice* m_protocol = nullptr;
    wxListBox* m_found = nullptr;
    wxTextCtrl* m_address = nullptr;
    wxTextCtrl* m_port = nullptr;
    wxTextCtrl* m_name = nullptr;
    SpeakingSlider* m_buffer = nullptr;
    NoteText* m_note = nullptr;
};

// ---------------------------------------------------------------------------
// Opus, in more detail
//
// On a dialog of its own rather than six more rows on the Net Send block's,
// which already has eleven controls on it. Bitrate stays out there because it
// is the one anybody changes; these are the ones that are set once for a
// particular link and then left alone.
// ---------------------------------------------------------------------------

class NetOpusDialog : public wxDialog
{
public:
    NetOpusDialog(wxWindow* parent, Block& b) : wxDialog(parent, wxID_ANY, "Opus Settings"), m_b(b)
    {
        auto* body = new wxBoxSizer(wxVERTICAL);
        Form f(this, body);
        m_loss = f.Slider("Protect against &loss of:", kNetOpusLossMin, kNetOpusLossMax,
                          b.netOpusLossPct, SuffixFormat("%"), 5);
        m_cplx = f.Slider("&Complexity, quality against processor time:",
                          kNetOpusComplexityMin, kNetOpusComplexityMax,
                          b.netOpusComplexity, SpeakingSlider::Formatter(), 1);
        f.Row();
        m_signal = f.Choice("What it is carr&ying:", 20);
        for (int i = 0; i < kNetOpusSignalCount; ++i) m_signal->Append(WX(NetOpusSignalName(i)));
        int sig = b.netOpusSignal;
        if (sig < 0 || sig >= kNetOpusSignalCount) sig = NOS_AUTO;
        m_signal->SetSelection(sig);
        m_mode = f.Choice("Bit&rate mode:", 20);
        for (int i = 0; i < kNetOpusRateModeCount; ++i) m_mode->Append(WX(NetOpusRateModeName(i)));
        int mode = b.netOpusRateMode;
        if (mode < 0 || mode >= kNetOpusRateModeCount) mode = NOR_VBR;
        m_mode->SetSelection(mode);
        f.EndRow();
        m_dtx = f.Check("Send almost &nothing while the input is silent", b.netOpusDtx);
        m_note = f.Note();
        AddDialogButtons(this, body, false);
        FinishLayout(this, body);
        Note();

        m_loss->Bind(wxEVT_SLIDER, [this](wxCommandEvent& e) { e.Skip(); Note(); });
        m_dtx->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) { Note(); });
        Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            m_b.netOpusLossPct = m_loss->GetValue();
            m_b.netOpusComplexity = m_cplx->GetValue();
            if (m_signal->GetSelection() >= 0) m_b.netOpusSignal = m_signal->GetSelection();
            if (m_mode->GetSelection() >= 0) m_b.netOpusRateMode = m_mode->GetSelection();
            m_b.netOpusDtx = m_dtx->GetValue();
            EndModal(wxID_OK);
        }, wxID_OK);
        Bind(wxEVT_INIT_DIALOG, [this](wxInitDialogEvent& e) { e.Skip(); m_loss->SetFocus(); });
    }

private:
    void Note()
    {
        const int loss = m_loss->GetValue();
        std::wstring note;
        if (loss > 0)
            note = FormatW(L"Opus will put a low rate copy of each packet inside "
                           L"the next one, enough to survive %d%% of them going "
                           L"missing, and spend part of the bitrate on it. The "
                           L"receiver rebuilds a lost packet from its successor "
                           L"instead of guessing at it. ", loss);
        else
            note = L"With no protection, a lost packet is guessed at from the ones "
                   L"before it, and none of the bitrate is spent on redundancy. "
                   L"Right on a network that does not lose anything. ";
        if (m_dtx->GetValue())
            note += L"Sending nothing during silence saves a great deal on a mostly "
                    L"quiet microphone, but the silence then stops arriving rather "
                    L"than arriving as silence, which anything measuring the far "
                    L"end will notice.";
        else
            note += L"Complexity costs processor time on the sending machine only; "
                    L"10 is Opus's own default and is not expensive next to the "
                    L"rest of a session.";
        m_note->SetText(WX(note));
    }

    Block& m_b;
    SpeakingSlider* m_loss = nullptr;
    SpeakingSlider* m_cplx = nullptr;
    wxChoice* m_signal = nullptr;
    wxChoice* m_mode = nullptr;
    wxCheckBox* m_dtx = nullptr;
    NoteText* m_note = nullptr;
};

// ---------------------------------------------------------------------------
// Net Send
// ---------------------------------------------------------------------------

class NetSendDialog : public BlockDialog
{
public:
    NetSendDialog(wxWindow* parent, Block& b) : BlockDialog(parent, "Net Send Block", b)
    {
        Form& f = m_form;
        f.Row();
        m_protocol = f.Choice("&Protocol:", 20);
        for (int p = 0; p < kNetProtocolCount; ++p) m_protocol->Append(WX(NetProtocolName(p)));
        int protocol = b.netProtocol;
        if (protocol < 0 || protocol >= kNetProtocolCount) protocol = NP_FASTROUTE;
        m_protocol->SetSelection(protocol);
        m_mode = f.Choice("Send &to:", 28);
        for (int m = 0; m < kNetModeCount; ++m) m_mode->Append(WX(NetModeName(m)));
        int mode = b.netMode;
        if (mode < 0 || mode >= kNetModeCount) mode = NM_MULTICAST;
        m_mode->SetSelection(mode);
        f.EndRow();

        f.Row();
        m_address = f.Text("Group a&ddress, or blank for the usual one:", WX(b.netAddress));
        m_addressLabel = f.LastLabel();
        m_port = f.Text("P&ort:", b.netPort > 0 ? wxString::Format("%d", b.netPort)
                                                 : wxString(), 0, 8);
        f.EndRow();
        m_name = f.Text("Stream na&me:", WX(b.netStreamName));
        m_codec = f.Choice("&Codec:");
        m_codecLabel = f.LastLabel();
        for (int c = 0; c < net::kNetCodecCount; ++c) m_codec->Append(WX(net::NetCodecName(c)));
        int codec = b.netCodec;
        if (codec < 0 || codec >= net::kNetCodecCount) codec = net::NC_PCM16;
        m_codec->SetSelection(codec);

        // What a packet really holds. The asked-for length is a wish: a
        // datagram has to arrive whole, so a long packet of deep samples gets
        // cut down, and saying so here is better than leaving somebody to
        // wonder why 10 ms behaves like 7.
        m_packet = f.Slider("Packet &length:", kNetPacketMsMin, kNetPacketMsMax, b.netPacketMs,
                            [this](int ms) {
                                const int frames = net::FramesPerPacketFor(Codec(), kDefaultRate, ms);
                                const int tenths = frames * 10000 / kDefaultRate;
                                return WX(FormatW(L"%d ms asked, %d frames (%d.%d ms)",
                                                  ms, frames, tenths / 10, tenths % 10));
                            }, 2);
        m_kbps = f.Slider("Opus &bitrate:", kNetOpusKbpsMin, kNetOpusKbpsMax, b.netOpusKbps,
                          SuffixFormat(" kbps"), 32);
        m_kbpsLabel = f.LastLabel();
        m_opusMore = f.Button("Opus settin&gs...");
        m_ttl = f.Slider("&Hops a group packet may cross:", kNetTtlMin, kNetTtlMax, b.netTtl,
                         SpeakingSlider::Formatter(), 1);
        m_ttlLabel = f.LastLabel();
        m_note = f.Note();
        AddEnabled();
        Sync();

        for (wxChoice* c : { m_protocol, m_mode, m_codec })
            c->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { Sync(); });
        for (SpeakingSlider* s : { m_packet, m_kbps, m_ttl })
            s->Bind(wxEVT_SLIDER, [this](wxCommandEvent& e) { e.Skip(); Sync(); });
        m_opusMore->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            // Deferred: see the note on CallAfter in common.h.
            wxTheApp->CallAfter([=] {
            NetOpusDialog dlg(this, m_b);
            dlg.ShowModal();
            Sync();
            m_opusMore->SetFocus();
        });
        });
    }

private:
    int Codec() const
    {
        if (m_protocol && m_protocol->GetSelection() == NP_VBAN) return net::NC_PCM16;
        const int c = m_codec ? m_codec->GetSelection() : 0;
        return c < 0 ? net::NC_PCM16 : c;
    }

    // Which controls mean anything depends on the other controls, so this is
    // one function rather than scattered enabling: VBAN can only carry PCM, a
    // bitrate is only Opus's business, and the note has to say what the
    // settings actually come to in packets and kilobits.
    void Sync()
    {
        const int mode = m_mode->GetSelection();
        const bool vban = m_protocol->GetSelection() == NP_VBAN;
        // Not merely disabled: shown as what it will actually send, so the
        // dialog never reads back something untrue.
        if (vban && m_codec->GetSelection() != net::NC_PCM16)
            m_codec->SetSelection(net::NC_PCM16);
        const int codec = Codec();
        const bool opus = (codec == net::NC_OPUS);

        // The hop limit is a multicast setting. Sending to a named host uses
        // the system's own, so showing the control as live would be promising
        // something it does not do.
        const bool group = (mode == NM_MULTICAST);
        m_ttl->Enable(group);
        m_ttlLabel->Enable(group);
        m_codec->Enable(!vban);
        m_codecLabel->Enable(!vban);
        m_kbps->Enable(opus);
        m_kbpsLabel->Enable(opus);
        m_opusMore->Enable(opus);

        const wxString addr = mode == NM_UNICAST
            ? "A&ddress to push to, or blank to let receivers ask:"
            : "Group a&ddress, or blank for the usual one:";
        if (m_addressLabel->GetLabel() != addr)
        {
            m_addressLabel->SetLabel(addr);
            NameControl(m_address, addr);
            Layout();
        }

        m_packet->UpdateReadout();
        const int rate = kDefaultRate;
        const int frames = net::FramesPerPacketFor(codec, rate, m_packet->GetValue());
        const int kbps = net::NetCodecKbps(codec, rate, m_kbps->GetValue());
        std::wstring note = FormatW(
            L"At 48 kHz this is about %d kbps, or %d packets a second. ",
            kbps, frames > 0 ? rate / frames : 0);
        if (vban)
            note += L"VBAN carries PCM and two of VB-Audio's own codecs, neither of "
                    L"which this can produce, so a VBAN stream goes out as 16 bit "
                    L"PCM whatever the codec says. ";
        if (opus)
            note += FormatW(L"Opus is protecting against %d%% loss, at "
                            L"complexity %d, %s bitrate%s. ",
                            m_b.netOpusLossPct, m_b.netOpusComplexity,
                            NetOpusRateModeName(m_b.netOpusRateMode),
                            m_b.netOpusDtx ? L", silent when the input is" : L"");
        if (kbps > 1000)
            note += L"That is a lot for a wireless link; Opus or FLAC would be "
                    L"kinder to one. ";
        if (mode == NM_MULTICAST)
            note += L"A group costs the sender the same however many are "
                    L"listening, but it is a local network mechanism: no internet "
                    L"provider carries multicast, and a group address has to be "
                    L"between 224.0.0.0 and 239.255.255.255. To reach a machine "
                    L"somewhere else, send to one host instead.";
        else
            note += L"Leave the address blank and this sender waits on its port for "
                    L"receivers to ask, which is the usual way: start this, then "
                    L"name this machine in a Net Receive block on the other one. "
                    L"That works across subnets, over a VPN and over the internet, "
                    L"and needs no port opened on the receiving side, because the "
                    L"asking is outbound from there. This machine's port does have "
                    L"to be reachable. An address pushes at a receiver instead, for "
                    L"one that cannot ask. Nothing here is encrypted - anything "
                    L"that finds the port can listen, and anything that reaches it "
                    L"will be taken as a sender.";
        m_note->SetText(WX(note));
    }

    bool Commit() override
    {
        if (m_protocol->GetSelection() >= 0) m_b.netProtocol = m_protocol->GetSelection();
        if (m_mode->GetSelection() >= 0) m_b.netMode = m_mode->GetSelection();
        if (m_codec->GetSelection() >= 0) m_b.netCodec = m_codec->GetSelection();
        m_b.netAddress = Trim(WS(m_address->GetValue()));
        m_b.netStreamName = Trim(WS(m_name->GetValue()));
        m_b.netPort = ReadPort(m_port);
        m_b.netPacketMs = m_packet->GetValue();
        m_b.netOpusKbps = m_kbps->GetValue();
        m_b.netTtl = m_ttl->GetValue();
        return true;
    }

    wxChoice* m_protocol = nullptr;
    wxChoice* m_mode = nullptr;
    wxTextCtrl* m_address = nullptr;
    wxStaticText* m_addressLabel = nullptr;
    wxTextCtrl* m_port = nullptr;
    wxTextCtrl* m_name = nullptr;
    wxChoice* m_codec = nullptr;
    wxStaticText* m_codecLabel = nullptr;
    SpeakingSlider* m_packet = nullptr;
    SpeakingSlider* m_kbps = nullptr;
    wxStaticText* m_kbpsLabel = nullptr;
    wxButton* m_opusMore = nullptr;
    SpeakingSlider* m_ttl = nullptr;
    wxStaticText* m_ttlLabel = nullptr;
    NoteText* m_note = nullptr;
};

}   // namespace

bool EditNetRecvBlock(wxWindow* parent, Block& b)
{
    NetRecvDialog dlg(parent, b);
    return dlg.Run();
}

bool EditNetSendBlock(wxWindow* parent, Block& b)
{
    NetSendDialog dlg(parent, b);
    return dlg.Run();
}
