// frplay: FastRoute's audio side with no window.
//
//   frplay --list
//       Output devices, input devices and application streams, as FastRoute
//       sees them, then what an application block would offer.
//
//   frplay [--doc FILE] --run NAME [--seconds N] [--latency 0-3]
//       Runs the session called NAME from ~/.config/FastRoute/sessions.json
//       (or from FILE, which may be the whole document or one exported
//       session), printing its status once a second. Ctrl+C stops it. The
//       document is only ever read.
//
//   frplay --make-session FILE --name NAME BLOCK...
//       Writes a one-session file for --doc, for testing. BLOCK is one of
//         --in device[:NODE]   --in app:NAME[,NAME...]   --in app-wait:NAME
//         --in system[:SINK]   --in system-except:NAME[,NAME...][@SINK]
//         --in foreground      --in follow    --in vspeaker:DEVICE NAME
//         --out device[:NODE]  --out vmic:DEVICE NAME
//         --out record:FOLDER  --fx gain:PERCENT
//
//   frplay --vdev NAME[=NODE]:KIND[:CHANNELS][:keep|temp|off]... --vdev-sync [--hold N]
//       Makes the persistent virtual devices match the list given (KIND is
//       speaker, mic or cable; kept by default), holds for N seconds, then
//       takes the unkept ones down as FastRoute does at exit.
//   frplay --vdev-clear
//       Removes every FastRoute virtual device and the configuration file.
//   frplay --vdev-doc [--hold N]
//       The same as --vdev-sync with the list from the document.
//   frplay --vdev-conf NAME:KIND...
//       Prints the configuration file that list would write, and nothing else.
//
//   frplay --beep HZ MS
//       A beep on the default output, as the clipping monitor makes.

#include "audio/audio.h"
#include "audio/pw.h"
#include "audio/virtual.h"
#include "model.h"
#include "util.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <chrono>
#include <vector>
#include <unistd.h>

static volatile sig_atomic_t g_quit = 0;
static void OnSignal(int) { g_quit = 1; }

static std::string U(const std::wstring& s) { return ToUtf8(s); }

static int Usage()
{
    fprintf(stderr,
        "usage: frplay --list\n"
        "       frplay [--doc FILE] --run NAME [--seconds N] [--latency 0-3]\n"
        "       frplay --make-session FILE --name NAME (--in X|--out X|--fx X)...\n"
        "       frplay --vdev NAME:KIND[:CH][:keep|temp]... --vdev-sync [--hold N]\n"
        "       frplay --vdev-clear | --vdev-doc [--hold N] | --vdev-conf SPEC...\n"
        "       frplay --beep HZ MS\n");
    return 2;
}

static int List()
{
    std::wstring err;
    if (!frpw::Ensure(&err)) { fprintf(stderr, "%s\n", U(err).c_str()); return 1; }

    for (int render = 1; render >= 0; --render)
    {
        printf("%s devices:\n", render ? "Output" : "Input");
        for (const AudioEndpoint& ep : EnumEndpoints(render != 0))
        {
            int rate = 0, ch = 0;
            QueryEndpointFormat(ep.id, render != 0, &rate, &ch);
            printf("  %s %s  [%s]  %d Hz, %d ch\n", ep.isDefault ? "*" : " ",
                   U(ep.name).c_str(), U(ep.id).c_str(), rate, ch);
        }
    }

    printf("Application streams:\n");
    const std::vector<frpw::Link> links = frpw::Links();
    const std::vector<frpw::Node> nodes = frpw::Nodes();
    for (const frpw::Node& n : nodes)
    {
        if (n.mediaClass != "Stream/Output/Audio") continue;
        std::string to;
        for (const frpw::Link& l : links)
            if (l.outNode == n.id)
                for (const frpw::Node& m : nodes)
                    if (m.id == l.inNode && to.find(m.name) == std::string::npos)
                        to += (to.empty() ? "" : ", ") + m.name;
        printf("  %u serial %llu pid %lu app \"%s\" binary \"%s\" media \"%s\"%s -> %s\n",
               n.id, (unsigned long long)n.serial, n.pid, n.appName.c_str(),
               n.appBinary.c_str(), n.mediaName.c_str(),
               n.fastrouteStream ? " (FastRoute)" : "", to.empty() ? "-" : to.c_str());
    }

    printf("Playing (EnumAudioProcesses):\n");
    for (const AudioProcess& p : EnumAudioProcesses())
        printf("  %lu %s \"%s\"\n", p.pid, U(p.exeName).c_str(), U(p.displayName).c_str());

    printf("Windows (EnumWindowedApps):\n");
    for (const AudioProcess& p : EnumWindowedApps())
        printf("  %lu %s \"%s\"\n", p.pid, U(p.exeName).c_str(), U(p.displayName).c_str());

    unsigned long fpid = 0;
    std::wstring fname;
    if (ForegroundApp(&fpid, &fname))
        printf("Foreground: %lu %s\n", fpid, U(fname).c_str());
    else
        printf("Foreground: none\n");

    printf("Virtual devices (FastRoute's):\n");
    for (const frpw::Node& n : nodes)
        if (!n.virtualOwner.empty())
            printf("  %u %s \"%s\" %s owner %s kind %s%s\n", n.id, n.name.c_str(),
                   n.description.c_str(), n.mediaClass.c_str(), n.virtualOwner.c_str(),
                   n.virtualKind.c_str(), n.linger ? " linger" : "");
    printf("System: %s\n", U(SystemVersionText()).c_str());
    return 0;
}

static bool LoadSession(const std::wstring& doc, const std::wstring& name, Session* out,
                        std::wstring* err)
{
    if (!doc.empty())
    {
        std::wstring text;
        if (!ReadTextFile(doc, &text)) { *err = L"Cannot read " + doc; return false; }
        if (SessionFromText(text, *out, err)) return true;
        *err = L"Only an exported session file can be given with --doc.";
        return false;
    }
    g_store.Load();
    for (const Session& s : g_store.sessions)
        if (IEquals(s.name, name)) { *out = s; return true; }
    *err = L"There is no session called " + name + L" in " + g_store.Path();
    return false;
}

static int g_latency = -1;   // --latency, over whatever the document says

static int Run(const std::wstring& doc, const std::wstring& name, int seconds)
{
    Session s;
    std::wstring err;
    if (!LoadSession(doc, name, &s, &err)) { fprintf(stderr, "%s\n", U(err).c_str()); return 1; }
    if (g_latency >= 0) SetLatencyMode(g_latency);

    ForegroundWatchStart();
    Engine e;
    if (!e.Start(s, &err))
    {
        fprintf(stderr, "Start failed: %s\n", U(err).c_str());
        ForegroundWatchStop();
        return 1;
    }
    printf("Running \"%s\" (%zu blocks)\n", U(s.name).c_str(), s.blocks.size());
    for (int t = 0; !g_quit && (seconds <= 0 || t < seconds); ++t)
    {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        Engine::Status st;
        e.GetStatus(&st);
        printf("%3ds rate %d out %dms (%d fr, period %d) in %dms pkt %d glitches %u "
               "in %llu out %llu ratio %.4f rec %ds %llu B files %d%s%s%s\n",
               st.runSeconds, st.rate, st.outMs, st.outFrames, st.periodFrames, st.inMs,
               st.inPacketFrames, st.glitches, st.framesIn, st.framesOut, st.inRatio,
               st.recSeconds, st.recBytes, st.recFiles, st.recSkipping ? " skipping" : "",
               st.following.empty() ? "" : " following ", U(st.following).c_str());
        for (const std::wstring& l : st.blockStatus) printf("      %s\n", U(l).c_str());
        fflush(stdout);
    }
    e.Stop();
    ForegroundWatchStop();
    printf("Stopped.\n");
    return 0;
}

// ---- --make-session ---------------------------------------------------------

static std::vector<std::wstring> SplitComma(const std::wstring& s)
{
    std::vector<std::wstring> out;
    size_t start = 0;
    for (;;)
    {
        size_t c = s.find(L',', start);
        out.push_back(s.substr(start, c == std::wstring::npos ? std::wstring::npos : c - start));
        if (c == std::wstring::npos) break;
        start = c + 1;
    }
    return out;
}

static bool AddBlock(Session& s, const std::string& role, const std::string& specUtf8)
{
    const std::wstring spec = FromUtf8(specUtf8);
    const size_t colon = spec.find(L':');
    const std::wstring kind = spec.substr(0, colon);
    const std::wstring arg = colon == std::wstring::npos ? L"" : spec.substr(colon + 1);
    Block b;
    if (role == "--in" && kind == L"device") { b.typeId = BT_INPUT_DEVICE; b.deviceId = arg; }
    else if (role == "--in" && (kind == L"app" || kind == L"app-wait"))
    {
        b.typeId = BT_INPUT_APP;
        std::vector<std::wstring> names = SplitComma(arg);
        b.processName = names[0];
        if (names.size() > 1) b.appNames = names;
        b.appWaitForStart = (kind == L"app-wait");
    }
    else if (role == "--in" && kind == L"system") { b.typeId = BT_INPUT_SYSTEM; b.deviceId = arg; }
    else if (role == "--in" && kind == L"system-except")
    {
        b.typeId = BT_INPUT_SYSTEM;
        std::wstring names = arg;
        const size_t at = names.find(L'@');
        if (at != std::wstring::npos) { b.deviceId = names.substr(at + 1); names.resize(at); }
        b.excludeApps = SplitComma(names);
    }
    else if (role == "--in" && kind == L"foreground") { b.typeId = BT_INPUT_APP; b.appSource = AS_FOREGROUND; }
    else if (role == "--in" && kind == L"follow") { b.typeId = BT_INPUT_APP; b.appSource = AS_FOLLOW; }
    else if (role == "--in" && kind == L"vspeaker") { b.typeId = BT_INPUT_VSPEAKER; b.virtualName = arg; }
    else if (role == "--out" && kind == L"device") { b.typeId = BT_OUTPUT_DEVICE; b.deviceId = arg; }
    else if (role == "--out" && kind == L"vmic") { b.typeId = BT_OUT_VMIC; b.virtualName = arg; }
    else if (role == "--out" && kind == L"record") { b.typeId = BT_OUT_RECORDER; b.folder = arg; }
    else if (role == "--fx" && kind == L"gain")
    {
        b.typeId = BT_EFFECT_GAIN;
        b.volumePct = arg.empty() ? 100 : (int)wcstol(arg.c_str(), nullptr, 10);
    }
    else return false;
    s.blocks.push_back(b);
    return true;
}

// ---- --vdev ------------------------------------------------------------------

static bool ParseVdev(const std::string& spec, std::vector<VirtualDevice>& list)
{
    std::vector<std::string> parts;
    size_t start = 0;
    for (;;)
    {
        size_t c = spec.find(':', start);
        parts.push_back(spec.substr(start, c == std::string::npos ? std::string::npos : c - start));
        if (c == std::string::npos) break;
        start = c + 1;
    }
    if (parts.size() < 2) return false;
    VirtualDevice d;
    d.name = FromUtf8(parts[0]);
    if (parts[1] == "speaker") d.kind = VD_SPEAKER;
    else if (parts[1] == "mic") d.kind = VD_MIC;
    else if (parts[1] == "cable") d.kind = VD_CABLE;
    else return false;
    for (size_t i = 2; i < parts.size(); ++i)
    {
        if (parts[i] == "keep") d.keep = true;
        else if (parts[i] == "temp") d.keep = false;
        else if (parts[i] == "off") d.enabled = false;
        else d.channels = atoi(parts[i].c_str());
    }
    // NAME=NODE gives the node name, as a saved device has; otherwise one is
    // made, as the Virtual Devices window does for a new device.
    const size_t eq = d.name.find(L'=');
    if (eq != std::wstring::npos)
    {
        d.nodeName = d.name.substr(eq + 1);
        d.name.resize(eq);
    }
    else d.nodeName = MakeVirtualNodeName(d.name, list);
    list.push_back(d);
    return true;
}

static int SyncAndHold(const std::vector<VirtualDevice>& list, int hold)
{
    std::wstring err;
    const bool ok = VirtualDevicesSync(list, &err);
    printf("Sync %s%s%s\n", ok ? "ok" : "failed", ok ? "" : ": ", U(err).c_str());
    fflush(stdout);
    for (const VirtualDevice& d : list)
        printf("  %s -> %s %s %s\n", U(d.name).c_str(), U(d.nodeName).c_str(),
               U(VirtualDeviceKindName(d.kind)).c_str(),
               VirtualDeviceLive(d) ? "live" : "NOT live");
    fflush(stdout);
    for (int t = 0; !g_quit && t < hold; ++t) std::this_thread::sleep_for(std::chrono::seconds(1));
    VirtualDevicesShutdown();
    return ok ? 0 : 1;
}

int main(int argc, char** argv)
{
    signal(SIGINT, OnSignal);
    signal(SIGTERM, OnSignal);
    if (argc < 2) return Usage();

    std::wstring doc, runName, sessName;
    std::string makeFile;
    int seconds = 0, hold = 0;
    bool list = false, vsync = false, vclear = false, vdoc = false, vconf = false;
    std::vector<VirtualDevice> vdevs;
    Session made;
    int beepHz = 0, beepMs = 0;

    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", a.c_str()); exit(2); }
            return argv[++i];
        };
        if (a == "--list") list = true;
        else if (a == "--doc") doc = FromUtf8(next());
        else if (a == "--run") runName = FromUtf8(next());
        else if (a == "--seconds") seconds = atoi(next().c_str());
        else if (a == "--latency") g_latency = atoi(next().c_str());
        else if (a == "--make-session") makeFile = next();
        else if (a == "--name") sessName = FromUtf8(next());
        else if (a == "--in" || a == "--out" || a == "--fx")
        {
            const std::string spec = next();
            if (!AddBlock(made, a, spec)) { fprintf(stderr, "bad block %s %s\n", a.c_str(), spec.c_str()); return 2; }
        }
        else if (a == "--vdev") { if (!ParseVdev(next(), vdevs)) return Usage(); }
        else if (a == "--vdev-sync") vsync = true;
        else if (a == "--vdev-clear") vclear = true;
        else if (a == "--vdev-doc") vdoc = true;
        else if (a == "--vdev-conf") vconf = true;
        else if (a == "--hold") hold = atoi(next().c_str());
        else if (a == "--beep") { beepHz = atoi(next().c_str()); beepMs = atoi(next().c_str()); }
        else return Usage();
    }

    int rc = 0;
    if (list) rc = List();
    else if (!makeFile.empty())
    {
        made.name = sessName.empty() ? L"frplay" : sessName;
        std::wstring err;
        if (!WriteTextFileAtomic(FromUtf8(makeFile), SessionToText(made), &err))
        {
            fprintf(stderr, "%s\n", U(err).c_str());
            rc = 1;
        }
    }
    else if (!runName.empty() || !doc.empty()) rc = Run(doc, runName, seconds);
    else if (vconf) printf("%s", U(VirtualDevicesConfText(vdevs)).c_str());
    else if (vclear) rc = SyncAndHold(std::vector<VirtualDevice>(), 0);
    else if (vdoc) { g_store.Load(); rc = SyncAndHold(g_store.settings.virtualDevices, hold); }
    else if (vsync) rc = SyncAndHold(vdevs, hold);
    else if (beepHz)
    {
        std::wstring err;
        if (!frpw::Ensure(&err)) { fprintf(stderr, "%s\n", U(err).c_str()); return 1; }
        PlayBeep(beepHz, beepMs);
        std::this_thread::sleep_for(std::chrono::milliseconds(beepMs + 500));
    }
    else return Usage();

    frpw::Shutdown();
    return rc;
}
