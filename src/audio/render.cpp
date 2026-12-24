#include "backend.h"
#include "util.h"

#include <cmath>
#include <list>
#include <time.h>

// ---------------------------------------------------------------------------
// Outputs, on PipeWire
//
// A renderer is a playback stream asking for float32 stereo at the session's
// rate. PipeWire pulls: its process callback says how many frames the graph
// wants this cycle, and the renderer hands over exactly that many. The master
// renders them by calling Engine::Render directly from that callback, on
// PipeWire's realtime thread, so the whole graph runs at exactly the rate the
// device consumes and nothing is buffered between the mix and the device -
// the same arrangement as the WASAPI event, without the event.
//
// That is also why FillPolicy has nothing to do here. On WASAPI the renderer
// chose how much to keep standing in the endpoint's buffer; PipeWire asks
// for one quantum at a time and keeps the rest of the depth itself, so there
// is no fill level for us to choose.
// ---------------------------------------------------------------------------

namespace {

const uint32_t kPlaybackFlags = PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                                PW_STREAM_FLAG_RT_PROCESS;
const int kOpenWaitMs = 3000;

// The buffer to fill this cycle: how many frames, and where. Zero frames for
// a buffer there is no room in.
float* PlaybackBuffer(pw_buffer* b, uint32_t* frames)
{
    *frames = 0;
    spa_buffer* buf = b->buffer;
    if (buf->n_datas == 0 || !buf->datas[0].data) return nullptr;
    spa_data& d = buf->datas[0];
    const uint32_t stride = (uint32_t)(sizeof(float) * kChannels);
    uint32_t n = d.maxsize / stride;
    // What the graph asked for, which is one quantum. Older PipeWire does not
    // say, and then the buffer's size is the answer.
    if (b->requested && b->requested < n) n = (uint32_t)b->requested;
    *frames = n;
    return (float*)d.data;
}

void Commit(pw_buffer* b, uint32_t frames)
{
    spa_data& d = b->buffer->datas[0];
    d.chunk->offset = 0;
    d.chunk->stride = (int32_t)(sizeof(float) * kChannels);
    d.chunk->size = frames * (uint32_t)(sizeof(float) * kChannels);
}

// Frames standing between this stream and the device, at `rate`.
unsigned DelayFrames(pw_stream* s, int rate)
{
    pw_time t;
    if (pw_stream_get_time_n(s, &t, sizeof(t)) < 0) return 0;
    if (t.rate.denom == 0 || t.delay <= 0) return 0;
    const double secs = (double)t.delay * (double)t.rate.num / (double)t.rate.denom;
    return (unsigned)(secs * rate + (double)t.buffered);
}

}   // namespace

// ---------------------------------------------------------------------------
// Device renderer
// ---------------------------------------------------------------------------

struct DeviceRenderer::Sync : public frpw::Stream
{
    explicit Sync(DeviceRenderer* o) : owner(o) {}
    ~Sync() override { Close(); }

    void OnProcess() override
    {
        pw_stream* s = Get();
        pw_buffer* b = s ? pw_stream_dequeue_buffer(s) : nullptr;
        if (!b) return;
        uint32_t frames = 0;
        float* dst = PlaybackBuffer(b, &frames);
        if (dst && frames)
        {
            if (owner->m_source)
            {
                // The master clock. Rendered in blocks the graph is sized for,
                // which with any ordinary quantum is the whole lot at once.
                uint32_t done = 0;
                while (done < frames)
                {
                    uint32_t n = frames - done;
                    if (n > (uint32_t)kMaxRenderBlock) n = (uint32_t)kMaxRenderBlock;
                    owner->m_source(dst + (size_t)done * kChannels, n);
                    done += n;
                }
            }
            else
            {
                owner->m_ring.Read(dst, frames);
            }
            owner->m_periodFrames.store(frames);
            owner->m_bufferFrames.store(frames + DelayFrames(s, owner->m_rate));
        }
        Commit(b, frames);
        pw_stream_queue_buffer(s, b);
    }

    DeviceRenderer* owner;
};

bool DeviceRenderer::Start(const std::wstring& endpointId, int rate, SourceFn source,
                           std::wstring* err)
{
    // A renderer that is already running is being restarted, not started. That
    // happens when a secondary output is promoted to master - reordering the
    // blocks is enough to do it - and the old stream has to go first, or two
    // streams would be pulling from one graph.
    if (m_sync) Stop();

    if (!frpw::Ensure(err)) return false;
    if (!endpointId.empty() && !frpw::FindNodeByName(ToUtf8(endpointId), nullptr))
    {
        const std::wstring name = EndpointNameById(endpointId, true);
        if (err) *err = FormatW(L"The output device %s is not connected.",
                                name.empty() ? endpointId.c_str() : name.c_str());
        return false;
    }

    m_endpointId = endpointId;
    m_rate = rate;
    m_source = std::move(source);
    m_bufferFrames.store(0);
    m_periodFrames.store(0);
    m_ring.Clear();

    pw_properties* p = frpw::StreamProps("fastroute.output", "Audio", "Playback", rate);
    pw_properties_set(p, PW_KEY_NODE_DESCRIPTION, "FastRoute output");
    pw_properties_set(p, PW_KEY_MEDIA_NAME, "FastRoute");
    if (!endpointId.empty())
    {
        // That device and no other. A session that quietly moved to the
        // default device when its own went away would be playing into
        // somebody's screen reader.
        pw_properties_set(p, PW_KEY_TARGET_OBJECT, ToUtf8(endpointId).c_str());
        pw_properties_set(p, PW_KEY_NODE_DONT_RECONNECT, "true");
        pw_properties_set(p, "node.dont-fallback", "true");
    }

    m_sync = std::make_shared<Sync>(this);
    std::wstring why;
    if (!m_sync->Open(PW_DIRECTION_OUTPUT, p, rate, kPlaybackFlags, kOpenWaitMs, &why))
    {
        m_sync.reset();
        m_source = nullptr;
        if (err) *err = why.empty() ? L"Could not open the output device."
                                    : FormatW(L"The output device could not be opened (%s).",
                                              why.c_str());
        return false;
    }
    return true;
}

void DeviceRenderer::Stop()
{
    if (m_sync)
    {
        m_sync->Close();
        m_sync.reset();
    }
    m_source = nullptr;
}

// ---------------------------------------------------------------------------
// Virtual microphone
// ---------------------------------------------------------------------------
namespace {

class VirtualMic : public Renderer
{
public:
    VirtualMic(std::string nodeName, std::string description)
        : m_nodeName(std::move(nodeName)), m_description(std::move(description)),
          m_stream(this) {}
    ~VirtualMic() override { Stop(); }

    bool Start(const std::wstring& target, int rate, SourceFn source,
               std::wstring* err) override
    {
        (void)target;
        (void)source;
        Stop();
        if (!frpw::Ensure(err)) return false;
        if (frpw::FindNodeByName(m_nodeName, nullptr))
        {
            if (err) *err = FormatW(L"There is already a device called %hs. Give this "
                                    L"block a different device name.", m_nodeName.c_str());
            return false;
        }
        m_rate = rate;
        m_ring.reset(new Ring((size_t)RingFramesFor(rate), (size_t)MaxBacklogFor(rate),
                              (size_t)TargetBacklogFor(rate)));
        // Fed by the master's clock and drained by whoever is recording.
        m_ring->SetHoldDrift(true);

        pw_properties* p = frpw::StreamProps(m_nodeName.c_str(), "Audio", "Playback", rate);
        pw_properties_set(p, PW_KEY_MEDIA_CLASS, "Audio/Source");
        pw_properties_set(p, PW_KEY_NODE_DESCRIPTION, m_description.c_str());
        pw_properties_set(p, PW_KEY_MEDIA_NAME, m_description.c_str());
        std::wstring why;
        if (!m_stream.Open(PW_DIRECTION_OUTPUT, p, rate, kPlaybackFlags, 1000, &why))
        {
            if (err) *err = FormatW(L"The virtual microphone could not be created (%s).",
                                    why.c_str());
            return false;
        }
        return true;
    }

    void Stop() override { m_stream.Close(); }

    void Write(const float* src, size_t frames) override
    {
        if (m_ring) m_ring->Write(src, frames);
    }

    unsigned BufferFrames() const override { return m_period.load(); }
    unsigned PeriodFrames() const override { return m_period.load(); }
    bool CanClock() const override { return false; }

private:
    struct Out : public frpw::Stream
    {
        explicit Out(VirtualMic* o) : owner(o) {}
        ~Out() override { Close(); }

        void OnProcess() override
        {
            pw_stream* s = Get();
            pw_buffer* b = s ? pw_stream_dequeue_buffer(s) : nullptr;
            if (!b) return;
            uint32_t frames = 0;
            float* dst = PlaybackBuffer(b, &frames);
            if (dst && frames)
            {
                // Nobody was recording, so the ring has been overflowing at its
                // ceiling the whole time. Starting from that would be fifty
                // milliseconds late from the first word; start at the cushion.
                timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                const long long now = (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
                if (now - lastMs > 100)
                {
                    owner->m_ring->Clear();
                    owner->m_ring->PrimeSilence((size_t)PrimeFramesFor(owner->m_rate));
                }
                lastMs = now;
                owner->m_ring->Read(dst, frames);
                owner->m_period.store(frames);
            }
            Commit(b, frames);
            pw_stream_queue_buffer(s, b);
        }

        VirtualMic* owner;
        long long lastMs = 0;
    };

    std::string m_nodeName, m_description;
    int m_rate = kDefaultRate;
    std::unique_ptr<Ring> m_ring;
    std::atomic<unsigned> m_period{ 0 };
    Out m_stream;
};

}   // namespace

std::unique_ptr<Renderer> MakeVirtualMic(const std::wstring& nodeName,
                                         const std::wstring& description)
{
    return std::unique_ptr<Renderer>(new VirtualMic(ToUtf8(nodeName), ToUtf8(description)));
}

std::wstring VirtualBlockDescription(const Block& b, const std::wstring& sessionName)
{
    std::wstring d = Trim(b.virtualName);
    if (d.empty()) d = Trim(b.label);
    if (d.empty()) d = Trim(sessionName);
    if (d.empty()) d = b.typeId == BT_OUT_VMIC ? L"FastRoute Microphone" : L"FastRoute Speaker";
    return d;
}

std::wstring VirtualBlockNodeName(const Block& b, const std::wstring& sessionName)
{
    std::string base = frpw::SanitizeNodeName(ToUtf8(VirtualBlockDescription(b, sessionName)));
    if (base.empty()) base = "device";
    return FromUtf8("fastroute." + std::string(b.typeId == BT_OUT_VMIC ? "mic." : "speaker.") +
                    base);
}

// ---------------------------------------------------------------------------
// Beeps
//
// A short tone on the default output, out of band, as Beep() was on Windows.
// Each one is a transient playback stream that plays its tone, drains, and is
// then taken down by a reaper on PipeWire's own thread - a stream cannot be
// destroyed from inside its own callbacks. PlayBeep only queues a request to
// that thread, so it is safe from an audio thread: it neither blocks nor
// allocates there.
// ---------------------------------------------------------------------------
namespace {

// -12 dBFS. Loud enough to hear over a programme, quiet enough not to startle.
const float kBeepLevel = 0.251f;
const int kMaxBeeps = 4;

struct BeepArgs { int hz; int ms; };

class Beep : public frpw::Stream
{
public:
    Beep(int hz, int ms, int rate) : m_hz(hz), m_rate(rate),
        m_total((long)rate * ms / 1000), m_born(TickMs()) {}
    ~Beep() override { Close(); }

    bool finished = false;
    unsigned long long Born() const { return m_born; }

protected:
    void OnProcess() override
    {
        pw_stream* s = Get();
        pw_buffer* b = s ? pw_stream_dequeue_buffer(s) : nullptr;
        if (!b) return;
        uint32_t frames = 0;
        float* dst = PlaybackBuffer(b, &frames);
        if (dst && frames)
        {
            const long fade = m_rate / 200;         // 5 ms each end, no click
            for (uint32_t i = 0; i < frames; ++i)
            {
                float v = 0.0f;
                if (m_pos < m_total)
                {
                    float env = 1.0f;
                    if (m_pos < fade) env = (float)m_pos / (float)fade;
                    else if (m_total - m_pos < fade) env = (float)(m_total - m_pos) / (float)fade;
                    v = kBeepLevel * env * (float)std::sin(m_phase);
                    m_phase += 2.0 * M_PI * m_hz / m_rate;
                    if (m_phase > 2.0 * M_PI) m_phase -= 2.0 * M_PI;
                    ++m_pos;
                }
                dst[i * 2] = dst[i * 2 + 1] = v;
            }
        }
        Commit(b, frames);
        pw_stream_queue_buffer(s, b);
        if (m_pos >= m_total && !m_flushed)
        {
            m_flushed = true;
            pw_stream_flush(s, true);
        }
    }

    void OnDrained() override { finished = true; }
    void OnState(pw_stream_state now) override
    {
        if (now == PW_STREAM_STATE_ERROR || now == PW_STREAM_STATE_UNCONNECTED) finished = true;
    }

private:
    int m_hz, m_rate;
    long m_total, m_pos = 0;
    double m_phase = 0.0;
    bool m_flushed = false;
    unsigned long long m_born;
};

// Loop thread only.
std::list<std::unique_ptr<Beep>> g_beeps;
spa_source* g_reaper = nullptr;

void Reap(void* data, uint64_t expirations)
{
    const unsigned long long now = TickMs();
    for (auto it = g_beeps.begin(); it != g_beeps.end(); )
    {
        // Drained, or failed, or simply never got anywhere.
        if ((*it)->finished || now - (*it)->Born() > 10000) it = g_beeps.erase(it);
        else ++it;
    }
    if (!g_beeps.empty())
    {
        timespec v{ 0, 100 * 1000 * 1000 };
        pw_loop_update_timer(pw_thread_loop_get_loop(frpw::Loop()), g_reaper, &v, nullptr, false);
    }
}

int StartBeep(spa_loop* loop, bool async, uint32_t seq, const void* data, size_t size,
              void* user)
{
    const BeepArgs* a = (const BeepArgs*)data;
    if ((int)g_beeps.size() >= kMaxBeeps) return 0;
    pw_loop* l = pw_thread_loop_get_loop(frpw::Loop());
    if (!g_reaper) g_reaper = pw_loop_add_timer(l, Reap, nullptr);

    int rate = frpw::GraphRate();
    if (rate <= 0) rate = kDefaultRate;
    std::unique_ptr<Beep> beep(new Beep(a->hz, a->ms, rate));
    pw_properties* p = frpw::StreamProps("fastroute.beep", "Audio", "Playback", rate);
    pw_properties_set(p, PW_KEY_MEDIA_NAME, "FastRoute beep");
    pw_properties_set(p, PW_KEY_NODE_DESCRIPTION, "FastRoute beep");
    // For testing, a beep can be sent somewhere other than the default
    // device, which on a machine with a screen reader is the one device a
    // test should leave alone.
    if (const char* t = getenv("FASTROUTE_BEEP_TARGET"))
        pw_properties_set(p, PW_KEY_TARGET_OBJECT, t);
    // Not RT: a beep is filled on the loop thread, which is also where it is
    // drained and reaped, so nothing about it is shared across threads.
    std::wstring err;
    if (!beep->Open(PW_DIRECTION_OUTPUT, p, rate,
                    PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, 0, &err))
        return 0;
    g_beeps.push_back(std::move(beep));
    timespec v{ 0, 100 * 1000 * 1000 };
    pw_loop_update_timer(l, g_reaper, &v, nullptr, false);
    return 0;
}

}   // namespace

void PlayBeep(int hz, int ms)
{
    // Only once PipeWire is up: this may be called from an audio thread, and
    // starting PipeWire is not something to do from one. Any thread that can
    // be beeping has a session running, which started it.
    if (!frpw::Ready() || hz <= 0 || ms <= 0) return;
    pw_thread_loop* tl = frpw::Loop();
    if (ms > 2000) ms = 2000;
    BeepArgs a{ hz, ms };
    pw_loop_invoke(pw_thread_loop_get_loop(tl), StartBeep, 0, &a, sizeof(a), false, nullptr);
}
