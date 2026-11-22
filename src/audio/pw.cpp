#include "pw.h"
#include "audio.h"
#include "util.h"

#include <pipewire/extensions/metadata.h>
#include <spa/param/audio/format-utils.h>
#include <spa/pod/iter.h>
#include <spa/utils/result.h>
#include <spa/utils/keys.h>

#include <map>
#include <atomic>
#include <memory>
#include <mutex>
#include <cstring>
#include <unistd.h>

// See pw.h. Everything in here except the snapshot functions runs on
// PipeWire's own thread with the loop lock held, or takes the loop lock.

namespace frpw {

namespace {

// ---- connection ------------------------------------------------------------
std::mutex        g_initLock;
bool              g_ok = false;
bool              g_pwInit = false;
pw_thread_loop*   g_loop = nullptr;
pw_context*       g_context = nullptr;
pw_core*          g_core = nullptr;
pw_registry*      g_registry = nullptr;
spa_hook          g_coreListener;
spa_hook          g_registryListener;
int               g_pendingSeq = -1;
int               g_doneSeq = -1;
std::atomic<bool> g_broken{ false };
std::atomic<bool> g_ready{ false };

// ---- cache -----------------------------------------------------------------
// The node's own idea of who it belongs to, kept apart from the client's so
// that the two can be merged at the moment somebody asks: the client's info
// often arrives after the node's.
struct RawNode
{
    Node n;
    std::string ownAppName, ownBinary;
    unsigned long ownPid = 0;
    int fmtRate = 0, enumRate = 0, propRate = 0;
    int fmtChannels = 0, propChannels = 0;
};

struct ClientInfo
{
    std::string appName, binary;
    unsigned long pid = 0;
};

std::mutex                         g_cacheLock;
std::map<uint32_t, RawNode>        g_nodes;
std::map<uint32_t, ClientInfo>     g_clients;
std::map<uint32_t, Port>           g_ports;
std::map<uint32_t, Link>           g_links;
std::string                        g_defaultSink, g_defaultSource;
int                                g_graphRate = 0;
uint32_t                           g_ownClient = 0;

// ---- subscribers -----------------------------------------------------------
std::mutex                                 g_subLock;
std::map<int, std::function<void()>>       g_subs;
int                                        g_nextSub = 1;

void Notify()
{
    std::lock_guard<std::mutex> g(g_subLock);
    for (auto& kv : g_subs) kv.second();
}

// ---- bound proxies ---------------------------------------------------------
// Nodes and clients are bound so that their full properties arrive (a
// global's own properties are only a subset - a stream's process id, for one,
// is not among them), and the two metadata objects so that the default
// devices and the graph rate can be followed.
enum class Kind { Node, Client, Metadata };

struct Bound
{
    uint32_t id = 0;
    Kind kind = Kind::Node;
    std::string metaName;
    pw_proxy* proxy = nullptr;
    spa_hook objListener;
    spa_hook proxyListener;
};

std::map<uint32_t, std::unique_ptr<Bound>> g_bound;   // loop thread only

const char* Get(const spa_dict* d, const char* key)
{
    return d ? spa_dict_lookup(d, key) : nullptr;
}

std::string Str(const spa_dict* d, const char* key)
{
    const char* v = Get(d, key);
    return v ? std::string(v) : std::string();
}

unsigned long ULong(const spa_dict* d, const char* key)
{
    const char* v = Get(d, key);
    return v ? strtoul(v, nullptr, 10) : 0;
}

bool Bool(const spa_dict* d, const char* key)
{
    const char* v = Get(d, key);
    return v && (strcmp(v, "true") == 0 || strcmp(v, "1") == 0);
}

void ApplyNodeProps(RawNode& r, const spa_dict* p)
{
    Node& n = r.n;
    auto set = [&](std::string& dst, const char* key) {
        const char* v = Get(p, key);
        if (v) dst = v;
    };
    set(n.name, PW_KEY_NODE_NAME);
    set(n.description, PW_KEY_NODE_DESCRIPTION);
    set(n.nick, PW_KEY_NODE_NICK);
    set(n.mediaClass, PW_KEY_MEDIA_CLASS);
    set(n.mediaName, PW_KEY_MEDIA_NAME);
    set(n.targetObject, PW_KEY_TARGET_OBJECT);
    set(r.ownAppName, PW_KEY_APP_NAME);
    set(r.ownBinary, PW_KEY_APP_PROCESS_BINARY);
    set(n.virtualOwner, "fastroute.virtual");
    set(n.virtualKind, "fastroute.virtual.kind");
    if (Get(p, PW_KEY_APP_PROCESS_ID)) r.ownPid = ULong(p, PW_KEY_APP_PROCESS_ID);
    if (Get(p, PW_KEY_OBJECT_SERIAL)) n.serial = strtoull(Get(p, PW_KEY_OBJECT_SERIAL), nullptr, 10);
    if (Get(p, PW_KEY_CLIENT_ID)) n.clientId = (uint32_t)ULong(p, PW_KEY_CLIENT_ID);
    if (Get(p, "fastroute.session")) n.fastrouteStream = true;
    if (Get(p, PW_KEY_OBJECT_LINGER)) n.linger = Bool(p, PW_KEY_OBJECT_LINGER);
    if (Get(p, PW_KEY_AUDIO_CHANNELS)) r.propChannels = (int)ULong(p, PW_KEY_AUDIO_CHANNELS);
    if (Get(p, PW_KEY_AUDIO_RATE)) r.propRate = (int)ULong(p, PW_KEY_AUDIO_RATE);
}

// The first value of an int property in a format, which for a choice is its
// default: what the node would pick if nobody asked for anything.
bool FormatInt(const spa_pod* param, uint32_t key, int* out)
{
    const spa_pod_prop* prop = spa_pod_find_prop(param, nullptr, key);
    if (!prop) return false;
    uint32_t n = 0, choice = 0;
    const spa_pod* v = spa_pod_get_values(&prop->value, &n, &choice);
    if (!v || n == 0 || v->type != SPA_TYPE_Int) return false;
    *out = SPA_POD_VALUE(spa_pod_int, v);
    return true;
}

// ---- node ------------------------------------------------------------------
void NodeInfo(void* data, const pw_node_info* info)
{
    Bound* b = (Bound*)data;
    if (!info || !(info->change_mask & PW_NODE_CHANGE_MASK_PROPS)) return;
    {
        std::lock_guard<std::mutex> g(g_cacheLock);
        auto it = g_nodes.find(b->id);
        if (it == g_nodes.end()) return;
        ApplyNodeProps(it->second, info->props);
    }
    Notify();
}

void NodeParam(void* data, int seq, uint32_t id, uint32_t index, uint32_t next,
               const spa_pod* param)
{
    Bound* b = (Bound*)data;
    if (!param || !spa_pod_is_object_type(param, SPA_TYPE_OBJECT_Format)) return;
    uint32_t mtype = 0, msub = 0;
    if (spa_format_parse(param, &mtype, &msub) < 0) return;
    if (mtype != SPA_MEDIA_TYPE_audio || msub != SPA_MEDIA_SUBTYPE_raw) return;

    int rate = 0, ch = 0;
    FormatInt(param, SPA_FORMAT_AUDIO_rate, &rate);
    FormatInt(param, SPA_FORMAT_AUDIO_channels, &ch);
    std::lock_guard<std::mutex> g(g_cacheLock);
    auto it = g_nodes.find(b->id);
    if (it == g_nodes.end()) return;
    if (id == SPA_PARAM_Format) { if (rate) it->second.fmtRate = rate; if (ch) it->second.fmtChannels = ch; }
    else if (id == SPA_PARAM_EnumFormat && rate && !it->second.enumRate) it->second.enumRate = rate;
}

const pw_node_events kNodeEvents = []{
    pw_node_events e{};
    e.version = PW_VERSION_NODE_EVENTS;
    e.info = NodeInfo;
    e.param = NodeParam;
    return e;
}();

// ---- client ----------------------------------------------------------------
void ClientInfoEvt(void* data, const pw_client_info* info)
{
    Bound* b = (Bound*)data;
    if (!info || !(info->change_mask & PW_CLIENT_CHANGE_MASK_PROPS)) return;
    {
        std::lock_guard<std::mutex> g(g_cacheLock);
        ClientInfo& c = g_clients[b->id];
        const spa_dict* p = info->props;
        if (Get(p, PW_KEY_APP_NAME)) c.appName = Str(p, PW_KEY_APP_NAME);
        if (Get(p, PW_KEY_APP_PROCESS_BINARY)) c.binary = Str(p, PW_KEY_APP_PROCESS_BINARY);
        // The process id a client says it has, and failing that the one the
        // socket says it has, which a sandboxed client cannot choose.
        if (Get(p, PW_KEY_APP_PROCESS_ID)) c.pid = ULong(p, PW_KEY_APP_PROCESS_ID);
        else if (Get(p, PW_KEY_SEC_PID)) c.pid = ULong(p, PW_KEY_SEC_PID);
    }
    Notify();
}

const pw_client_events kClientEvents = []{
    pw_client_events e{};
    e.version = PW_VERSION_CLIENT_EVENTS;
    e.info = ClientInfoEvt;
    return e;
}();

// ---- metadata --------------------------------------------------------------
// The default metadata holds {"name":"alsa_output..."}. Enough of a reader for
// that one shape, which is all that is ever written there.
std::string JsonName(const char* v)
{
    if (!v) return std::string();
    const char* k = strstr(v, "\"name\"");
    if (!k) return std::string();
    const char* q = strchr(k + 6, '"');
    if (!q) return std::string();
    std::string out;
    for (const char* p = q + 1; *p && *p != '"'; ++p)
    {
        if (*p == '\\' && p[1]) ++p;
        out += *p;
    }
    return out;
}

int MetaProperty(void* data, uint32_t subject, const char* key, const char* type,
                 const char* value)
{
    Bound* b = (Bound*)data;
    if (subject != PW_ID_CORE) return 0;
    bool changed = false;
    {
        std::lock_guard<std::mutex> g(g_cacheLock);
        if (b->metaName == "default")
        {
            if (!key) { g_defaultSink.clear(); g_defaultSource.clear(); changed = true; }
            else if (strcmp(key, "default.audio.sink") == 0)
            { g_defaultSink = JsonName(value); changed = true; }
            else if (strcmp(key, "default.audio.source") == 0)
            { g_defaultSource = JsonName(value); changed = true; }
        }
        else if (b->metaName == "settings" && key && strcmp(key, "clock.rate") == 0)
        {
            g_graphRate = value ? atoi(value) : 0;
        }
    }
    if (changed) Notify();
    return 0;
}

const pw_metadata_events kMetaEvents = []{
    pw_metadata_events e{};
    e.version = PW_VERSION_METADATA_EVENTS;
    e.property = MetaProperty;
    return e;
}();

// ---- registry --------------------------------------------------------------
void ProxyRemoved(void* data)
{
    Bound* b = (Bound*)data;
    spa_hook_remove(&b->objListener);
}

void ProxyDestroy(void* data)
{
    Bound* b = (Bound*)data;
    spa_hook_remove(&b->proxyListener);
    b->proxy = nullptr;
}

const pw_proxy_events kProxyEvents = []{
    pw_proxy_events e{};
    e.version = PW_VERSION_PROXY_EVENTS;
    e.removed = ProxyRemoved;
    e.destroy = ProxyDestroy;
    return e;
}();

void Bind(uint32_t id, Kind kind, const char* type, uint32_t version,
          const std::string& metaName = std::string())
{
    std::unique_ptr<Bound> b(new Bound());
    b->id = id;
    b->kind = kind;
    b->metaName = metaName;
    b->proxy = (pw_proxy*)pw_registry_bind(g_registry, id, type, version, 0);
    if (!b->proxy) return;
    pw_proxy_add_listener(b->proxy, &b->proxyListener, &kProxyEvents, b.get());
    switch (kind)
    {
    case Kind::Node:
        pw_node_add_listener((pw_node*)b->proxy, &b->objListener, &kNodeEvents, b.get());
        break;
    case Kind::Client:
        pw_client_add_listener((pw_client*)b->proxy, &b->objListener, &kClientEvents, b.get());
        break;
    case Kind::Metadata:
        pw_metadata_add_listener((pw_metadata*)b->proxy, &b->objListener, &kMetaEvents, b.get());
        break;
    }
    g_bound[id] = std::move(b);
}

void Unbind(uint32_t id)
{
    auto it = g_bound.find(id);
    if (it == g_bound.end()) return;
    if (it->second->proxy) pw_proxy_destroy(it->second->proxy);
    g_bound.erase(it);
}

void RegistryGlobal(void* data, uint32_t id, uint32_t permissions, const char* type,
                    uint32_t version, const spa_dict* props)
{
    if (strcmp(type, PW_TYPE_INTERFACE_Node) == 0)
    {
        const std::string cls = Str(props, PW_KEY_MEDIA_CLASS);
        {
            std::lock_guard<std::mutex> g(g_cacheLock);
            RawNode& r = g_nodes[id];
            r.n.id = id;
            ApplyNodeProps(r, props);
        }
        Bind(id, Kind::Node, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE);
        // A device's rate is in its format, and is only worth asking for on
        // the devices: every stream's is whatever its own client asked for.
        if (cls.rfind("Audio/Sink", 0) == 0 || cls.rfind("Audio/Source", 0) == 0 ||
            cls == "Audio/Duplex")
        {
            auto it = g_bound.find(id);
            if (it != g_bound.end() && it->second->proxy)
            {
                uint32_t ids[2] = { SPA_PARAM_EnumFormat, SPA_PARAM_Format };
                pw_node_subscribe_params((pw_node*)it->second->proxy, ids, 2);
            }
        }
    }
    else if (strcmp(type, PW_TYPE_INTERFACE_Client) == 0)
    {
        {
            std::lock_guard<std::mutex> g(g_cacheLock);
            g_clients[id];
        }
        Bind(id, Kind::Client, PW_TYPE_INTERFACE_Client, PW_VERSION_CLIENT);
    }
    else if (strcmp(type, PW_TYPE_INTERFACE_Port) == 0)
    {
        Port p;
        p.id = id;
        p.nodeId = (uint32_t)ULong(props, PW_KEY_NODE_ID);
        p.output = Str(props, PW_KEY_PORT_DIRECTION) == "out";
        p.monitor = Bool(props, PW_KEY_PORT_MONITOR);
        p.name = Str(props, PW_KEY_PORT_NAME);
        p.channel = Str(props, PW_KEY_AUDIO_CHANNEL);
        std::lock_guard<std::mutex> g(g_cacheLock);
        g_ports[id] = p;
    }
    else if (strcmp(type, PW_TYPE_INTERFACE_Link) == 0)
    {
        Link l;
        l.id = id;
        l.outNode = (uint32_t)ULong(props, PW_KEY_LINK_OUTPUT_NODE);
        l.outPort = (uint32_t)ULong(props, PW_KEY_LINK_OUTPUT_PORT);
        l.inNode  = (uint32_t)ULong(props, PW_KEY_LINK_INPUT_NODE);
        l.inPort  = (uint32_t)ULong(props, PW_KEY_LINK_INPUT_PORT);
        std::lock_guard<std::mutex> g(g_cacheLock);
        g_links[id] = l;
    }
    else if (strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0)
    {
        const std::string name = Str(props, PW_KEY_METADATA_NAME);
        if (name == "default" || name == "settings")
            Bind(id, Kind::Metadata, PW_TYPE_INTERFACE_Metadata, PW_VERSION_METADATA, name);
        return;
    }
    else return;

    Notify();
}

void RegistryGlobalRemove(void* data, uint32_t id)
{
    Unbind(id);
    {
        std::lock_guard<std::mutex> g(g_cacheLock);
        g_nodes.erase(id);
        g_clients.erase(id);
        g_ports.erase(id);
        g_links.erase(id);
    }
    Notify();
}

const pw_registry_events kRegistryEvents = []{
    pw_registry_events e{};
    e.version = PW_VERSION_REGISTRY_EVENTS;
    e.global = RegistryGlobal;
    e.global_remove = RegistryGlobalRemove;
    return e;
}();

// ---- core ------------------------------------------------------------------
void CoreDone(void* data, uint32_t id, int seq)
{
    if (id != PW_ID_CORE) return;
    g_doneSeq = seq;
    pw_thread_loop_signal(g_loop, false);
}

void CoreError(void* data, uint32_t id, int seq, int res, const char* message)
{
    // A broken connection is the only error that is ours to deal with here;
    // the rest belong to a proxy, and the stream or object it was for hears
    // about it through its own listener.
    if (id == PW_ID_CORE && res == -EPIPE)
    {
        g_broken = true;
        LogError(L"The connection to PipeWire was lost.");
        pw_thread_loop_signal(g_loop, false);
    }
}

const pw_core_events kCoreEvents = []{
    pw_core_events e{};
    e.version = PW_VERSION_CORE_EVENTS;
    e.done = CoreDone;
    e.error = CoreError;
    return e;
}();

}   // namespace

// ---------------------------------------------------------------------------

bool Ensure(std::wstring* err)
{
    // Lock-free once it is up, because the loop thread itself asks (a stream
    // opened there goes through here) and must never wait on whoever is
    // waiting on it.
    if (g_ready.load() && !g_broken) return true;
    std::lock_guard<std::mutex> g(g_initLock);
    if (g_ok && !g_broken) return true;
    if (g_ok && g_broken)
    {
        if (err) *err = L"The connection to PipeWire was lost. Restart FastRoute.";
        return false;
    }

    if (!g_pwInit) { pw_init(nullptr, nullptr); g_pwInit = true; }

    g_loop = pw_thread_loop_new("fastroute-pw", nullptr);
    if (!g_loop)
    {
        if (err) *err = L"Could not start PipeWire's event loop.";
        return false;
    }
    g_context = pw_context_new(pw_thread_loop_get_loop(g_loop),
                               pw_properties_new(PW_KEY_APP_NAME, "FastRoute",
                                                 PW_KEY_APP_ID, "fastroute",
                                                 nullptr),
                               0);
    if (!g_context || pw_thread_loop_start(g_loop) < 0)
    {
        if (g_context) pw_context_destroy(g_context);
        pw_thread_loop_destroy(g_loop);
        g_context = nullptr;
        g_loop = nullptr;
        if (err) *err = L"Could not start PipeWire.";
        return false;
    }

    pw_thread_loop_lock(g_loop);
    g_core = pw_context_connect(g_context, nullptr, 0);
    if (!g_core)
    {
        pw_thread_loop_unlock(g_loop);
        pw_thread_loop_stop(g_loop);
        pw_context_destroy(g_context);
        pw_thread_loop_destroy(g_loop);
        g_context = nullptr;
        g_loop = nullptr;
        if (err) *err = L"Could not connect to PipeWire. Is the PipeWire service running?";
        return false;
    }
    spa_zero(g_coreListener);
    pw_core_add_listener(g_core, &g_coreListener, &kCoreEvents, nullptr);
    g_registry = pw_core_get_registry(g_core, PW_VERSION_REGISTRY, 0);
    spa_zero(g_registryListener);
    pw_registry_add_listener(g_registry, &g_registryListener, &kRegistryEvents, nullptr);
    pw_thread_loop_unlock(g_loop);

    g_ok = true;
    // Once for the globals, once more for the information the binds in
    // answer to them asked for.
    Roundtrip();
    Roundtrip();

    pw_thread_loop_lock(g_loop);
    pw_client* self = pw_core_get_client(g_core);
    const uint32_t own = self ? pw_proxy_get_bound_id((pw_proxy*)self) : SPA_ID_INVALID;
    pw_thread_loop_unlock(g_loop);
    {
        std::lock_guard<std::mutex> c(g_cacheLock);
        g_ownClient = own == SPA_ID_INVALID ? 0 : own;
    }
    g_ready.store(true);
    return true;
}

void Shutdown()
{
    std::lock_guard<std::mutex> g(g_initLock);
    if (!g_ok) return;
    g_ready.store(false);
    pw_thread_loop_lock(g_loop);
    while (!g_bound.empty()) Unbind(g_bound.begin()->first);
    spa_hook_remove(&g_registryListener);
    pw_proxy_destroy((pw_proxy*)g_registry);
    spa_hook_remove(&g_coreListener);
    pw_core_disconnect(g_core);
    pw_thread_loop_unlock(g_loop);
    pw_thread_loop_stop(g_loop);
    pw_context_destroy(g_context);
    pw_thread_loop_destroy(g_loop);
    g_registry = nullptr;
    g_core = nullptr;
    g_context = nullptr;
    g_loop = nullptr;
    g_ok = false;
    std::lock_guard<std::mutex> c(g_cacheLock);
    g_nodes.clear();
    g_clients.clear();
    g_ports.clear();
    g_links.clear();
}

pw_thread_loop* Loop() { return g_loop; }
bool Ready() { return g_ready.load() && !g_broken; }
pw_core* Core() { return g_core; }
pw_registry* Registry() { return g_registry; }

Lock::Lock()  { if (g_loop) pw_thread_loop_lock(g_loop); }
Lock::~Lock() { if (g_loop) pw_thread_loop_unlock(g_loop); }

void Roundtrip(int timeoutMs)
{
    if (!g_loop || !g_core) return;
    pw_thread_loop_lock(g_loop);
    const int seq = pw_core_sync(g_core, PW_ID_CORE, 0);
    g_pendingSeq = seq;
    const unsigned long long until = TickMs() + (unsigned long long)timeoutMs;
    while (g_doneSeq < seq && !g_broken)
    {
        const unsigned long long now = TickMs();
        if (now >= until) break;
        TimedWait((int)(until - now));
    }
    pw_thread_loop_unlock(g_loop);
}

void TimedWait(int ms)
{
    if (!g_loop) return;
    struct timespec abstime;
    pw_thread_loop_get_time(g_loop, &abstime, (int64_t)ms * SPA_NSEC_PER_MSEC);
    pw_thread_loop_timed_wait_full(g_loop, &abstime);
}

uint32_t OwnClientId()
{
    std::lock_guard<std::mutex> g(g_cacheLock);
    return g_ownClient;
}

// ---------------------------------------------------------------------------

static Node Resolve(const RawNode& r)
{
    Node n = r.n;
    n.appName = r.ownAppName;
    n.appBinary = r.ownBinary;
    n.pid = r.ownPid;
    auto c = g_clients.find(n.clientId);
    if (c != g_clients.end())
    {
        if (n.appName.empty())   n.appName = c->second.appName;
        if (n.appBinary.empty()) n.appBinary = c->second.binary;
        if (!n.pid)              n.pid = c->second.pid;
    }
    n.rate = r.fmtRate ? r.fmtRate : r.propRate ? r.propRate : r.enumRate;
    n.channels = r.fmtChannels ? r.fmtChannels : r.propChannels;
    // Anything this process opened is ours whether or not it was tagged: a
    // capture must never be pointed back at our own output.
    if (n.pid == (unsigned long)getpid() && n.mediaClass.rfind("Stream/", 0) == 0)
        n.fastrouteStream = true;
    return n;
}

std::vector<Node> Nodes()
{
    std::lock_guard<std::mutex> g(g_cacheLock);
    std::vector<Node> out;
    out.reserve(g_nodes.size());
    for (auto& kv : g_nodes) out.push_back(Resolve(kv.second));
    return out;
}

std::vector<Port> Ports()
{
    std::lock_guard<std::mutex> g(g_cacheLock);
    std::vector<Port> out;
    for (auto& kv : g_ports) out.push_back(kv.second);
    return out;
}

std::vector<Link> Links()
{
    std::lock_guard<std::mutex> g(g_cacheLock);
    std::vector<Link> out;
    for (auto& kv : g_links) out.push_back(kv.second);
    return out;
}

bool FindNodeByName(const std::string& name, Node* out)
{
    std::lock_guard<std::mutex> g(g_cacheLock);
    for (auto& kv : g_nodes)
        if (kv.second.n.name == name)
        {
            if (out) *out = Resolve(kv.second);
            return true;
        }
    return false;
}

bool FindNodeById(uint32_t id, Node* out)
{
    std::lock_guard<std::mutex> g(g_cacheLock);
    auto it = g_nodes.find(id);
    if (it == g_nodes.end()) return false;
    if (out) *out = Resolve(it->second);
    return true;
}

std::string DefaultSinkName()
{
    std::lock_guard<std::mutex> g(g_cacheLock);
    return g_defaultSink;
}

std::string DefaultSourceName()
{
    std::lock_guard<std::mutex> g(g_cacheLock);
    return g_defaultSource;
}

int GraphRate()
{
    std::lock_guard<std::mutex> g(g_cacheLock);
    return g_graphRate;
}

int Subscribe(std::function<void()> fn)
{
    std::lock_guard<std::mutex> g(g_subLock);
    const int token = g_nextSub++;
    g_subs[token] = std::move(fn);
    return token;
}

void Unsubscribe(int token)
{
    std::lock_guard<std::mutex> g(g_subLock);
    g_subs.erase(token);
}

// ---------------------------------------------------------------------------

const spa_pod* BuildFormat(spa_pod_builder* b, int rate, int channels)
{
    spa_audio_info_raw info;
    spa_zero(info);
    info.format = SPA_AUDIO_FORMAT_F32;
    info.rate = (uint32_t)rate;
    info.channels = (uint32_t)channels;
    if (channels == 1) info.position[0] = SPA_AUDIO_CHANNEL_MONO;
    else
    {
        info.position[0] = SPA_AUDIO_CHANNEL_FL;
        info.position[1] = SPA_AUDIO_CHANNEL_FR;
    }
    return spa_format_audio_raw_build(b, SPA_PARAM_EnumFormat, &info);
}

static std::atomic<int> g_latencyMode{ LAT_NORMAL };

int QuantumFor(int rate)
{
    static const int kCycle48k[kLatencyModeCount] = { 128, 256, 512, 1024 };
    int mode = g_latencyMode.load();
    if (mode < 0 || mode >= kLatencyModeCount) mode = LAT_NORMAL;
    const int base = kCycle48k[mode];
    const int want = rate > 0 ? (int)((long long)rate * base / 48000) : base;
    int q = 64;
    while (q * 2 <= want) q *= 2;
    return q;
}

pw_properties* StreamProps(const char* nodeName, const char* mediaType,
                           const char* category, int rate)
{
    pw_properties* p = pw_properties_new(
        PW_KEY_MEDIA_TYPE, mediaType ? mediaType : "Audio",
        PW_KEY_MEDIA_CATEGORY, category,
        PW_KEY_NODE_NAME, nodeName,
        // The tag a capture looks for to leave FastRoute's own streams out.
        "fastroute.session", "1",
        nullptr);
    pw_properties_setf(p, PW_KEY_NODE_LATENCY, "%d/%d", QuantumFor(rate), rate);
    pw_properties_set(p, PW_KEY_AUDIO_CHANNELS, "2");
    pw_properties_set(p, SPA_KEY_AUDIO_POSITION, "FL,FR");
    pw_properties_setf(p, PW_KEY_AUDIO_RATE, "%d", rate);
    return p;
}

// ---------------------------------------------------------------------------

void Stream::ProcessCb(void* data)
{
    ((Stream*)data)->OnProcess();
}

void Stream::StateCb(void* data, pw_stream_state old, pw_stream_state now, const char* error)
{
    Stream* s = (Stream*)data;
    if (now == PW_STREAM_STATE_ERROR)
    {
        std::lock_guard<std::mutex> g(s->m_errLock);
        s->m_error = error ? error : "unknown error";
    }
    s->m_state.store(now);
    s->OnState(now);
    pw_thread_loop_signal(g_loop, false);
}

void Stream::DrainedCb(void* data)
{
    ((Stream*)data)->OnDrained();
}

bool Stream::Open(pw_direction dir, pw_properties* props, int rate, uint32_t flags,
                  int waitMs, std::wstring* err)
{
    Close();
    if (!Ensure(err))
    {
        pw_properties_free(props);
        return false;
    }

    static const pw_stream_events events = []{
        pw_stream_events e{};
        e.version = PW_VERSION_STREAM_EVENTS;
        e.process = &Stream::ProcessCb;
        e.state_changed = &Stream::StateCb;
        e.drained = &Stream::DrainedCb;
        return e;
    }();

    Lock lock;
    const char* nm = pw_properties_get(props, PW_KEY_NODE_NAME);
    m_state.store(PW_STREAM_STATE_UNCONNECTED);
    {
        std::lock_guard<std::mutex> g(m_errLock);
        m_error.clear();
    }
    m_stream = pw_stream_new(g_core, nm ? nm : "fastroute", props);
    if (!m_stream)
    {
        if (err) *err = L"PipeWire would not create an audio stream.";
        return false;
    }
    spa_zero(m_listener);
    pw_stream_add_listener(m_stream, &m_listener, &events, this);

    uint8_t buf[1024];
    spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    const spa_pod* params[1] = { BuildFormat(&b, rate, 2) };
    const int res = pw_stream_connect(m_stream, dir, PW_ID_ANY, (pw_stream_flags)flags,
                                      params, 1);
    if (res < 0)
    {
        if (err) *err = FormatW(L"PipeWire would not connect the stream (%hs).",
                                spa_strerror(res));
        pw_stream_destroy(m_stream);
        m_stream = nullptr;
        return false;
    }

    const unsigned long long until = TickMs() + (unsigned long long)(waitMs > 0 ? waitMs : 0);
    while (waitMs > 0)
    {
        const int st = m_state.load();
        if (st == PW_STREAM_STATE_PAUSED || st == PW_STREAM_STATE_STREAMING ||
            st == PW_STREAM_STATE_ERROR)
            break;
        const unsigned long long now = TickMs();
        if (now >= until || g_broken) break;
        TimedWait((int)(until - now));
    }
    if (m_state.load() == PW_STREAM_STATE_ERROR)
    {
        if (err) *err = FromUtf8(Error());
        spa_hook_remove(&m_listener);
        pw_stream_destroy(m_stream);
        m_stream = nullptr;
        return false;
    }
    return true;
}

void Stream::Close()
{
    if (!m_stream) return;
    Lock lock;
    spa_hook_remove(&m_listener);
    pw_stream_destroy(m_stream);
    m_stream = nullptr;
    m_state.store(PW_STREAM_STATE_UNCONNECTED);
}

std::string Stream::Error()
{
    std::lock_guard<std::mutex> g(m_errLock);
    return m_error;
}

std::string NodeSerialText(const Node& n)
{
    return std::to_string((unsigned long long)n.serial);
}

std::string SanitizeNodeName(const std::string& s)
{
    std::string out;
    bool dash = false;
    for (unsigned char c : s)
    {
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.';
        if (ok)
        {
            out += (char)c;
            dash = false;
        }
        else if (!dash && !out.empty())
        {
            out += '-';
            dash = true;
        }
    }
    while (!out.empty() && (out.back() == '-' || out.back() == '.')) out.pop_back();
    return out;
}

}   // namespace frpw

// ---------------------------------------------------------------------------
// The latency setting (audio.h)
// ---------------------------------------------------------------------------
void SetLatencyMode(int mode)
{
    if (mode < 0 || mode >= kLatencyModeCount) mode = LAT_NORMAL;
    frpw::g_latencyMode.store(mode);
}

int GetLatencyMode() { return frpw::g_latencyMode.load(); }

int CycleFramesFor(int rate) { return frpw::QuantumFor(rate); }

const wchar_t* LatencyModeName(int mode)
{
    switch (mode)
    {
    case LAT_LOWEST: return L"Lowest (about 3 ms a cycle; may crackle on a busy machine)";
    case LAT_LOW:    return L"Low (about 5 ms a cycle)";
    case LAT_SAFE:   return L"Safe (about 21 ms a cycle; for Bluetooth or a struggling machine)";
    default:         return L"Normal (about 11 ms a cycle)";
    }
}
