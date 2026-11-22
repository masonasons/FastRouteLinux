#pragma once
// ---------------------------------------------------------------------------
// The one connection to PipeWire
//
// Everything in the audio layer that talks to PipeWire shares this: one
// pw_thread_loop, one context, one core and one registry for the whole
// process. The registry is watched for as long as the process lives, and what
// it says is kept in a cache - every node, port, link and client, with the
// properties that matter here - so that enumerating devices or working out
// which application is playing where is a lookup rather than a round trip.
//
// The cache has its own lock, separate from the loop's, so any thread can
// read it without stalling PipeWire's own thread and without ever being
// stalled by it for longer than a copy.
//
// Anything that creates or destroys a PipeWire object (a stream, a proxy)
// must hold the loop lock, frpw::Lock, while it does.
// ---------------------------------------------------------------------------
#include <pipewire/pipewire.h>
#include <spa/pod/builder.h>

#include <string>
#include <vector>
#include <functional>
#include <cstdint>
#include <atomic>
#include <mutex>

namespace frpw {

// Starts PipeWire on first use: pw_init, the thread loop, the connection and
// the registry, then waits until the registry has been read through once, so
// the first lookup after this already sees the whole graph. False, with a
// message fit to show, when there is no PipeWire to connect to. Cheap once it
// has succeeded; safe to call from any thread except PipeWire's own.
bool Ensure(std::wstring* err = nullptr);
// Tears the connection down. Only for the very end of the process.
void Shutdown();

// True once Ensure has succeeded. Never blocks, so an audio thread may ask.
bool Ready();

pw_thread_loop* Loop();
pw_core* Core();
pw_registry* Registry();

// The loop lock. Recursive, so it may be taken on PipeWire's thread too.
class Lock
{
public:
    Lock();
    ~Lock();
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
};

// Waits for PipeWire to answer everything already sent to it, so that what
// this process just created or destroyed is reflected in the cache. Not on
// PipeWire's own thread, and not with the loop lock held.
void Roundtrip(int timeoutMs = 2000);

// Waits on the loop for at most `ms`, with the loop lock held. Any
// pw_thread_loop_signal wakes it. For handshakes with a stream's state.
void TimedWait(int ms);

// Our own client id in the graph, or 0 before it is known.
uint32_t OwnClientId();

// ---------------------------------------------------------------------------
// The cache
// ---------------------------------------------------------------------------
struct Node
{
    uint32_t id = 0;
    uint64_t serial = 0;
    uint32_t clientId = 0;
    std::string name;           // node.name
    std::string description;    // node.description
    std::string nick;           // node.nick
    std::string mediaClass;     // media.class
    std::string mediaName;      // media.name
    std::string appName;        // application.name, the node's or else its client's
    std::string appBinary;      // application.process.binary, likewise
    unsigned long pid = 0;      // application.process.id, likewise, or the client's socket pid
    std::string targetObject;   // target.object, if it asked for one
    // FastRoute's own: a stream one of our sessions opened (fastroute.session)
    // or a virtual device we made (fastroute.virtual, whose value is the
    // owning device's node name).
    bool fastrouteStream = false;
    std::string virtualOwner;
    std::string virtualKind;    // fastroute.virtual.kind
    int  channels = 0;          // audio.channels, or from the format
    int  rate = 0;              // from the node's format, 0 when unknown
    bool linger = false;        // object.linger
};

struct Port
{
    uint32_t id = 0;
    uint32_t nodeId = 0;
    bool     output = false;    // direction out
    bool     monitor = false;   // port.monitor
    std::string name;           // port.name, "monitor_FL"
    std::string channel;        // audio.channel, "FL"
};

struct Link
{
    uint32_t id = 0;
    uint32_t outNode = 0, outPort = 0;
    uint32_t inNode = 0, inPort = 0;
};

std::vector<Node> Nodes();
std::vector<Port> Ports();
std::vector<Link> Links();
bool FindNodeByName(const std::string& name, Node* out);
bool FindNodeById(uint32_t id, Node* out);

// From the "default" metadata: the node.name of the default sink and source,
// empty while unknown.
std::string DefaultSinkName();
std::string DefaultSourceName();
// clock.rate from the "settings" metadata: what the graph runs at when nothing
// asks for anything else. 0 while unknown.
int GraphRate();

// Calls `fn` on PipeWire's thread every time the graph changes - a node,
// port, link or client coming, going or changing its properties. Keep it to
// setting a flag: the loop lock is held. Returns a token for Unsubscribe,
// which does not return while the callback is running.
int  Subscribe(std::function<void()> fn);
void Unsubscribe(int token);

// ---------------------------------------------------------------------------
// Stream helpers
// ---------------------------------------------------------------------------

// The F32 interleaved format every FastRoute stream asks for, so that
// PipeWire's own converter does whatever channel mapping and rate conversion
// the other end needs.
const spa_pod* BuildFormat(spa_pod_builder* b, int rate, int channels);

// The PipeWire buffer size FastRoute asks for at `rate`: 512 frames at 48 kHz
// (about 10 ms, the WASAPI period the latency budget in audio.h was written
// around), scaled for other rates and kept a power of two.
int QuantumFor(int rate);

// Properties every stream FastRoute opens carries: the tag that keeps our own
// output out of every capture, the latency request, and the rate. The caller
// adds media.class / targets and passes them to pw_stream_new, which takes
// ownership.
pw_properties* StreamProps(const char* nodeName, const char* mediaType,
                           const char* category, int rate);

// One pw_stream with its listener, for the classes that own one. Open()
// creates and connects it and waits, for at most `waitMs`, until it is past
// connecting - linked and negotiated, or failed. The callbacks are virtual;
// a derived class must Close() in its own destructor, before it stops being
// the object the stream is calling into.
class Stream
{
public:
    virtual ~Stream() { Close(); }

    bool Open(pw_direction dir, pw_properties* props, int rate, uint32_t flags,
              int waitMs, std::wstring* err);
    void Close();
    pw_stream* Get() const { return m_stream; }
    pw_stream_state State() const { return (pw_stream_state)m_state.load(); }
    // What PipeWire said when the stream failed, if it did.
    std::string Error();

protected:
    // On the data thread with PW_STREAM_FLAG_RT_PROCESS, otherwise on the loop.
    virtual void OnProcess() = 0;
    // On the loop thread, with the loop lock held.
    virtual void OnState(pw_stream_state now) { (void)now; }
    virtual void OnDrained() {}

private:
    static void ProcessCb(void* data);
    static void StateCb(void* data, pw_stream_state old, pw_stream_state now,
                        const char* error);
    static void DrainedCb(void* data);

    pw_stream* m_stream = nullptr;
    spa_hook   m_listener;
    std::atomic<int> m_state{ PW_STREAM_STATE_UNCONNECTED };
    std::mutex m_errLock;
    std::string m_error;
};

// UTF-8 helpers for property values.
std::string NodeSerialText(const Node& n);

// "fastroute.discord-mix" style: lower case letters, digits, '-' and '_',
// with anything else turned into '-', no runs and no ends of '-'.
std::string SanitizeNodeName(const std::string& s);

}   // namespace frpw
