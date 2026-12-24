#include "backend.h"
#include "util.h"

#include <map>
#include <algorithm>
#include <condition_variable>
#include <unistd.h>

// ---------------------------------------------------------------------------
// Captures, on PipeWire
//
// Every capture is a pw_stream in the input direction, asking for float32
// stereo at the session's rate and channel positions FL,FR, so PipeWire's own
// converter does whatever resampling and channel mapping the other end needs -
// the job AUTOCONVERTPCM did on Windows. What arrives is written into the
// capture's ring exactly as the WASAPI capture loop wrote it, and the mixer
// reads it out from there on the master output's clock.
//
// What a capture is pointed at is a matter of properties:
//   * an input device: target.object is the source's node.name;
//   * a whole output device: the sink's node.name with stream.capture.sink,
//     which reads its monitor;
//   * an application: target.object is the serial of that application's own
//     output stream node. One stream per node, so an application with three
//     streams open is three captures, mixed.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Ring buffer
// ---------------------------------------------------------------------------

void Ring::Write(const float* src, size_t frames)
{
    std::lock_guard<std::mutex> g(m_lock);

    // Once per call, not once per frame.
    //
    // This counted a glitch for every frame it had to drop, so one burst
    // arriving after a stall - which is a single event, and the ordinary shape
    // of a network catching up - was counted in the hundreds. That mattered
    // for more than the tally: the drift correction latches on at five
    // glitches, so a single overflow of five frames turned the resampler on
    // for the life of the stream, after which the pitch rode the buffer depth.
    // Twelve seconds of a stalling link was reporting three and a half
    // thousand glitches for six stalls.
    bool dropped = false;

    for (size_t i = 0; i < frames; ++i)
    {
        // Past the backlog ceiling the oldest frame goes. This is an emergency
        // valve, not an operating mechanism: reaching it means audio is being
        // discarded, and the newest is the audio worth keeping.
        if (m_count >= m_maxBacklog)
        {
            dropped = true;
            while (m_count >= m_maxBacklog)
            {
                m_read = (m_read + 1) % m_frames;
                --m_count;
            }
        }
        float* dst = &m_buf[m_write * kChannels];
        for (int c = 0; c < kChannels; ++c) dst[c] = src[i * kChannels + c];
        m_write = (m_write + 1) % m_frames;
        ++m_count;
    }

    if (dropped) m_glitches.fetch_add(1);
    m_framesIn.fetch_add(frames);
}

void Ring::SetHoldDrift(bool on)
{
    std::lock_guard<std::mutex> g(m_lock);
    m_holdDrift = on;
}

void Ring::PrimeSilence(size_t frames)
{
    std::lock_guard<std::mutex> g(m_lock);
    m_cushion = frames;
    for (size_t i = 0; i < frames && m_count < m_maxBacklog; ++i)
    {
        float* dst = &m_buf[m_write * kChannels];
        for (int c = 0; c < kChannels; ++c) dst[c] = 0.0f;
        m_write = (m_write + 1) % m_frames;
        ++m_count;
    }
}

// How far the drift correction is allowed to go, and how hard it pulls.
//
// A quarter of one percent is about four cents, which is not audible as pitch;
// the gain is scaled so that a depth error of one whole buffer asks for just
// about all of that and anything smaller asks for proportionally less. A
// correction that saturates would be a correction that oscillates.
static const double kMaxDriftRatio = 0.0025;
static const double kDepthGain = 0.0004;

// Catmull-Rom through p1..p2, with p0 and p3 as the surrounding points. At
// x == 0 it returns p1 exactly, so a ratio of 1.0 with no accumulated
// fraction is bit-for-bit passthrough.
static inline float Interp(float p0, float p1, float p2, float p3, double x)
{
    double a = 2.0 * p1;
    double b = p2 - p0;
    double c = 2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3;
    double d = 3.0 * (p1 - p2) + p3 - p0;
    return (float)(0.5 * (a + x * (b + x * (c + x * d))));
}

size_t Ring::Read(float* dst, size_t frames)
{
    std::lock_guard<std::mutex> g(m_lock);
    m_depth.store(m_count);
    m_framesOut.fetch_add(frames);
    if (frames == 0) return 0;

    unsigned long long inNow = m_framesIn.load();
    unsigned long long arrived = inNow - m_lastIn;
    m_lastIn = inNow;

    // Truly idle means nothing in the ring and nothing arriving. A ring that
    // has run dry while audio is still coming in is not idle - it is a source
    // that stalled for a moment, which is what every wireless link does - and
    // leaving those reads out of the measurement below biased it upwards:
    // their output went uncounted while the audio that turned up immediately
    // afterwards was counted in. The measured ratio then climbed past the
    // threshold, the correction engaged, and the pitch rode the buffer depth
    // from then on. That was the wander.
    //
    // "Nothing in the ring" includes the last two frames: the interpolator
    // needs three to make one, so a source that stopped mid-read leaves two
    // behind that no read can ever consume. Counting those as a dropout on
    // every read afterwards reported a hundred glitches a second for a
    // paused player. (WASAPI kept delivering silent packets, so it never
    // showed there; a paused PipeWire stream delivers nothing at all.)
    const bool idle = (m_count <= 2 && arrived == 0);

    // Rate measurement.
    //
    // This has to be a ratio of totals over a window, never an average of
    // per-read ratios. Packets do not arrive on every read: some reads see
    // none, some see two. Averaging per-read ratios while discarding the empty
    // ones - which is what an "only learn when data arrived" guard does -
    // biases the estimate upwards by exactly the reads it threw away. The
    // converter then engages and pitch shifts the whole session by several
    // percent, wandering as the estimate wanders. Totals over the same span
    // cannot be biased that way.
    //
    // Idle stretches are skipped entirely, or a silent source would drag the
    // measured ratio towards zero.
    if (!idle)
    {
        m_measIn += arrived;
        m_measOut += frames;
        m_depthSum += (double)m_count;
        ++m_depthReads;
        if (m_measOut >= (unsigned long long)m_target * 50)   // roughly a second
        {
            double measured = (double)m_measIn / (double)m_measOut;
            double prev = m_ratioEst.load();
            m_ratioEst.store(prev + 0.25 * (measured - prev));
            const double perRead = m_depthReads ? (double)m_measOut / m_depthReads : 0.0;
            m_measIn = m_measOut = 0;

            // Drift, as opposed to jitter: the average depth over the window,
            // not any one read, sitting well outside where it belongs, three
            // windows running. A packet's worth of jitter averages out; two
            // clocks pulling apart does not.
            //
            // Where it belongs is a band rather than a point, because nothing
            // orders a capture's packets against the reads: sampled
            // just before a read, the depth is the cushion if the packet lands
            // after the read and the cushion plus a read if it lands before,
            // and either is right. So the band is that, with a quarter of the
            // cushion either side as the margin. Not more at the bottom: a
            // ring sampled at less than one read's worth runs dry during it,
            // so a margin of half the 20 ms cushion put the edge exactly where
            // a 10 ms read starts clicking, and a slow device drained the ring
            // to clicks without ever crossing it. The top is kept under the
            // ceiling, or a device with a long period would put it where the
            // depth can never get to, the ceiling throwing audio away first.
            if (m_holdDrift && m_depthReads)
            {
                const double avg = m_depthSum / (double)m_depthReads;
                const double lo = (double)m_target * 0.75;
                // A PipeWire capture whose packets are bigger than the cushion
                // is primed deeper than the target (AdaptivePrime), and
                // sitting that deep is where it belongs, not drift.
                const double cushion = (double)(std::max)(m_target, m_cushion);
                const double hi = (std::min)(cushion * 1.25 + perRead,
                                             (double)m_maxBacklog * 0.85);
                m_offWindows = (avg < lo || avg > hi) ? m_offWindows + 1 : 0;
            }
            m_depthSum = 0.0;
            m_depthReads = 0;
        }
    }

    const double est = m_ratioEst.load();
    const double want = (double)m_target + (double)frames * est;
    const double err = (double)m_count - want;

    // The converter stays latched off until this input has proved it needs
    // one, and once on it stays on for the life of the stream. A hiccup while
    // the graph is starting up is not proof of anything, so it takes several.
    //
    // At a ratio of exactly 1.0 with no accumulated fraction the interpolator
    // is bit-for-bit passthrough, so an input running at our rate is left
    // completely alone.
    if (!m_engaged && m_glitches.load() > 4 && (est < 0.99 || est > 1.01))
    {
        m_engaged = true;
        m_engagedFlag.store(true);
    }
    // Between two sound cards, a depth that has drifted is the proof: the
    // clocks differ, and the correction - a quarter of one percent at most,
    // far below hearing - holds the depth at the cushion from here on.
    if (!m_engaged && m_holdDrift && m_offWindows >= 3)
    {
        m_engaged = true;
        m_engagedFlag.store(true);
    }

    double ratio = 1.0;
    if (m_engaged)
    {
        ratio = est + kDepthGain * err / (double)frames;
        // What this corrects is two clocks differing, and real crystals differ
        // by tens of parts per million - a quarter of one percent is already
        // twenty times more authority than that needs, and is about four
        // cents, which is below hearing it as a pitch at all.
        //
        // It used to be allowed five percent, which is most of a semitone,
        // with a gain that let one packet's worth of depth move the pitch by
        // one and a half percent. On a packetised source the depth moves by a
        // packet all the time, so the correction rode it. The buffer is what
        // absorbs jitter; the resampler is only for drift, and it should be
        // too slow and too weak to be noticed doing it.
        if (ratio < 1.0 - kMaxDriftRatio) ratio = 1.0 - kMaxDriftRatio;
        if (ratio > 1.0 + kMaxDriftRatio) ratio = 1.0 + kMaxDriftRatio;
    }

    double pos = m_frac;
    size_t got = 0;
    bool starved = false;

    for (size_t i = 0; i < frames; ++i)
    {
        size_t i1 = (size_t)pos;
        if (i1 + 2 >= m_count)
        {
            // Ran dry. Mid-read that is a real discontinuity; an entirely
            // empty ring just means nothing is being played into it.
            if (!starved && !idle) { starved = true; m_glitches.fetch_add(1); }
            for (int c = 0; c < kChannels; ++c) dst[i * kChannels + c] = 0.0f;
            continue;
        }
        double x = pos - (double)i1;
        for (int c = 0; c < kChannels; ++c)
        {
            float p0 = (i1 == 0) ? m_hist[c] : *At(i1 - 1, c);
            dst[i * kChannels + c] =
                Interp(p0, *At(i1, c), *At(i1 + 1, c), *At(i1 + 2, c), x);
        }
        pos += ratio;
        ++got;
    }

    size_t consumed = (size_t)pos;
    if (consumed > m_count) consumed = m_count;
    if (consumed > 0)
    {
        for (int c = 0; c < kChannels; ++c) m_hist[c] = *At(consumed - 1, c);
        m_read = (m_read + consumed) % m_frames;
        m_count -= consumed;
    }
    m_frac = (starved || idle) ? 0.0 : pos - (double)consumed;
    return got;
}

// How much is in the ring right now, as opposed to Depth(), which is what the
// last read saw. A stream throttling itself against the mixer needs the live
// figure: it is filling the ring between reads, not at them.
size_t Ring::Count()
{
    std::lock_guard<std::mutex> g(m_lock);
    return m_count;
}

void Ring::Clear()
{
    std::lock_guard<std::mutex> g(m_lock);
    m_read = m_write = m_count = 0;
    m_depth.store(0);
    m_frac = 0.0;
    m_measIn = m_measOut = 0;
    m_depthSum = 0.0;
    m_depthReads = 0;
    m_offWindows = 0;
    m_engaged = false;
    m_engagedFlag.store(false);
    m_ratioEst.store(1.0);
    m_lastIn = 0;
    for (int c = 0; c < kChannels; ++c) m_hist[c] = 0.0f;
    // A deliberate flush is not a dropout, and the tallies restart with it.
    m_glitches.store(0);
    m_framesIn.store(0);
    m_framesOut.store(0);
}

// ---------------------------------------------------------------------------
// Shared helpers
// ---------------------------------------------------------------------------

// PipeWire hands a capture whatever the graph's quantum is, and the graph can
// be running at a larger one than FastRoute asked for - another client can
// ask for more, and a Bluetooth device often does. A cushion smaller than a
// packet would leave the ring starving on every cycle in which the mixer runs
// before the capture, so the prime grows to a packet and a half when the
// packets are larger than the cushion, short of the backlog ceiling.
size_t AdaptivePrime(size_t prime, unsigned packetFrames, int rate)
{
    const size_t packet = packetFrames;
    size_t want = packet + packet / 2;
    if (want <= prime) return prime;
    const size_t ceiling = (size_t)MaxBacklogFor(rate);
    if (ceiling > packet && want > ceiling - packet) want = ceiling - packet;
    return want > prime ? want : prime;
}

namespace {

class StreamCaptureSource;

// One capture stream feeding one CaptureSource's ring.
class CaptureStream : public frpw::Stream
{
public:
    CaptureStream(Ring& ring, StreamCaptureSource* owner) : m_ring(ring), m_owner(owner) {}
    ~CaptureStream() override { Close(); }

    // Set when the stream is opened. The first packet after that primes the
    // ring afresh: a stream links some time after it is opened - for an
    // application capture, after the session has already started pulling -
    // and the mixer will have drained the cushion it was given at the start
    // into silence while it waited.
    std::atomic<bool> fresh{ true };

protected:
    void OnProcess() override
    {
        pw_stream* s = Get();
        pw_buffer* b = s ? pw_stream_dequeue_buffer(s) : nullptr;
        if (!b) return;
        spa_buffer* buf = b->buffer;
        if (buf->n_datas > 0 && buf->datas[0].data && buf->datas[0].chunk)
        {
            const spa_data& d = buf->datas[0];
            const uint32_t off = SPA_MIN(d.chunk->offset, d.maxsize);
            const uint32_t size = SPA_MIN(d.chunk->size, d.maxsize - off);
            const uint32_t stride = (uint32_t)(sizeof(float) * kChannels);
            const uint32_t frames = size / stride;
            if (frames)
            {
                FirstPacket(frames);
                m_ring.Write((const float*)((const uint8_t*)d.data + off), frames);
            }
        }
        pw_stream_queue_buffer(s, b);
    }

private:
    void FirstPacket(uint32_t frames);

    Ring& m_ring;
    StreamCaptureSource* m_owner;
};

const uint32_t kCaptureFlags = PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                               PW_STREAM_FLAG_RT_PROCESS;

// How long Start() waits for PipeWire to link and negotiate a capture before
// giving up waiting and letting it come up on its own. The session manager
// normally takes a few milliseconds.
const int kOpenWaitMs = 3000;

// A capture stream on something, built from properties. The subclasses only
// say what it is pointed at and what to say when that does not work.
class StreamCaptureSource : public CaptureSource
{
public:
    explicit StreamCaptureSource(int rate) : CaptureSource(rate), m_stream(m_ring, this) {}
    ~StreamCaptureSource() override { Stop(); }

    bool Start(std::wstring* err) override
    {
        if (!frpw::Ensure(err)) return false;
        std::wstring why;
        if (!Precheck(&why))
        {
            if (err) *err = why;
            return false;
        }
        m_ring.Clear();
        m_ring.PrimeSilence(m_prime);
        m_stream.fresh.store(true);
        pw_properties* props = Props();
        if (!m_stream.Open(PW_DIRECTION_INPUT, props, m_rate, kCaptureFlags, WaitMs(), &why))
        {
            if (err) *err = FailText(why);
            return false;
        }
        return true;
    }

    void Stop() override { m_stream.Close(); }

    void Resync() override
    {
        m_ring.Clear();
        m_ring.PrimeSilence(AdaptivePrime(m_prime, PacketFrames(), m_rate));
    }

    bool Failed() const { return m_stream.State() == PW_STREAM_STATE_ERROR; }

    void Prime(unsigned packetFrames)
    {
        NotePacket(packetFrames);
        m_ring.Clear();
        m_ring.PrimeSilence(AdaptivePrime(m_prime, packetFrames, m_rate));
    }

protected:
    virtual bool Precheck(std::wstring* why) { (void)why; return true; }
    virtual pw_properties* Props() = 0;
    virtual std::wstring FailText(const std::wstring& why) = 0;
    virtual int WaitMs() const { return kOpenWaitMs; }

    CaptureStream m_stream;
};

void CaptureStream::FirstPacket(uint32_t frames)
{
    if (fresh.exchange(false)) m_owner->Prime(frames);
    else m_owner->NotePacket(frames);
}

// ---------------------------------------------------------------------------
// Capture from an input device (microphone, line in, a virtual source ...)
// ---------------------------------------------------------------------------
class DeviceCapture : public StreamCaptureSource
{
public:
    DeviceCapture(std::wstring id, int rate) : StreamCaptureSource(rate), m_id(std::move(id)) {}
    ~DeviceCapture() override { Stop(); }

private:
    bool Precheck(std::wstring* why) override
    {
        if (m_id.empty() || frpw::FindNodeByName(ToUtf8(m_id), nullptr)) return true;
        const std::wstring name = EndpointNameById(m_id, false);
        *why = FormatW(L"The input device %s is not connected.",
                       name.empty() ? m_id.c_str() : name.c_str());
        return false;
    }

    pw_properties* Props() override
    {
        pw_properties* p = frpw::StreamProps("fastroute.capture", "Audio", "Capture", m_rate);
        pw_properties_set(p, PW_KEY_MEDIA_ROLE, "Production");
        pw_properties_set(p, PW_KEY_NODE_DESCRIPTION, "FastRoute input");
        if (!m_id.empty())
        {
            // A named device and nothing else. Falling back to the default
            // when it goes would quietly put somebody else's microphone into
            // the session; WASAPI would simply have stopped.
            pw_properties_set(p, PW_KEY_TARGET_OBJECT, ToUtf8(m_id).c_str());
            pw_properties_set(p, PW_KEY_NODE_DONT_RECONNECT, "true");
            pw_properties_set(p, "node.dont-fallback", "true");
        }
        // With no id it follows the default input, as the system's own
        // recorder does, rather than staying on the one that was default
        // when the session started.
        return p;
    }

    std::wstring FailText(const std::wstring& why) override
    {
        return FormatW(L"The input device could not be opened (%s).", why.c_str());
    }

    std::wstring m_id;
};

// ---------------------------------------------------------------------------
// Everything playing on an output device, from its monitor
//
// It takes the device's whole mix, which means it cannot leave an application
// out - and it takes FastRoute's own output too, so a session must not render
// to the device it is capturing. The engine refuses that combination.
// ---------------------------------------------------------------------------
class LoopbackCapture : public StreamCaptureSource
{
public:
    LoopbackCapture(std::wstring id, int rate) : StreamCaptureSource(rate), m_id(std::move(id)) {}
    ~LoopbackCapture() override { Stop(); }

private:
    bool Precheck(std::wstring* why) override
    {
        if (m_id.empty() || frpw::FindNodeByName(ToUtf8(m_id), nullptr)) return true;
        const std::wstring name = EndpointNameById(m_id, true);
        *why = FormatW(L"The output device %s is not connected.",
                       name.empty() ? m_id.c_str() : name.c_str());
        return false;
    }

    pw_properties* Props() override
    {
        pw_properties* p = frpw::StreamProps("fastroute.monitor", "Audio", "Capture", m_rate);
        pw_properties_set(p, PW_KEY_NODE_DESCRIPTION, "FastRoute system audio");
        pw_properties_set(p, PW_KEY_STREAM_CAPTURE_SINK, "true");
        if (!m_id.empty())
        {
            pw_properties_set(p, PW_KEY_TARGET_OBJECT, ToUtf8(m_id).c_str());
            pw_properties_set(p, PW_KEY_NODE_DONT_RECONNECT, "true");
            pw_properties_set(p, "node.dont-fallback", "true");
        }
        return p;
    }

    std::wstring FailText(const std::wstring& why) override
    {
        return FormatW(L"The output device could not be captured (%s).", why.c_str());
    }

    std::wstring m_id;
};

// ---------------------------------------------------------------------------
// One application output stream
//
// Pointed at the stream node itself, by serial, with dont-reconnect so that
// when the application closes the stream this capture ends with it instead
// of being moved by the session manager onto some default device - which
// would put everything on that device into the mix.
// ---------------------------------------------------------------------------
class NodeCapture : public StreamCaptureSource
{
public:
    NodeCapture(uint64_t serial, int rate) : StreamCaptureSource(rate), m_serial(serial) {}
    ~NodeCapture() override { Stop(); }

private:
    pw_properties* Props() override
    {
        pw_properties* p = frpw::StreamProps("fastroute.app", "Audio", "Capture", m_rate);
        pw_properties_set(p, PW_KEY_NODE_DESCRIPTION, "FastRoute application capture");
        pw_properties_setf(p, PW_KEY_TARGET_OBJECT, "%llu", (unsigned long long)m_serial);
        pw_properties_set(p, PW_KEY_NODE_DONT_RECONNECT, "true");
        pw_properties_set(p, "node.dont-fallback", "true");
        return p;
    }

    std::wstring FailText(const std::wstring& why) override
    {
        return FormatW(L"The application's audio could not be captured (%s).", why.c_str());
    }

    // The mixed capture opens these as the applications appear and does not
    // wait on each one: a stream that fails is simply not in the mix.
    int WaitMs() const override { return 0; }

    uint64_t m_serial;
};

// ---------------------------------------------------------------------------
// A Virtual Speaker block: an output device other programs can play into,
// for as long as the session runs. It is a stream whose media class is
// Audio/Sink, so the desktop lists it with the sound cards; what is played to
// it comes in here exactly as a capture would.
// ---------------------------------------------------------------------------
class VirtualSpeakerCapture : public StreamCaptureSource
{
public:
    VirtualSpeakerCapture(std::string nodeName, std::string description, int rate)
        : StreamCaptureSource(rate), m_nodeName(std::move(nodeName)),
          m_description(std::move(description)) {}
    ~VirtualSpeakerCapture() override { Stop(); }

private:
    bool Precheck(std::wstring* why) override
    {
        frpw::Node n;
        if (frpw::FindNodeByName(m_nodeName, &n))
        {
            *why = FormatW(L"There is already a device called %hs. Give this block "
                           L"a different device name.", m_nodeName.c_str());
            return false;
        }
        return true;
    }

    pw_properties* Props() override
    {
        pw_properties* p = frpw::StreamProps(m_nodeName.c_str(), "Audio", "Capture", m_rate);
        pw_properties_set(p, PW_KEY_MEDIA_CLASS, "Audio/Sink");
        pw_properties_set(p, PW_KEY_NODE_DESCRIPTION, m_description.c_str());
        pw_properties_set(p, PW_KEY_MEDIA_NAME, m_description.c_str());
        return p;
    }

    std::wstring FailText(const std::wstring& why) override
    {
        return FormatW(L"The virtual speaker could not be created (%s).", why.c_str());
    }

    // Nothing links to a sink until a program plays into it, so there is
    // nothing worth waiting for beyond the node being made.
    int WaitMs() const override { return 1000; }

    std::string m_nodeName, m_description;
};

}   // namespace

std::unique_ptr<CaptureSource> MakeDeviceCapture(const std::wstring& endpointId, int rate)
{
    return std::unique_ptr<CaptureSource>(new DeviceCapture(endpointId, rate));
}

std::unique_ptr<CaptureSource> MakeLoopbackCapture(const std::wstring& endpointId, int rate)
{
    return std::unique_ptr<CaptureSource>(new LoopbackCapture(endpointId, rate));
}

std::unique_ptr<CaptureSource> MakeNodeCapture(uint64_t serial, int rate)
{
    return std::unique_ptr<CaptureSource>(new NodeCapture(serial, rate));
}

std::unique_ptr<CaptureSource> MakeVirtualSpeaker(const std::wstring& nodeName,
                                                  const std::wstring& description,
                                                  int rate)
{
    return std::unique_ptr<CaptureSource>(
        new VirtualSpeakerCapture(ToUtf8(nodeName), ToUtf8(description), rate));
}

// ---------------------------------------------------------------------------
// Which trees a system audio block captures
// ---------------------------------------------------------------------------

std::vector<unsigned long> SelectSystemCaptureTargets(
    const std::vector<AudioProcess>& audio,
    const std::vector<ProcessEntry>& tree,
    const std::vector<std::wstring>& exclude,
    unsigned long self)
{
    std::map<unsigned long, const ProcessEntry*> byPid;
    for (const ProcessEntry& e : tree) byPid[e.pid] = &e;

    auto excluded = [&](unsigned long pid) {
        auto it = byPid.find(pid);
        if (it == byPid.end()) return false;
        for (const std::wstring& x : exclude)
            if (ExeNameMatches(it->second->exeName, x)) return true;
        return false;
    };

    // True when this process or anything above it is excluded. Excluding an
    // application excludes its children, so a tree under an excluded process
    // is out even if its own name is not on the list.
    auto blocked = [&](unsigned long pid) {
        unsigned long cur = pid;
        for (int hop = 0; hop < 64 && cur != 0; ++hop)
        {
            if (excluded(cur)) return true;
            auto it = byPid.find(cur);
            if (it == byPid.end()) break;
            cur = it->second->parent;
        }
        return false;
    };

    // Everything above us, plus us. Capturing any of those takes in this
    // process, and the session would capture its own output.
    std::vector<unsigned long> ours;
    {
        unsigned long cur = self;
        for (int hop = 0; hop < 64 && cur != 0; ++hop)
        {
            ours.push_back(cur);
            auto it = byPid.find(cur);
            if (it == byPid.end()) break;
            cur = it->second->parent;
        }
    }
    auto isOurs = [&](unsigned long pid) {
        for (unsigned long p : ours) if (p == pid) return true;
        return false;
    };

    // The processes that are candidates in their own right.
    std::vector<unsigned long> playing;
    for (const AudioProcess& a : audio)
    {
        if (a.pid == 0 || isOurs(a.pid) || blocked(a.pid)) continue;
        bool dup = false;
        for (unsigned long p : playing) if (p == a.pid) dup = true;
        if (!dup) playing.push_back(a.pid);
    }

    // Drop anything already inside another candidate's tree: a capture of a
    // process takes its whole tree, so keeping both would count it twice.
    std::vector<unsigned long> out;
    for (unsigned long pid : playing)
    {
        bool covered = false;
        auto it = byPid.find(pid);
        unsigned long cur = (it == byPid.end()) ? 0 : it->second->parent;
        for (int hop = 0; hop < 64 && cur != 0 && !covered; ++hop)
        {
            for (unsigned long p : playing) if (p == cur) covered = true;
            auto pit = byPid.find(cur);
            if (pit == byPid.end()) break;
            cur = pit->second->parent;
        }
        if (!covered) out.push_back(pid);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Several application streams, mixed
//
// Three blocks are this shape. An Application block captures one program -
// every output stream belonging to its process or anything below it. An
// Application block naming more than one program does that for each. And a
// System Audio block with exclusions captures every application stream
// playing to its device except the ones it was told to leave out: PipeWire
// can capture a device's whole mix or one stream, but not a mix minus some
// of it, so it is built the other way up, one capture per stream, which also
// means FastRoute is never in the mix and there is no feedback path at all.
//
// What differs between them is only which streams to want, which is Targets
// below; opening them off the audio thread, summing them and dropping the
// ones that have gone is the same job.
//
// The Windows build rescanned every half second. Here the set is worked out
// again whenever the PipeWire graph changes, so a program that starts playing
// joins the mix as soon as its stream exists.
// ---------------------------------------------------------------------------
namespace {

class MixedCapture : public CaptureSource
{
public:
    enum class Mode { Tree, Names, System };

    // A System Audio block: everything playing to one device, less the
    // applications named.
    MixedCapture(std::wstring endpointId, std::vector<std::wstring> exclude, int rate)
        : CaptureSource(rate), m_mode(Mode::System), m_endpointId(std::move(endpointId)),
          m_exclude(std::move(exclude)) {}

    // An Application block naming several programs.
    MixedCapture(std::vector<std::wstring> include, int rate)
        : CaptureSource(rate), m_mode(Mode::Names), m_include(std::move(include)) {}

    // One process and its children.
    MixedCapture(unsigned long pid, int rate)
        : CaptureSource(rate), m_mode(Mode::Tree), m_pid(pid) {}

    ~MixedCapture() override { Stop(); }

    bool Start(std::wstring* err) override
    {
        if (m_mode == Mode::System && m_exclude.empty())
        {
            m_single = MakeLoopbackCapture(m_endpointId, m_rate);
            return m_single->Start(err);
        }
        if (!frpw::Ensure(err)) return false;

        m_stop = false;
        m_dirty = false;
        m_sub = frpw::Subscribe([this] {
            std::lock_guard<std::mutex> g(m_wakeLock);
            m_dirty = true;
            m_wake.notify_one();
        });
        Rescan();                       // so the first pull already has audio
        m_thread = std::thread([this] { ScanLoop(); });
        return true;
    }

    void Stop() override
    {
        if (m_sub) { frpw::Unsubscribe(m_sub); m_sub = 0; }
        {
            std::lock_guard<std::mutex> g(m_wakeLock);
            m_stop = true;
            m_wake.notify_one();
        }
        if (m_thread.joinable()) m_thread.join();

        std::vector<Child> dying;
        {
            std::lock_guard<std::mutex> g(m_childLock);
            dying.swap(m_children);
        }
        dying.clear();
        m_single.reset();
    }

    size_t Read(float* dst, size_t frames) override
    {
        if (m_single) return m_single->Read(dst, frames);

        const size_t samples = frames * kChannels;
        std::fill(dst, dst + samples, 0.0f);

        std::lock_guard<std::mutex> g(m_childLock);
        if (m_children.empty()) return frames;
        if (m_mix.size() < samples) m_mix.resize(samples);

        for (Child& c : m_children)
        {
            c.cap->Read(m_mix.data(), frames);
            for (size_t i = 0; i < samples; ++i) dst[i] += m_mix[i];
        }
        return frames;
    }

    size_t Backlog() override
    {
        if (m_single) return m_single->Backlog();
        std::lock_guard<std::mutex> g(m_childLock);
        size_t worst = 0;
        for (Child& c : m_children) worst = (std::max)(worst, c.cap->Backlog());
        return worst;
    }

    unsigned PacketFrames() const override
    {
        if (m_single) return m_single->PacketFrames();
        std::lock_guard<std::mutex> g(m_childLock);
        unsigned worst = 0;
        for (const Child& c : m_children) worst = (std::max)(worst, c.cap->PacketFrames());
        return worst;
    }

    unsigned Glitches() const override
    {
        if (m_single) return m_single->Glitches();
        std::lock_guard<std::mutex> g(m_childLock);
        unsigned n = 0;
        for (const Child& c : m_children) n += c.cap->Glitches();
        return n;
    }

    unsigned long long FramesIn() const override
    {
        if (m_single) return m_single->FramesIn();
        std::lock_guard<std::mutex> g(m_childLock);
        unsigned long long n = 0;
        for (const Child& c : m_children) n += c.cap->FramesIn();
        return n;
    }

    unsigned long long FramesOut() const override
    {
        if (m_single) return m_single->FramesOut();
        std::lock_guard<std::mutex> g(m_childLock);
        unsigned long long n = 0;
        for (const Child& c : m_children) n += c.cap->FramesOut();
        return n;
    }

    double Ratio() const override
    {
        if (m_single) return m_single->Ratio();
        std::lock_guard<std::mutex> g(m_childLock);
        double worst = 1.0;
        for (const Child& c : m_children)
            if (c.cap->Ratio() > worst) worst = c.cap->Ratio();
        return worst;
    }

    void Resync() override
    {
        if (m_single) { m_single->Resync(); return; }
        std::lock_guard<std::mutex> g(m_childLock);
        for (Child& c : m_children) c.cap->Resync();
    }

private:
    struct Child
    {
        uint32_t nodeId = 0;
        uint64_t serial = 0;
        std::unique_ptr<CaptureSource> cap;
    };

    void ScanLoop()
    {
        std::unique_lock<std::mutex> lk(m_wakeLock);
        while (!m_stop)
        {
            // A change in the graph is what wakes it. The timeout is for the
            // one thing PipeWire does not announce: a process being started
            // below one already captured, whose stream was already there.
            m_wake.wait_for(lk, std::chrono::milliseconds(kSafetyRescanMs),
                            [this] { return m_stop || m_dirty; });
            if (m_stop) break;
            // A new stream arrives as a burst of events - node, ports,
            // links, client - and is only worth looking at once it is all
            // there.
            lk.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(kSettleMs));
            lk.lock();
            if (m_stop) break;
            m_dirty = false;
            lk.unlock();
            Rescan();
            lk.lock();
        }
    }

    void Rescan()
    {
        const std::vector<frpw::Node> want = Targets();

        std::vector<std::pair<uint32_t, uint64_t>> have;
        {
            std::lock_guard<std::mutex> g(m_childLock);
            for (const Child& c : m_children) have.push_back({ c.nodeId, c.serial });
        }

        // Opening a stream takes the PipeWire lock, so it happens with no lock
        // of ours held: Read() runs on the audio clock and must not wait for it.
        std::vector<Child> added;
        for (const frpw::Node& n : want)
        {
            bool known = false;
            for (const auto& h : have) if (h.first == n.id && h.second == n.serial) known = true;
            if (known) continue;

            Child c;
            c.nodeId = n.id;
            c.serial = n.serial;
            c.cap = MakeNodeCapture(n.serial, m_rate);
            std::wstring err;
            if (c.cap && c.cap->Start(&err)) added.push_back(std::move(c));
            // A stream that refuses to be captured is not worth a message on
            // every change; it simply is not in the mix.
        }

        std::vector<Child> dying;
        {
            std::lock_guard<std::mutex> g(m_childLock);
            for (size_t i = m_children.size(); i-- > 0; )
            {
                bool keep = false;
                for (const frpw::Node& w : want)
                    if (w.id == m_children[i].nodeId && w.serial == m_children[i].serial)
                        keep = true;
                if (keep) continue;
                dying.push_back(std::move(m_children[i]));
                m_children.erase(m_children.begin() + (ptrdiff_t)i);
            }
            for (Child& c : added)
            {
                // A late arrival starts at the cushion like everything else.
                c.cap->Resync();
                m_children.push_back(std::move(c));
            }
        }
        dying.clear();   // closes their streams, outside the lock
    }

    // Which application streams to be capturing right now. Runs with no lock
    // held, because working it out means reading the process table.
    std::vector<frpw::Node> Targets()
    {
        std::vector<frpw::Node> out;
        const std::vector<frpw::Node> nodes = frpw::Nodes();
        const std::vector<ProcessEntry> tree = EnumProcessTree();
        const std::vector<unsigned long> ours = SelfAndAbove(tree);
        auto isOurs = [&](unsigned long pid) {
            for (unsigned long p : ours) if (p == pid) return true;
            return false;
        };

        if (m_mode == Mode::Tree)
        {
            for (const frpw::Node& n : nodes)
                if (IsAppOutputStream(n) && n.pid && !isOurs(n.pid) &&
                    PidInTree(tree, m_pid, n.pid))
                    out.push_back(n);
            return out;
        }

        if (m_mode == Mode::Names)
        {
            // Each named program's whole process tree, found the way a single
            // application block finds it; and any stream that answers to the
            // name itself, which is how a program under Wine or in a sandbox
            // is found when its process does not go by that name.
            std::vector<AudioProcess> audio;
            for (const frpw::Node& n : nodes)
                if (IsAppOutputStream(n) && n.pid)
                {
                    AudioProcess ap;
                    ap.pid = n.pid;
                    audio.push_back(ap);
                }
            std::vector<unsigned long> roots;
            for (const std::wstring& name : m_include)
            {
                const unsigned long root = SelectAppCaptureTarget(tree, audio, name);
                if (root && !isOurs(root)) roots.push_back(root);
            }
            for (const frpw::Node& n : nodes)
            {
                if (!IsAppOutputStream(n) || (n.pid && isOurs(n.pid))) continue;
                bool want = false;
                for (unsigned long r : roots)
                    if (n.pid && PidInTree(tree, r, n.pid)) { want = true; break; }
                for (size_t i = 0; !want && i < m_include.size(); ++i)
                    if (NodeMatchesName(n, m_include[i])) want = true;
                if (want) out.push_back(n);
            }
            return out;
        }

        // A System Audio block: only what is playing to this block's own
        // device. Taking every application on the machine would pull in the
        // ones on other devices, which were never part of this device's mix.
        const std::string sinkName = ResolveEndpoint(m_endpointId, true);
        frpw::Node sink;
        if (sinkName.empty() || !frpw::FindNodeByName(sinkName, &sink)) return out;
        const std::vector<frpw::Link> links = frpw::Links();

        std::vector<frpw::Node> playing;
        std::vector<AudioProcess> audio;
        for (const frpw::Node& n : nodes)
        {
            if (!IsAppOutputStream(n)) continue;
            bool on = false;
            for (const frpw::Link& l : links)
                if (l.outNode == n.id && l.inNode == sink.id) { on = true; break; }
            if (!on) continue;
            playing.push_back(n);
            if (n.pid)
            {
                AudioProcess ap;
                ap.pid = n.pid;
                ap.exeName = StreamExeName(n);
                audio.push_back(ap);
            }
        }

        // The process trees that may be captured, decided the way the Windows
        // build decided them; a stream is wanted when its process is in one.
        const std::vector<unsigned long> roots =
            SelectSystemCaptureTargets(audio, tree, m_exclude, (unsigned long)getpid());
        for (const frpw::Node& n : playing)
        {
            bool excluded = false;
            for (const std::wstring& x : m_exclude)
                if (NodeMatchesName(n, x)) { excluded = true; break; }
            if (excluded) continue;
            if (!n.pid) { out.push_back(n); continue; }
            for (unsigned long r : roots)
                if (PidInTree(tree, r, n.pid)) { out.push_back(n); break; }
        }
        return out;
    }

    static const int kSafetyRescanMs = 2000;
    static const int kSettleMs = 30;

    const Mode m_mode;
    std::wstring m_endpointId;
    std::vector<std::wstring> m_exclude;
    std::vector<std::wstring> m_include;
    unsigned long m_pid = 0;
    std::unique_ptr<CaptureSource> m_single;   // the no-exclusions path

    std::vector<Child> m_children;
    mutable std::mutex m_childLock;
    std::vector<float> m_mix;

    int m_sub = 0;
    std::mutex m_wakeLock;
    std::condition_variable m_wake;
    bool m_dirty = false;
};

}   // namespace

std::unique_ptr<CaptureSource> MakeProcessLoopback(unsigned long pid, int rate)
{
    return std::unique_ptr<CaptureSource>(new MixedCapture(pid, rate));
}

std::unique_ptr<CaptureSource> MakeSystemCapture(const std::wstring& endpointId,
                                                 const std::vector<std::wstring>& exclude,
                                                 int rate)
{
    return std::unique_ptr<CaptureSource>(new MixedCapture(endpointId, exclude, rate));
}

std::unique_ptr<CaptureSource> MakeMultiAppCapture(const std::vector<std::wstring>& names,
                                                   int rate)
{
    return std::unique_ptr<CaptureSource>(new MixedCapture(names, rate));
}
