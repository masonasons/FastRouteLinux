#include "virtual.h"
#include "backend.h"
#include "util.h"

#include <map>
#include <mutex>
#include <cstdio>
#include <unistd.h>
#include <spa/param/audio/raw.h>

// See virtual.h.

namespace {

const char* KindTag(int kind)
{
    switch (kind)
    {
    case VD_SPEAKER: return "speaker";
    case VD_MIC:     return "mic";
    default:         return "cable";
    }
}

int ClampChannels(int ch)
{
    if (ch < 1) return 2;
    if (ch > 8) return 8;
    return ch;
}

// The channel positions for a count, in PipeWire's names. The common layouts
// by name, so a 5.1 device is a 5.1 device to every program; anything else
// as numbered auxiliary channels.
std::vector<std::string> Positions(int ch)
{
    switch (ClampChannels(ch))
    {
    case 1: return { "MONO" };
    case 2: return { "FL", "FR" };
    case 4: return { "FL", "FR", "RL", "RR" };
    case 6: return { "FL", "FR", "FC", "LFE", "RL", "RR" };
    case 8: return { "FL", "FR", "FC", "LFE", "RL", "RR", "SL", "SR" };
    default:
    {
        std::vector<std::string> v;
        for (int i = 0; i < ClampChannels(ch); ++i) v.push_back("AUX" + std::to_string(i));
        return v;
    }
    }
}

std::string PositionList(int ch, const char* sep)
{
    std::string out;
    for (const std::string& p : Positions(ch))
    {
        if (!out.empty()) out += sep;
        out += p;
    }
    return out;
}

// One node a device wants.
struct Want
{
    std::string owner;          // the device's nodeName
    std::string nodeName;
    std::string mediaClass;     // Audio/Sink or Audio/Source/Virtual
    std::string description;
    int channels = 2;
    int kind = VD_CABLE;
    bool keep = true;
};

std::string MicEndName(const std::string& nodeName) { return nodeName + ".mic"; }

std::vector<Want> WantsFor(const VirtualDevice& d)
{
    std::vector<Want> out;
    if (!d.enabled || d.nodeName.empty()) return out;
    Want w;
    w.owner = ToUtf8(d.nodeName);
    w.description = ToUtf8(Trim(d.name).empty() ? d.nodeName : Trim(d.name));
    w.channels = ClampChannels(d.channels);
    w.kind = d.kind;
    w.keep = d.keep;
    if (d.kind == VD_SPEAKER || d.kind == VD_CABLE)
    {
        w.nodeName = w.owner;
        w.mediaClass = "Audio/Sink";
        out.push_back(w);
    }
    if (d.kind == VD_MIC || d.kind == VD_CABLE)
    {
        w.nodeName = d.kind == VD_CABLE ? MicEndName(w.owner) : w.owner;
        w.mediaClass = "Audio/Source/Virtual";
        out.push_back(w);
    }
    return out;
}

// A source made by the loopback module (a kept cable, after a login) is a
// plain Audio/Source; one made live is Audio/Source/Virtual. Both are the
// same device as far as anybody using it can tell.
bool SameClass(const std::string& live, const std::string& want)
{
    auto norm = [](const std::string& c) {
        return c.rfind("Audio/Source", 0) == 0 ? std::string("Audio/Source") : c;
    };
    return norm(live) == norm(want);
}

// ---- what we hold ---------------------------------------------------------
// The proxies for what this process created. A node made without linger
// lives exactly as long as its proxy, so these are what keep the unkept
// devices in existence; the kept ones would survive their proxy anyway.
// Loop lock held for all of it.
std::map<std::string, pw_proxy*> g_nodeProxies;            // by node name
std::multimap<std::string, pw_proxy*> g_linkProxies;       // by owner

std::mutex g_lastLock;
std::vector<VirtualDevice> g_last;

void DropProxy(const std::string& nodeName)
{
    auto it = g_nodeProxies.find(nodeName);
    if (it == g_nodeProxies.end()) return;
    pw_proxy_destroy(it->second);
    g_nodeProxies.erase(it);
}

void DropLinks(const std::string& owner)
{
    auto range = g_linkProxies.equal_range(owner);
    for (auto it = range.first; it != range.second; ++it) pw_proxy_destroy(it->second);
    g_linkProxies.erase(range.first, range.second);
}

void DestroyNode(const frpw::Node& n)
{
    frpw::Lock lock;
    pw_registry_destroy(frpw::Registry(), n.id);
    DropProxy(n.name);
    if (!n.virtualOwner.empty() && n.name == n.virtualOwner) DropLinks(n.virtualOwner);
    if (!n.virtualOwner.empty() && n.name == MicEndName(n.virtualOwner)) DropLinks(n.virtualOwner);
}

bool CreateNode(const Want& w)
{
    pw_properties* p = pw_properties_new(
        "factory.name", "support.null-audio-sink",
        PW_KEY_NODE_NAME, w.nodeName.c_str(),
        PW_KEY_NODE_DESCRIPTION, w.description.c_str(),
        PW_KEY_MEDIA_CLASS, w.mediaClass.c_str(),
        "monitor.channel-volumes", "true",
        "fastroute.virtual", w.owner.c_str(),
        "fastroute.virtual.kind", KindTag(w.kind),
        nullptr);
    pw_properties_set(p, SPA_KEY_AUDIO_POSITION, PositionList(w.channels, ",").c_str());
    pw_properties_set(p, PW_KEY_OBJECT_LINGER, w.keep ? "true" : "false");

    frpw::Lock lock;
    pw_proxy* proxy = (pw_proxy*)pw_core_create_object(
        frpw::Core(), "adapter", PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, &p->dict, 0);
    pw_properties_free(p);
    if (!proxy) return false;
    DropProxy(w.nodeName);
    g_nodeProxies[w.nodeName] = proxy;
    return true;
}

// The last word of a port name, "FL" out of "monitor_FL", for a port that
// does not say its channel.
std::string PortChannel(const frpw::Port& p)
{
    if (!p.channel.empty()) return p.channel;
    size_t cut = p.name.rfind('_');
    return cut == std::string::npos ? p.name : p.name.substr(cut + 1);
}

// Joins a cable's two ends, the sink's monitor into the source's input, one
// link per channel. Waits a little for the ports, which arrive just after
// the nodes. A cable whose source end has no inputs was made by the loopback
// module and is joined already.
bool LinkCable(const std::string& owner, bool keep, std::wstring* err)
{
    frpw::Node sink, mic;
    std::vector<std::pair<uint32_t, uint32_t>> pairs;
    for (int attempt = 0; attempt < 20; ++attempt)
    {
        if (frpw::FindNodeByName(owner, &sink) &&
            frpw::FindNodeByName(MicEndName(owner), &mic))
        {
            std::vector<frpw::Port> outs, ins;
            for (const frpw::Port& p : frpw::Ports())
            {
                if (p.nodeId == sink.id && p.output && p.monitor) outs.push_back(p);
                if (p.nodeId == mic.id && !p.output) ins.push_back(p);
            }
            if (!outs.empty() && !ins.empty() && outs.size() >= ins.size())
            {
                pairs.clear();
                for (const frpw::Port& in : ins)
                    for (const frpw::Port& out : outs)
                        if (PortChannel(out) == PortChannel(in))
                        {
                            pairs.push_back({ out.id, in.id });
                            break;
                        }
                if (pairs.size() == ins.size()) break;
            }
            if (attempt >= 5 && ins.empty() && !outs.empty()) return true;   // loopback-made
        }
        usleep(50 * 1000);
        frpw::Roundtrip();
    }
    if (pairs.empty())
    {
        if (err) *err = FormatW(L"The two ends of the cable %hs could not be joined: "
                                L"their ports did not appear.", owner.c_str());
        return false;
    }

    const std::vector<frpw::Link> links = frpw::Links();
    frpw::Lock lock;
    for (const auto& pr : pairs)
    {
        bool have = false;
        for (const frpw::Link& l : links)
            if (l.outPort == pr.first && l.inPort == pr.second) have = true;
        if (have) continue;

        pw_properties* p = pw_properties_new(nullptr, nullptr);
        pw_properties_setf(p, PW_KEY_LINK_OUTPUT_NODE, "%u", sink.id);
        pw_properties_setf(p, PW_KEY_LINK_OUTPUT_PORT, "%u", pr.first);
        pw_properties_setf(p, PW_KEY_LINK_INPUT_NODE, "%u", mic.id);
        pw_properties_setf(p, PW_KEY_LINK_INPUT_PORT, "%u", pr.second);
        pw_properties_set(p, PW_KEY_OBJECT_LINGER, keep ? "true" : "false");
        pw_properties_set(p, "fastroute.virtual", owner.c_str());
        pw_proxy* proxy = (pw_proxy*)pw_core_create_object(
            frpw::Core(), "link-factory", PW_TYPE_INTERFACE_Link, PW_VERSION_LINK, &p->dict, 0);
        pw_properties_free(p);
        if (proxy) g_linkProxies.insert({ owner, proxy });
    }
    return true;
}

// ---- the configuration file -----------------------------------------------

std::string Quote(const std::string& s)
{
    std::string out = "\"";
    for (unsigned char c : s)
    {
        if (c == '"' || c == '\\') { out += '\\'; out += (char)c; }
        else if (c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); out += b; }
        else out += (char)c;
    }
    return out + "\"";
}

void AppendNullSink(std::string& o, const std::string& nodeName, const std::string& owner,
                    const std::string& desc, const char* cls, int ch, int kind)
{
    o += "    {   factory = adapter\n";
    o += "        args = {\n";
    o += "            factory.name            = support.null-audio-sink\n";
    o += "            node.name               = " + Quote(nodeName) + "\n";
    o += "            node.description        = " + Quote(desc) + "\n";
    o += "            media.class             = " + Quote(cls) + "\n";
    o += "            audio.position          = [ " + PositionList(ch, " ") + " ]\n";
    o += "            monitor.channel-volumes = true\n";
    o += "            object.linger           = true\n";
    o += "            fastroute.virtual       = " + Quote(owner) + "\n";
    o += "            fastroute.virtual.kind  = " + Quote(KindTag(kind)) + "\n";
    o += "        }\n";
    o += "    }\n";
}

}   // namespace

// ---------------------------------------------------------------------------

std::vector<std::wstring> VirtualDeviceNodeNames(const VirtualDevice& d)
{
    std::vector<std::wstring> out;
    if (d.nodeName.empty()) return out;
    out.push_back(d.nodeName);
    if (d.kind == VD_CABLE) out.push_back(d.nodeName + L".mic");
    return out;
}

std::wstring VirtualDevicesConfPath()
{
    const char* xdg = getenv("XDG_CONFIG_HOME");
    std::wstring base = (xdg && *xdg) ? FromUtf8(xdg) : HomeDir() + L"/.config";
    return base + L"/pipewire/pipewire.conf.d/fastroute-virtual-devices.conf";
}

std::wstring VirtualDevicesConfText(const std::vector<VirtualDevice>& devices)
{
    std::string objects, modules;
    for (const VirtualDevice& d : devices)
    {
        if (!d.keep || !d.enabled || d.nodeName.empty()) continue;
        const std::string owner = ToUtf8(d.nodeName);
        const std::string desc = ToUtf8(Trim(d.name).empty() ? d.nodeName : Trim(d.name));
        const int ch = ClampChannels(d.channels);
        if (d.kind == VD_SPEAKER)
            AppendNullSink(objects, owner, owner, desc, "Audio/Sink", ch, d.kind);
        else if (d.kind == VD_MIC)
            AppendNullSink(objects, owner, owner, desc, "Audio/Source/Virtual", ch, d.kind);
        else
        {
            const std::string pos = "[ " + PositionList(ch, " ") + " ]";
            modules += "    {   name = libpipewire-module-loopback\n";
            modules += "        args = {\n";
            modules += "            node.description = " + Quote(desc) + "\n";
            modules += "            audio.position   = " + pos + "\n";
            modules += "            capture.props = {\n";
            modules += "                node.name              = " + Quote(owner) + "\n";
            modules += "                node.description       = " + Quote(desc) + "\n";
            modules += "                media.class            = \"Audio/Sink\"\n";
            modules += "                audio.position         = " + pos + "\n";
            modules += "                fastroute.virtual      = " + Quote(owner) + "\n";
            modules += "                fastroute.virtual.kind = \"cable\"\n";
            modules += "            }\n";
            modules += "            playback.props = {\n";
            modules += "                node.name              = " + Quote(MicEndName(owner)) + "\n";
            modules += "                node.description       = " + Quote(desc) + "\n";
            modules += "                media.class            = \"Audio/Source\"\n";
            modules += "                audio.position         = " + pos + "\n";
            modules += "                fastroute.virtual      = " + Quote(owner) + "\n";
            modules += "                fastroute.virtual.kind = \"cable\"\n";
            modules += "            }\n";
            modules += "        }\n";
            modules += "    }\n";
        }
    }
    if (objects.empty() && modules.empty()) return std::wstring();

    std::string o;
    o += "# Written by FastRoute: the virtual devices it was told to keep.\n";
    o += "# Edit them in FastRoute's Virtual Devices window rather than here;\n";
    o += "# FastRoute rewrites this file whenever they change, and removes it\n";
    o += "# when none is kept. Takes effect when PipeWire next starts.\n\n";
    if (!objects.empty()) o += "context.objects = [\n" + objects + "]\n";
    if (!modules.empty())
    {
        if (!objects.empty()) o += "\n";
        o += "context.modules = [\n" + modules + "]\n";
    }
    return FromUtf8(o);
}

static bool WriteConf(const std::vector<VirtualDevice>& devices, std::wstring* err)
{
    const std::wstring path = VirtualDevicesConfPath();
    const std::wstring text = VirtualDevicesConfText(devices);
    if (text.empty())
    {
        if (FileExists(path) && unlink(ToUtf8(path).c_str()) != 0)
        {
            if (err) *err = L"Could not remove " + path + L".";
            return false;
        }
        return true;
    }

    std::wstring old;
    if (ReadTextFile(path, &old) && old == text) return true;   // nothing to do

    const size_t slash = path.rfind(L'/');
    if (!MakeDirectories(path.substr(0, slash)))
    {
        if (err) *err = L"Could not create the folder for " + path + L".";
        return false;
    }
    return WriteTextFileAtomic(path, text, err);
}

bool VirtualDevicesSync(const std::vector<VirtualDevice>& devices, std::wstring* err)
{
    {
        std::lock_guard<std::mutex> g(g_lastLock);
        g_last = devices;
    }
    std::wstring problems;
    auto note = [&](const std::wstring& m) {
        if (!problems.empty()) problems += L" ";
        problems += m;
    };

    // The file first: it does not need PipeWire to be running at all.
    std::wstring ferr;
    if (!WriteConf(devices, &ferr)) note(ferr);

    std::wstring perr;
    if (!frpw::Ensure(&perr))
    {
        note(perr);
        if (err) *err = problems;
        return false;
    }
    frpw::Roundtrip();

    std::vector<Want> wants;
    for (const VirtualDevice& d : devices)
        for (const Want& w : WantsFor(d)) wants.push_back(w);

    // Take away what is no longer wanted, or no longer what is wanted. Only
    // nodes carrying our tag: anything else in the graph is somebody else's.
    bool destroyed = false;
    const std::vector<frpw::Port> ports = frpw::Ports();
    for (const frpw::Node& n : frpw::Nodes())
    {
        if (n.virtualOwner.empty() || n.mediaClass.rfind("Stream/", 0) == 0) continue;
        const Want* w = nullptr;
        for (const Want& x : wants) if (x.nodeName == n.name) { w = &x; break; }

        bool keep = (w != nullptr);
        if (w)
        {
            if (!SameClass(n.mediaClass, w->mediaClass)) keep = false;
            if (n.description != w->description) keep = false;
            // How many channels it has is how many ports it has on the side
            // programs use: a node that has never run has no format to ask.
            int ch = 0;
            const bool sinkSide = n.mediaClass == "Audio/Sink";
            for (const frpw::Port& p : ports)
                if (p.nodeId == n.id && !p.monitor && p.output != sinkSide) ++ch;
            if (ch && ch != w->channels) keep = false;
            if (n.virtualKind != KindTag(w->kind)) keep = false;
            // Made to last only while FastRoute runs, and now to be kept: it
            // has to be made again, since linger cannot be changed after.
            if (w->keep && !n.linger && n.clientId == frpw::OwnClientId()) keep = false;
        }
        if (!keep)
        {
            DestroyNode(n);
            destroyed = true;
        }
    }
    if (destroyed) frpw::Roundtrip();

    // Make what is missing.
    bool created = false;
    for (const Want& w : wants)
    {
        if (frpw::FindNodeByName(w.nodeName, nullptr)) continue;
        if (!CreateNode(w))
            note(FormatW(L"Could not create the virtual device %hs.", w.description.c_str()));
        else
            created = true;
    }
    if (created) frpw::Roundtrip();

    for (const Want& w : wants)
        if (!frpw::FindNodeByName(w.nodeName, nullptr))
            note(FormatW(L"PipeWire did not make the virtual device %hs (%hs).",
                         w.description.c_str(), w.nodeName.c_str()));

    // And join the cables.
    for (const VirtualDevice& d : devices)
    {
        if (!d.enabled || d.kind != VD_CABLE || d.nodeName.empty()) continue;
        std::wstring lerr;
        if (!LinkCable(ToUtf8(d.nodeName), d.keep, &lerr)) note(lerr);
    }
    frpw::Roundtrip();

    if (!problems.empty())
    {
        LogError(problems);
        if (err) *err = problems;
        return false;
    }
    return true;
}

void VirtualDevicesShutdown()
{
    std::vector<VirtualDevice> last;
    {
        std::lock_guard<std::mutex> g(g_lastLock);
        last.swap(g_last);
    }
    if (!frpw::Ready()) return;

    std::vector<std::string> gone;
    for (const VirtualDevice& d : last)
        if (!d.keep)
            for (const std::wstring& n : VirtualDeviceNodeNames(d)) gone.push_back(ToUtf8(n));

    for (const frpw::Node& n : frpw::Nodes())
    {
        if (n.virtualOwner.empty()) continue;
        for (const std::string& g : gone)
            if (n.name == g) { DestroyNode(n); break; }
    }

    // Whatever proxies are left belong to kept devices, which survive them.
    {
        frpw::Lock lock;
        for (auto& kv : g_nodeProxies) pw_proxy_destroy(kv.second);
        g_nodeProxies.clear();
        for (auto& kv : g_linkProxies) pw_proxy_destroy(kv.second);
        g_linkProxies.clear();
    }
    frpw::Roundtrip();
}

std::wstring MakeVirtualNodeName(const std::wstring& name,
                                 const std::vector<VirtualDevice>& existing)
{
    std::string base = frpw::SanitizeNodeName(ToUtf8(Trim(name)));
    if (base.empty()) base = "device";
    base = "fastroute." + base;

    std::vector<frpw::Node> live;
    if (frpw::Ensure()) live = frpw::Nodes();
    auto taken = [&](const std::string& cand) {
        for (const VirtualDevice& d : existing)
        {
            const std::string n = ToUtf8(d.nodeName);
            if (n == cand || MicEndName(n) == cand || n == MicEndName(cand)) return true;
        }
        for (const frpw::Node& n : live)
            if (n.name == cand || n.name == MicEndName(cand)) return true;
        return false;
    };

    std::string cand = base;
    for (int i = 2; taken(cand); ++i) cand = base + "-" + std::to_string(i);
    return FromUtf8(cand);
}

bool VirtualDeviceLive(const VirtualDevice& d)
{
    if (!frpw::Ensure()) return false;
    for (const std::wstring& n : VirtualDeviceNodeNames(d))
        if (!frpw::FindNodeByName(ToUtf8(n), nullptr)) return false;
    return !d.nodeName.empty();
}
