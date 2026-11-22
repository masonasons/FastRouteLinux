#include "backend.h"
#include "util.h"

#include <algorithm>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <limits.h>
#include <fstream>
#include <sstream>

// ---------------------------------------------------------------------------
// Endpoints
//
// An endpoint is a PipeWire device node: an Audio/Sink to play to, an
// Audio/Source (or a virtual one, Audio/Source/Virtual) to record from. Its id
// is the node.name, which is stable across restarts in the way WASAPI's
// endpoint ids were, and its name is node.description, which is what every
// other program on the desktop shows. A sink's monitor is not a separate
// node in PipeWire, so there is nothing to leave out on that account.
// ---------------------------------------------------------------------------

static bool IsSinkClass(const std::string& c)
{
    return c == "Audio/Sink" || c == "Audio/Duplex";
}

static bool IsSourceClass(const std::string& c)
{
    return c == "Audio/Source" || c == "Audio/Source/Virtual" || c == "Audio/Duplex";
}

std::vector<AudioEndpoint> EnumEndpoints(bool render)
{
    std::vector<AudioEndpoint> out;
    if (!frpw::Ensure()) return out;

    const std::string def = render ? frpw::DefaultSinkName() : frpw::DefaultSourceName();
    for (const frpw::Node& n : frpw::Nodes())
    {
        if (n.name.empty()) continue;
        if (render ? !IsSinkClass(n.mediaClass) : !IsSourceClass(n.mediaClass)) continue;

        AudioEndpoint ep;
        ep.id = FromUtf8(n.name);
        ep.name = FromUtf8(!n.description.empty() ? n.description
                           : !n.nick.empty() ? n.nick : n.name);
        ep.isDefault = (n.name == def);
        out.push_back(ep);
    }
    // In name order, which is how they are read out; the registry's order is
    // only the order the devices happened to appear in.
    std::sort(out.begin(), out.end(), [](const AudioEndpoint& a, const AudioEndpoint& b)
              { return WCaseCompare(a.name, b.name) < 0; });
    return out;
}

std::string ResolveEndpoint(const std::wstring& id, bool render)
{
    if (!id.empty()) return ToUtf8(id);
    if (!frpw::Ensure()) return std::string();
    return render ? frpw::DefaultSinkName() : frpw::DefaultSourceName();
}

// What the device runs at. A PipeWire device's rate is the rate in its
// current format when it is running, and otherwise the one it would open at;
// failing both, the graph's own clock rate, which is what it will be given.
bool QueryEndpointFormat(const std::wstring& id, bool render, int* rate, int* channels)
{
    if (!frpw::Ensure()) return false;
    const std::string name = ResolveEndpoint(id, render);
    frpw::Node n;
    if (name.empty() || !frpw::FindNodeByName(name, &n)) return false;

    int r = n.rate;
    if (r <= 0) r = frpw::GraphRate();
    if (r <= 0) r = kDefaultRate;
    if (rate) *rate = r;
    if (channels) *channels = n.channels > 0 ? n.channels : 2;
    return true;
}

std::wstring EndpointNameById(const std::wstring& id, bool render)
{
    if (id.empty()) return L"System default";
    for (const AudioEndpoint& ep : EnumEndpoints(render))
        if (ep.id == id) return ep.name;
    return L"";
}

std::wstring DefaultEndpointId(bool render)
{
    if (!frpw::Ensure()) return L"";
    return FromUtf8(render ? frpw::DefaultSinkName() : frpw::DefaultSourceName());
}

// ---------------------------------------------------------------------------
// What this system can do
//
// Nothing is resolved at run time any more: per-application capture is a
// PipeWire stream pointed at another stream, which every PipeWire there is
// can do. What is left is ASIO, which is Windows only. A document written on
// Windows can still have ASIO blocks in it; they load, and are reported as
// unavailable rather than offered.
// ---------------------------------------------------------------------------

bool ProcessLoopbackAvailable()
{
    return true;
}

bool BlockTypeAvailable(const std::wstring& typeId)
{
    if (typeId == BT_INPUT_ASIO || typeId == BT_OUT_ASIO) return false;
    return true;
}

static std::string ReadFirstLine(const char* path)
{
    std::ifstream f(path);
    std::string line;
    if (f) std::getline(f, line);
    return line;
}

// "Fedora Linux 45 (MATE), PipeWire 1.6.11", for messages that have to say
// what this is running on.
std::wstring SystemVersionText()
{
    std::string os;
    std::ifstream f("/etc/os-release");
    std::string line;
    while (std::getline(f, line))
        if (line.rfind("PRETTY_NAME=", 0) == 0)
        {
            os = line.substr(12);
            if (os.size() >= 2 && (os[0] == '"' || os[0] == '\''))
                os = os.substr(1, os.size() - 2);
            break;
        }
    if (os.empty()) os = "Linux";
    return FromUtf8(os) + L", PipeWire " + FromUtf8(pw_get_library_version());
}

// The old name, which messages written for Windows still ask for.
std::wstring WindowsVersionText()
{
    return SystemVersionText();
}

// ---------------------------------------------------------------------------
// Processes, from /proc
// ---------------------------------------------------------------------------

static std::string Basename(const std::string& path)
{
    // Both separators: a Wine program's command line is a Windows path.
    size_t cut = path.find_last_of("/\\");
    return cut == std::string::npos ? path : path.substr(cut + 1);
}

static bool ReadFile(const std::string& path, std::string* out)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    *out = ss.str();
    return true;
}

static std::vector<std::string> Cmdline(unsigned long pid)
{
    std::vector<std::string> args;
    std::string raw;
    if (!ReadFile("/proc/" + std::to_string(pid) + "/cmdline", &raw)) return args;
    size_t start = 0;
    for (size_t i = 0; i < raw.size(); ++i)
        if (raw[i] == '\0')
        {
            args.push_back(raw.substr(start, i - start));
            start = i + 1;
        }
    if (start < raw.size()) args.push_back(raw.substr(start));
    return args;
}

static std::string Comm(unsigned long pid)
{
    return ReadFirstLine(("/proc/" + std::to_string(pid) + "/comm").c_str());
}

static std::string ExeBasename(unsigned long pid)
{
    char buf[PATH_MAX];
    const std::string link = "/proc/" + std::to_string(pid) + "/exe";
    ssize_t n = readlink(link.c_str(), buf, sizeof(buf) - 1);
    if (n <= 0) return std::string();
    buf[n] = 0;
    std::string s = Basename(buf);
    // A binary replaced while it runs (an update) reads "name (deleted)".
    const std::string del = " (deleted)";
    if (s.size() > del.size() && s.compare(s.size() - del.size(), del.size(), del) == 0)
        s.resize(s.size() - del.size());
    return s;
}

static bool EndsWithExe(const std::string& s)
{
    if (s.size() < 4) return false;
    std::string tail = s.substr(s.size() - 4);
    for (char& c : tail) c = (char)tolower((unsigned char)c);
    return tail == ".exe";
}

static bool IsInterpreter(const std::string& exe)
{
    static const char* kInterp[] = {
        "python", "perl", "ruby", "node", "nodejs", "java", "lua", "mono",
        "dotnet", "bash", "sh", "dash", "zsh", "gjs", "tclsh", "wish",
    };
    std::string base = exe;
    // python3.13, lua5.4, ruby3.3: the version is not part of the name.
    while (!base.empty() && (isdigit((unsigned char)base.back()) || base.back() == '.'))
        base.pop_back();
    for (const char* k : kInterp) if (base == k) return true;
    return false;
}

std::wstring ProcessExeName(unsigned long pid)
{
    if (!pid) return std::wstring();
    const std::vector<std::string> args = Cmdline(pid);
    const std::string argv0 = args.empty() ? std::string() : Basename(args[0]);

    // Wine and Proton: the command line is the Windows program's own path.
    if (EndsWithExe(argv0)) return FromUtf8(argv0);

    std::string exe = ExeBasename(pid);
    if (exe.empty()) exe = Comm(pid);
    if (exe.empty()) return std::wstring();

    if (IsInterpreter(exe))
    {
        // The script, which is the first argument that is not an option.
        for (size_t i = 1; i < args.size(); ++i)
        {
            const std::string& a = args[i];
            if (a.empty() || a[0] == '-') continue;
            if (a.find_first_of(" \t\n;'\"()") != std::string::npos) break;
            const std::string b = Basename(a);
            if (!b.empty()) return FromUtf8(b);
            break;
        }
    }
    return FromUtf8(exe);
}

unsigned long ProcessParent(unsigned long pid)
{
    std::string stat;
    if (!ReadFile("/proc/" + std::to_string(pid) + "/stat", &stat)) return 0;
    // The command name is in parentheses and may contain anything, spaces and
    // parentheses included, so the fields are counted from the last ')'.
    size_t close = stat.rfind(')');
    if (close == std::string::npos) return 0;
    std::istringstream ss(stat.substr(close + 1));
    std::string state;
    unsigned long ppid = 0;
    ss >> state >> ppid;
    return ppid;
}

bool ProcessAlive(unsigned long pid)
{
    if (!pid) return false;
    struct stat st;
    return stat(("/proc/" + std::to_string(pid)).c_str(), &st) == 0;
}

static std::wstring StripExe(const std::wstring& s)
{
    std::wstring t = WLower(Trim(s));
    if (t.size() > 4 && t.compare(t.size() - 4, 4, L".exe") == 0) t.resize(t.size() - 4);
    return t;
}

bool ExeNameMatches(const std::wstring& have, const std::wstring& want)
{
    if (have.empty() || want.empty()) return false;
    if (IEquals(have, want)) return true;
    const std::wstring a = StripExe(have), b = StripExe(want);
    if (a.empty() || b.empty()) return false;
    if (a == b) return true;
    // A comm is cut at fifteen bytes, so "SomeLongGameNa" stands for
    // "SomeLongGameName.exe". Only a full fifteen counts, or every short name
    // would match every longer one that starts the same way.
    const std::wstring hl = WLower(have), wl = WLower(want);
    if (hl.size() == 15 && wl.size() > 15 && wl.compare(0, 15, hl) == 0) return true;
    return false;
}

bool ProcessMatchesName(unsigned long pid, const std::wstring& name)
{
    if (!pid || name.empty()) return false;
    if (ExeNameMatches(ProcessExeName(pid), name)) return true;
    if (ExeNameMatches(FromUtf8(ExeBasename(pid)), name)) return true;
    if (ExeNameMatches(FromUtf8(Comm(pid)), name)) return true;
    const std::vector<std::string> args = Cmdline(pid);
    if (!args.empty() && ExeNameMatches(FromUtf8(Basename(args[0])), name)) return true;
    return false;
}

bool IsAppOutputStream(const frpw::Node& n)
{
    if (n.mediaClass != "Stream/Output/Audio") return false;
    if (n.fastrouteStream) return false;
    if (n.pid == (unsigned long)getpid()) return false;
    return true;
}

bool NodeMatchesName(const frpw::Node& n, const std::wstring& name)
{
    if (name.empty()) return false;
    // The application name too can be a Windows path under Wine.
    if (ExeNameMatches(FromUtf8(n.appName), name)) return true;
    if (ExeNameMatches(FromUtf8(Basename(n.appName)), name)) return true;
    if (ExeNameMatches(FromUtf8(Basename(n.appBinary)), name)) return true;
    if (n.pid && ProcessMatchesName(n.pid, name)) return true;
    return false;
}

std::wstring StreamExeName(const frpw::Node& n)
{
    std::wstring exe = n.pid ? ProcessExeName(n.pid) : std::wstring();
    if (exe.empty() && !n.appBinary.empty()) exe = FromUtf8(Basename(n.appBinary));
    if (exe.empty()) exe = FromUtf8(n.appName);
    return exe;
}

std::vector<ProcessEntry> EnumProcessTree()
{
    std::vector<ProcessEntry> out;
    DIR* d = opendir("/proc");
    if (!d) return out;
    const uid_t me = getuid();
    while (dirent* e = readdir(d))
    {
        const char* nm = e->d_name;
        if (!isdigit((unsigned char)nm[0])) continue;
        const unsigned long pid = strtoul(nm, nullptr, 10);
        if (!pid) continue;

        // Only this user's processes: nobody else's audio is in this user's
        // PipeWire, and their names are not ours to list.
        struct stat st;
        if (stat(("/proc/" + std::string(nm)).c_str(), &st) != 0) continue;
        if (st.st_uid != me) continue;

        ProcessEntry pe;
        pe.pid = pid;
        pe.parent = ProcessParent(pid);
        pe.exeName = ProcessExeName(pid);
        if (pe.exeName.empty()) continue;      // gone, or a kernel thread
        out.push_back(pe);
    }
    closedir(d);
    return out;
}

// The name of one pid, out of a snapshot already taken.
static std::wstring NameOfPid(const std::vector<ProcessEntry>& all, unsigned long pid)
{
    for (const ProcessEntry& e : all) if (e.pid == pid) return e.exeName;
    return std::wstring();
}

// Is any process above `pid` called `exeName`? That is what makes `pid` a
// helper inside somebody else's application rather than the application.
static bool HasAncestorNamed(const std::vector<ProcessEntry>& all,
                             unsigned long pid, const std::wstring& exeName)
{
    unsigned long cur = pid;
    // The same hop limit SelfAndAbove uses: a snapshot taken while processes
    // are starting and stopping can describe a loop that never existed, and
    // walking it forever would hang the session start.
    for (int hop = 0; hop < 64 && cur; ++hop)
    {
        unsigned long parent = 0;
        for (const ProcessEntry& e : all) if (e.pid == cur) { parent = e.parent; break; }
        if (!parent) return false;
        if (ExeNameMatches(NameOfPid(all, parent), exeName)) return true;
        cur = parent;
    }
    return false;
}

bool PidInTree(const std::vector<ProcessEntry>& all, unsigned long root, unsigned long pid)
{
    if (root == pid) return true;
    unsigned long cur = pid;
    for (int hop = 0; hop < 64 && cur; ++hop)
    {
        unsigned long parent = 0;
        for (const ProcessEntry& e : all) if (e.pid == cur) { parent = e.parent; break; }
        if (!parent) return false;
        if (parent == root) return true;
        cur = parent;
    }
    return false;
}

// Which process a capture of a named program should be pointed at.
//
// A capture takes the target and its whole tree, so for a program that is
// several processes - which every Chromium application is, and that covers
// Discord, Chrome, Edge, Teams, Slack and most of the rest - the one to point
// at is the topmost one. Point at a child instead and you capture that child
// alone, its own tree being just itself, and most of those children never play
// a sound.
//
// Discord was the report on Windows, and it is worth writing down because it
// breaks both of the obvious answers at once. Six processes all called
// Discord.exe: the browser process on top, with a renderer, a GPU process, a
// network service, a crash handler and an audio service under it.
//
//   * "the first one found" picked a renderer, because the browser process had
//     the HIGHEST process id of the six - a snapshot is in no useful order, and
//     Chromium starts its children after itself.
//   * "whichever owns an audio session" picked the audio service, which is one
//     of two Discord processes holding a session, is torn down and restarted
//     under Chromium's own rules, and does not exist at all while Discord is
//     quiet - which is how a chat program usually is when you start a session.
//
// So: the root. Among the processes of this name, the ones with no ancestor of
// the same name are the real instances and the rest are helpers inside them.
// One root is the answer. Several means separate copies of the program really
// are running, and then the one with audio anywhere in its tree is the one
// meant - asked of the tree, not of the process, because the audio usually is
// coming out of a helper.
//
// Names are compared with ExeNameMatches, so "Discord.exe" from a document
// written on Windows finds "Discord" here.
unsigned long SelectAppCaptureTarget(const std::vector<ProcessEntry>& tree,
                                     const std::vector<AudioProcess>& audio,
                                     const std::wstring& exeName)
{
    if (exeName.empty()) return 0;

    std::vector<unsigned long> mine;
    for (const ProcessEntry& e : tree)
        if (ExeNameMatches(e.exeName, exeName)) mine.push_back(e.pid);
    if (mine.empty()) return 0;

    std::vector<unsigned long> roots;
    for (unsigned long pid : mine)
        if (!HasAncestorNamed(tree, pid, exeName)) roots.push_back(pid);

    // Every one of them being inside another is not a shape a real process
    // table has, but a snapshot that disagrees with itself could describe it.
    // Falling back to the whole set keeps an answer rather than none at all.
    if (roots.empty()) roots = mine;

    if (roots.size() == 1) return roots[0];

    for (const AudioProcess& ap : audio)
        for (unsigned long root : roots)
            if (PidInTree(tree, root, ap.pid)) return root;

    // Nothing playing anywhere, so there is nothing to choose on. The lowest
    // id is a stable answer rather than whichever the snapshot listed first.
    return *std::min_element(roots.begin(), roots.end());
}

unsigned long FindProcessIdByName(const std::wstring& exeName)
{
    if (exeName.empty()) return 0;
    const unsigned long pid =
        SelectAppCaptureTarget(EnumProcessTree(), EnumAudioProcesses(), exeName);
    if (pid) return pid;

    // Not by any process's own name, but maybe by the name it gave PipeWire:
    // a sandboxed program, or one that calls itself something its binary is
    // not ("Linda" is python3).
    if (!frpw::Ensure()) return 0;
    for (const frpw::Node& n : frpw::Nodes())
        if (IsAppOutputStream(n) && n.pid && n.pid != (unsigned long)getpid() &&
            (ExeNameMatches(FromUtf8(Basename(n.appName)), exeName) ||
             ExeNameMatches(FromUtf8(Basename(n.appBinary)), exeName)))
            return n.pid;
    return 0;
}

std::vector<unsigned long> SelfAndAbove(const std::vector<ProcessEntry>& all)
{
    std::vector<unsigned long> out;
    unsigned long cur = (unsigned long)getpid();
    for (int hop = 0; hop < 64 && cur; ++hop)
    {
        out.push_back(cur);
        unsigned long parent = 0;
        for (const ProcessEntry& e : all) if (e.pid == cur) { parent = e.parent; break; }
        if (!parent) parent = ProcessParent(cur);   // not ours to list, still ours to walk
        if (!parent) break;
        cur = parent;
    }
    return out;
}

bool WouldCaptureSelf(unsigned long pid)
{
    const unsigned long self = (unsigned long)getpid();
    if (pid == self) return true;

    // Walk our own ancestry: if the target is anywhere above us, a tree
    // capture takes in this process too, and the session captures its own
    // output back into itself. Our own output streams are left out of every
    // capture anyway, but the refusal is the honest answer to give.
    unsigned long cur = self;
    for (int hop = 0; hop < 64 && cur > 1; ++hop)
    {
        const unsigned long parent = ProcessParent(cur);
        if (parent == 0) break;
        if (parent == pid) return true;
        cur = parent;
    }
    return false;
}

// ---------------------------------------------------------------------------
// What is playing
//
// An "audio session" on Windows is an application output stream here: a
// Stream/Output/Audio node. Its process is in its properties or its client's.
// FastRoute's own streams are never listed.
// ---------------------------------------------------------------------------

static void AppendStream(const frpw::Node& n, std::vector<AudioProcess>& out)
{
    AudioProcess ap;
    ap.pid = n.pid;
    ap.exeName = StreamExeName(n);
    ap.displayName = FromUtf8(!n.appName.empty() ? n.appName : n.mediaName);
    if (ap.exeName.empty()) return;
    for (const AudioProcess& e : out)
    {
        if (ap.pid && e.pid == ap.pid) return;
        if (!ap.pid && !e.pid && IEquals(e.exeName, ap.exeName)) return;
    }
    out.push_back(ap);
}

std::vector<AudioProcess> EnumAudioProcesses()
{
    std::vector<AudioProcess> out;
    if (!frpw::Ensure()) return out;
    for (const frpw::Node& n : frpw::Nodes())
        if (IsAppOutputStream(n)) AppendStream(n, out);
    return out;
}

// Linked to that sink now. A stream that is not linked anywhere - a player
// that has not started, or one that has been corked - is going nowhere, and
// will be picked up when it is linked.
std::vector<AudioProcess> EnumAudioProcessesOn(const std::wstring& endpointId)
{
    std::vector<AudioProcess> out;
    if (!frpw::Ensure()) return out;
    const std::string sinkName = ResolveEndpoint(endpointId, true);
    frpw::Node sink;
    if (sinkName.empty() || !frpw::FindNodeByName(sinkName, &sink)) return out;

    const std::vector<frpw::Link> links = frpw::Links();
    for (const frpw::Node& n : frpw::Nodes())
    {
        if (!IsAppOutputStream(n)) continue;
        bool on = false;
        for (const frpw::Link& l : links)
            if (l.outNode == n.id && l.inNode == sink.id) { on = true; break; }
        if (on) AppendStream(n, out);
    }
    return out;
}

// ---------------------------------------------------------------------------
// What an application block offers to capture
// ---------------------------------------------------------------------------

// Each group is put in order within itself, so arrowing down a long list is
// predictable, while the groups stay in the order that puts the likeliest
// answer at the top.
static void SortRange(std::vector<AppCandidate>& v, size_t from)
{
    std::sort(v.begin() + (ptrdiff_t)from, v.end(),
              [](const AppCandidate& a, const AppCandidate& b)
              { return WCaseCompare(a.exeName, b.exeName) < 0; });
}

static bool Contains(const std::vector<unsigned long>& v, unsigned long pid)
{
    for (unsigned long x : v) if (x == pid) return true;
    return false;
}

// One row per program, so a second instance of something already listed adds
// what it knows rather than a duplicate row: the copy with a window supplies
// the title, the copy with an audio stream supplies "playing".
static void AddCandidate(std::vector<AppCandidate>& out, const std::wstring& exe,
                         const std::wstring& display, bool playing, bool running)
{
    if (exe.empty()) return;
    for (AppCandidate& c : out)
        if (IEquals(c.exeName, exe))
        {
            c.playing = c.playing || playing;
            c.running = c.running || running;
            if (c.displayName.empty()) c.displayName = display;
            return;
        }

    AppCandidate c;
    c.exeName = exe;
    c.displayName = display;
    c.playing = playing;
    c.running = running;
    out.push_back(c);
}

std::vector<AppCandidate> AppCandidates(const std::vector<std::wstring>& ticked,
                                        bool everything)
{
    std::vector<AppCandidate> out;
    const std::vector<ProcessEntry> all = EnumProcessTree();
    const std::vector<unsigned long> ours = SelfAndAbove(all);

    // What is playing, which is what someone looking for a program they can
    // hear will look for first.
    for (const AudioProcess& p : EnumAudioProcesses())
    {
        if (p.pid && Contains(ours, p.pid)) continue;
        AddCandidate(out, p.exeName, p.displayName, true, true);
    }
    SortRange(out, 0);

    // Then what is on screen. EnumWindowedApps has left us out already.
    size_t mark = out.size();
    for (const AudioProcess& p : EnumWindowedApps())
        AddCandidate(out, p.exeName, p.displayName, false, true);
    SortRange(out, mark);

    if (everything)
    {
        mark = out.size();
        for (const ProcessEntry& e : all)
        {
            if (Contains(ours, e.pid)) continue;
            AddCandidate(out, e.exeName, std::wstring(), false, true);
        }
        SortRange(out, mark);
    }

    // And last the block's own choices, whether or not they are anywhere to be
    // found. One that is running without a window or a sound is still running,
    // and saying so is the difference between "wait for it" and "check the
    // name".
    for (const std::wstring& t : ticked)
    {
        bool runs = false;
        for (const ProcessEntry& e : all) if (ExeNameMatches(e.exeName, t)) runs = true;
        AddCandidate(out, t, std::wstring(), false, runs);
    }

    return out;
}
