#include "backend.h"
#include "util.h"

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>

#include <mutex>
#include <condition_variable>
#include <algorithm>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// The foreground application
//
// An application block can be pointed at whatever is in front rather than at a
// process by name. That sounds like one look at _NET_ACTIVE_WINDOW, and it is
// not, for two reasons.
//
// The first is that by the time a session starts, FastRoute is very often what
// is in front: the user pressed Ctrl+R in the FastRoute window. Sampling then
// gives the wrong answer every time. So the foreground is *tracked* as it
// changes, and what a block asks for is the last application that was in front
// and could actually be captured - which is exactly what someone means when
// they set this up, hide FastRoute, and start the session from a hotkey.
//
// The second is that a good deal of what comes to the front is not an
// application at all. The panel, the desktop, the window manager's own
// switcher and the notification bubbles all take the focus, and treating them
// as the new target would mean losing the audio you were listening to every
// time you pressed a key. They are ignored, and the last real application
// stands.
//
// This is X11: the window manager says which window is active in the root
// window's _NET_ACTIVE_WINDOW property, and each window says which process it
// belongs to in _NET_WM_PID. On a Wayland session with no X server there is
// nothing to watch; the tracking simply never records anything, and a
// foreground block says there is no application to capture.
// ---------------------------------------------------------------------------

namespace {

std::mutex g_lock;
unsigned long g_pid = 0;
std::wstring  g_name;

// The shell's own surfaces, by window type or by window class. These come to
// the front constantly and are never what someone means by "the application I
// am listening to".
bool ShellClass(const std::wstring& cls)
{
    static const wchar_t* kShell[] = {
        L"_NET_WM_WINDOW_TYPE_DESKTOP",     // the desktop (Caja draws MATE's)
        L"_NET_WM_WINDOW_TYPE_DOCK",        // panels and docks
        L"_NET_WM_WINDOW_TYPE_NOTIFICATION",
        L"_NET_WM_WINDOW_TYPE_TOOLTIP",
        L"_NET_WM_WINDOW_TYPE_POPUP_MENU",
        L"_NET_WM_WINDOW_TYPE_DROPDOWN_MENU",
        L"_NET_WM_WINDOW_TYPE_MENU",
        L"desktop_window",                  // Caja's desktop, by class
        L"Mate-panel", L"Xfce4-panel", L"Plasmashell",
        L"Marco",                           // MATE's window manager (Alt+Tab)
    };
    for (const wchar_t* s : kShell) if (IEquals(cls, s)) return true;
    return false;
}

// Likewise by process, for the shell surfaces that have ordinary looking
// windows.
bool ShellProcess(const std::wstring& exe)
{
    static const wchar_t* kShell[] = {
        L"mate-panel", L"marco", L"mate-screensaver", L"mate-notification-daemon",
        L"notification-daemon", L"wnck-applet", L"mate-settings-daemon",
        L"xfce4-panel", L"xfdesktop", L"xfwm4", L"plasmashell", L"kwin_x11",
        L"gnome-shell", L"metacity", L"mutter", L"budgie-panel", L"lxpanel",
        L"lxqt-panel", L"cinnamon", L"openbox", L"xscreensaver",
    };
    for (const wchar_t* s : kShell) if (IEquals(exe, s)) return true;
    return false;
}

// ---- X11 plumbing ---------------------------------------------------------

// A window can disappear between being named and being asked about, and
// Xlib's default answer to that is to exit the process. Errors on our own
// connections are expected and ignored; anybody else's go to whoever was
// handling them before (GTK, in the application).
std::mutex g_dispLock;
std::vector<Display*> g_ourDisplays;
XErrorHandler g_prevHandler = nullptr;
bool g_handlerSet = false;

int OnXError(Display* d, XErrorEvent* e)
{
    {
        std::lock_guard<std::mutex> g(g_dispLock);
        if (std::find(g_ourDisplays.begin(), g_ourDisplays.end(), d) != g_ourDisplays.end())
            return 0;
    }
    return g_prevHandler ? g_prevHandler(d, e) : 0;
}

Display* OpenDisplay()
{
    static std::once_flag once;
    std::call_once(once, [] { XInitThreads(); });
    Display* d = XOpenDisplay(nullptr);
    if (!d) return nullptr;
    std::lock_guard<std::mutex> g(g_dispLock);
    g_ourDisplays.push_back(d);
    if (!g_handlerSet)
    {
        g_prevHandler = XSetErrorHandler(OnXError);
        g_handlerSet = true;
    }
    return d;
}

void CloseDisplay(Display* d)
{
    if (!d) return;
    XCloseDisplay(d);
    std::lock_guard<std::mutex> g(g_dispLock);
    g_ourDisplays.erase(std::remove(g_ourDisplays.begin(), g_ourDisplays.end(), d),
                        g_ourDisplays.end());
}

// The connection for one-off questions, opened on first use and kept. The
// watcher has its own, because it sits in an event loop.
std::mutex g_queryLock;
Display* g_query = nullptr;
bool g_queryTried = false;

Display* QueryDisplay()
{
    if (!g_query && !g_queryTried)
    {
        g_queryTried = true;
        g_query = OpenDisplay();
    }
    return g_query;
}

bool GetCardinal(Display* d, Window w, const char* prop, unsigned long* out)
{
    Atom a = XInternAtom(d, prop, False);
    Atom type;
    int format;
    unsigned long n = 0, after = 0;
    unsigned char* data = nullptr;
    if (XGetWindowProperty(d, w, a, 0, 1, False, AnyPropertyType, &type, &format, &n,
                           &after, &data) != Success || !data)
        return false;
    bool ok = (n >= 1 && format == 32);
    if (ok) *out = ((unsigned long*)data)[0];
    XFree(data);
    return ok;
}

std::vector<unsigned long> GetList(Display* d, Window w, const char* prop)
{
    std::vector<unsigned long> out;
    Atom a = XInternAtom(d, prop, False);
    Atom type;
    int format;
    unsigned long n = 0, after = 0;
    unsigned char* data = nullptr;
    if (XGetWindowProperty(d, w, a, 0, 4096, False, AnyPropertyType, &type, &format, &n,
                           &after, &data) != Success || !data)
        return out;
    if (format == 32)
        for (unsigned long i = 0; i < n; ++i) out.push_back(((unsigned long*)data)[i]);
    XFree(data);
    return out;
}

std::wstring AtomName(Display* d, Atom a)
{
    char* nm = XGetAtomName(d, a);
    if (!nm) return std::wstring();
    std::wstring s = FromUtf8(nm);
    XFree(nm);
    return s;
}

std::wstring Title(Display* d, Window w)
{
    Atom utf8 = XInternAtom(d, "UTF8_STRING", False);
    Atom netName = XInternAtom(d, "_NET_WM_NAME", False);
    Atom type;
    int format;
    unsigned long n = 0, after = 0;
    unsigned char* data = nullptr;
    std::wstring out;
    if (XGetWindowProperty(d, w, netName, 0, 1024, False, utf8, &type, &format, &n,
                           &after, &data) == Success && data)
    {
        if (format == 8 && n) out = FromUtf8(std::string((const char*)data, n));
        XFree(data);
    }
    if (out.empty())
    {
        XTextProperty tp;
        if (XGetWMName(d, w, &tp) && tp.value)
        {
            out = FromUtf8(std::string((const char*)tp.value, tp.nitems));
            XFree(tp.value);
        }
    }
    return out;
}

bool HasState(Display* d, Window w, const char* state)
{
    Atom want = XInternAtom(d, state, False);
    for (unsigned long a : GetList(d, w, "_NET_WM_STATE"))
        if (a == want) return true;
    return false;
}

// The process an application block should capture for `w`, with its name, or
// false when that window is not an application this can capture.
bool TargetFor(Display* d, Window w, unsigned long* pidOut, std::wstring* nameOut)
{
    if (!d || !w) return false;
    if (w == DefaultRootWindow(d)) return false;

    unsigned long pid = 0;
    if (!GetCardinal(d, w, "_NET_WM_PID", &pid) || !pid) return false;

    const std::wstring name = ProcessExeName(pid);
    if (name.empty()) return false;

    for (unsigned long t : GetList(d, w, "_NET_WM_WINDOW_TYPE"))
        if (!ForegroundCandidate(AtomName(d, (Atom)t), name)) return false;

    XClassHint hint;
    if (XGetClassHint(d, w, &hint))
    {
        const std::wstring resName = hint.res_name ? FromUtf8(hint.res_name) : std::wstring();
        const std::wstring resClass = hint.res_class ? FromUtf8(hint.res_class) : std::wstring();
        if (hint.res_name) XFree(hint.res_name);
        if (hint.res_class) XFree(hint.res_class);
        if (!ForegroundCandidate(resName, name) || !ForegroundCandidate(resClass, name))
            return false;
    }
    else if (!ForegroundCandidate(std::wstring(), name))
        return false;

    // Never FastRoute, and never anything above it: a tree capture would take
    // this process with it and the session would capture its own output.
    if (WouldCaptureSelf(pid)) return false;

    *pidOut = pid;
    *nameOut = name;
    return true;
}

Window ActiveWindow(Display* d)
{
    unsigned long w = 0;
    if (!GetCardinal(d, DefaultRootWindow(d), "_NET_ACTIVE_WINDOW", &w)) return 0;
    return (Window)w;
}

void NoteOn(Display* d, Window w)
{
    unsigned long pid = 0;
    std::wstring name;
    if (!TargetFor(d, w, &pid, &name)) return;   // not an application; keep the last

    std::lock_guard<std::mutex> g(g_lock);
    g_pid = pid;
    g_name = name;
}

// ---- the watcher ----------------------------------------------------------
std::thread g_watch;
int g_wakeFd = -1;

void WatchMain()
{
    Display* d = OpenDisplay();
    if (!d) return;                     // no X server: nothing to track
    const Window root = DefaultRootWindow(d);
    const Atom active = XInternAtom(d, "_NET_ACTIVE_WINDOW", False);
    XSelectInput(d, root, PropertyChangeMask);

    // Whatever is in front right now counts too, so a session started before
    // the first switch still has something to work with.
    NoteOn(d, ActiveWindow(d));

    for (;;)
    {
        while (XPending(d))
        {
            XEvent ev;
            XNextEvent(d, &ev);
            if (ev.type == PropertyNotify && ev.xproperty.atom == active)
                NoteOn(d, ActiveWindow(d));
        }
        pollfd fds[2] = { { ConnectionNumber(d), POLLIN, 0 }, { g_wakeFd, POLLIN, 0 } };
        if (poll(fds, 2, -1) < 0 && errno != EINTR) break;
        if (fds[1].revents & POLLIN) break;
        if (fds[0].revents & (POLLERR | POLLHUP)) break;
    }
    CloseDisplay(d);
}

}   // namespace

std::vector<AudioProcess> EnumWindowedApps()
{
    std::vector<AudioProcess> out;
    std::lock_guard<std::mutex> q(g_queryLock);
    Display* d = QueryDisplay();
    if (!d) return out;

    // The window manager's own list of the windows a person would say are on
    // screen. Transient windows (dialogs belonging to one already counted) and
    // ones that ask to be left off the taskbar are left off here too.
    for (unsigned long w : GetList(d, DefaultRootWindow(d), "_NET_CLIENT_LIST"))
    {
        Window owner = 0;
        if (XGetTransientForHint(d, (Window)w, &owner) && owner) continue;
        if (HasState(d, (Window)w, "_NET_WM_STATE_SKIP_TASKBAR")) continue;
        const std::wstring title = Title(d, (Window)w);
        if (title.empty()) continue;

        unsigned long pid = 0;
        std::wstring name;
        if (!TargetFor(d, (Window)w, &pid, &name)) continue;

        bool dup = false;
        for (const AudioProcess& e : out) if (e.pid == pid) dup = true;
        if (dup) continue;

        AudioProcess ap;
        ap.pid = pid;
        ap.exeName = name;
        ap.displayName = title;
        out.push_back(ap);
    }
    return out;
}

bool ForegroundCandidate(const std::wstring& windowClass, const std::wstring& exeName)
{
    if (exeName.empty()) return false;
    if (ShellClass(windowClass)) return false;
    if (ShellProcess(exeName)) return false;
    return true;
}

void ForegroundNote(unsigned long window)
{
    std::lock_guard<std::mutex> q(g_queryLock);
    Display* d = QueryDisplay();
    if (d) NoteOn(d, (Window)window);
}

void ForegroundSample()
{
    std::lock_guard<std::mutex> q(g_queryLock);
    Display* d = QueryDisplay();
    if (d) NoteOn(d, ActiveWindow(d));
}

void ForegroundWatchStart()
{
    if (g_watch.joinable()) return;
    g_wakeFd = eventfd(0, EFD_CLOEXEC);
    if (g_wakeFd < 0) return;
    g_watch = std::thread(WatchMain);
}

void ForegroundWatchStop()
{
    if (!g_watch.joinable()) return;
    uint64_t one = 1;
    if (write(g_wakeFd, &one, sizeof(one)) < 0) {}
    g_watch.join();
    close(g_wakeFd);
    g_wakeFd = -1;
}

bool ForegroundApp(unsigned long* pid, std::wstring* name)
{
    bool empty;
    {
        std::lock_guard<std::mutex> g(g_lock);
        empty = (g_pid == 0);
    }
    // Nothing recorded means the watcher is not running, so take a reading
    // now. It is better than nothing: it fails only when FastRoute itself is
    // in front, which is the case the tracking exists for.
    if (empty) ForegroundSample();

    std::lock_guard<std::mutex> g(g_lock);
    if (!g_pid) return false;

    // A remembered process that has since exited is no target at all.
    if (!ProcessAlive(g_pid))
    {
        g_pid = 0;
        g_name.clear();
        return false;
    }

    if (pid) *pid = g_pid;
    if (name) *name = g_name;
    return true;
}

// ---------------------------------------------------------------------------
// An application block pointed at the foreground rather than at a name.
//
// It owns an ordinary application capture and swaps it for another one when
// the target changes. Read() forwards straight through, so there is no second
// buffer and no latency beyond what the inner capture already has.
//
// Opening a capture takes PipeWire's lock, so it is always done on the
// watcher thread with no lock of ours held; our lock is taken only to
// exchange the pointer. Read() runs on the audio clock and must never wait
// for a stream to open.
// ---------------------------------------------------------------------------
namespace {

class ForegroundCapture : public CaptureSource
{
public:
    ForegroundCapture(bool follow, int rate)
        : CaptureSource(rate), m_follow(follow) {}
    ~ForegroundCapture() override { Stop(); }

    bool Start(std::wstring* err) override
    {
        unsigned long pid = 0;
        std::wstring name;
        const bool have = ForegroundApp(&pid, &name);

        if (!have && !m_follow)
        {
            if (err) *err =
                L"There is no application to capture: nothing has been in front "
                L"of FastRoute since it started, or what is in front cannot be "
                L"captured. Switch to the application you want, then run the "
                L"session - a global hotkey is the usual way, so FastRoute "
                L"itself does not have to come to the front to do it.";
            return false;
        }

        m_stop = false;

        // The first target is resolved here rather than on the thread, so that
        // a session which cannot start says so instead of starting silent.
        if (have && !Retarget(pid, name, err) && !m_follow)
            return false;

        m_thread = std::thread([this] { WatchLoop(); });
        return true;
    }

    void Stop() override
    {
        {
            std::lock_guard<std::mutex> g(m_wakeLock);
            m_stop = true;
            m_wakeCv.notify_one();
        }
        if (m_thread.joinable()) m_thread.join();

        std::unique_ptr<CaptureSource> dying;
        {
            std::lock_guard<std::mutex> g(m_lock);
            dying = std::move(m_inner);
        }
        dying.reset();
    }

    // Enabling a block is a fresh decision about what is in front, the same as
    // starting the session is. Following blocks are already keeping up.
    void Configure(const Block& b) override
    {
        const bool was = m_enabled;
        m_enabled = b.enabled;
        if (!m_follow && b.enabled && !was)
        {
            std::lock_guard<std::mutex> g(m_wakeLock);
            m_recheck = true;
            m_wakeCv.notify_one();
        }
    }

    std::wstring TargetName() const override
    {
        std::lock_guard<std::mutex> g(m_lock);
        return m_inner ? m_name : std::wstring();
    }

    size_t Read(float* dst, size_t frames) override
    {
        std::lock_guard<std::mutex> g(m_lock);
        if (m_inner) return m_inner->Read(dst, frames);
        std::fill(dst, dst + frames * kChannels, 0.0f);
        return frames;
    }

    size_t Backlog() override
    {
        std::lock_guard<std::mutex> g(m_lock);
        return m_inner ? m_inner->Backlog() : 0;
    }

    unsigned PacketFrames() const override
    {
        std::lock_guard<std::mutex> g(m_lock);
        return m_inner ? m_inner->PacketFrames() : 0;
    }

    unsigned Glitches() const override
    {
        std::lock_guard<std::mutex> g(m_lock);
        // Only the current capture's. Retiring one capture and opening
        // another is a discontinuity by definition, and counting it as a
        // dropout would report a fault where there is only a decision.
        return m_inner ? m_inner->Glitches() : 0;
    }

    unsigned long long FramesIn() const override
    {
        std::lock_guard<std::mutex> g(m_lock);
        return m_inner ? m_inner->FramesIn() : 0;
    }

    unsigned long long FramesOut() const override
    {
        std::lock_guard<std::mutex> g(m_lock);
        return m_inner ? m_inner->FramesOut() : 0;
    }

    double Ratio() const override
    {
        std::lock_guard<std::mutex> g(m_lock);
        return m_inner ? m_inner->Ratio() : 1.0;
    }

    void Resync() override
    {
        std::lock_guard<std::mutex> g(m_lock);
        if (m_inner) m_inner->Resync();
    }

private:
    // Opens a capture on `pid` and puts it in place of whatever is there.
    bool Retarget(unsigned long pid, const std::wstring& name, std::wstring* err)
    {
        std::unique_ptr<CaptureSource> next = MakeProcessLoopback(pid, m_rate);
        std::wstring why;
        if (!next || !next->Start(&why))
        {
            if (err) *err = why.empty()
                ? FormatW(L"%s cannot be captured.", name.c_str()) : why;
            return false;
        }
        next->Resync();

        std::unique_ptr<CaptureSource> dying;
        {
            std::lock_guard<std::mutex> g(m_lock);
            dying = std::move(m_inner);
            m_inner = std::move(next);
            m_pid = pid;
            m_name = name;
        }
        dying.reset();      // closes its streams, outside the lock
        return true;
    }

    void WatchLoop()
    {
        std::unique_lock<std::mutex> lk(m_wakeLock);
        while (!m_stop)
        {
            // A following block looks again on a timer; a one-shot block only
            // wakes when it is told to, which is when it is switched back on.
            if (m_follow)
                m_wakeCv.wait_for(lk, std::chrono::milliseconds(kFollowIntervalMs),
                                  [this] { return m_stop.load(); });
            else
                m_wakeCv.wait(lk, [this] { return m_stop.load() || m_recheck; });
            if (m_stop) break;
            if (!m_follow)
            {
                if (!m_recheck) continue;
                m_recheck = false;
            }
            lk.unlock();

            unsigned long pid = 0;
            std::wstring name;
            if (ForegroundApp(&pid, &name))      // else nothing to move to
            {
                bool same;
                {
                    std::lock_guard<std::mutex> g(m_lock);
                    same = (m_inner && pid == m_pid);   // already on it
                }
                std::wstring err;
                if (!same && !Retarget(pid, name, &err) && !err.empty())
                    LogError(FormatW(L"Could not capture %s: %s", name.c_str(), err.c_str()));
            }
            lk.lock();
        }
    }

    static const int kFollowIntervalMs = 250;

    const bool m_follow;
    bool m_enabled = true;
    bool m_recheck = false;              // under m_wakeLock

    std::unique_ptr<CaptureSource> m_inner;
    unsigned long m_pid = 0;
    std::wstring  m_name;
    mutable std::mutex m_lock;
    std::mutex m_wakeLock;
    std::condition_variable m_wakeCv;
};

}   // namespace

std::unique_ptr<CaptureSource> MakeForegroundCapture(bool follow, int rate)
{
    return std::unique_ptr<CaptureSource>(new ForegroundCapture(follow, rate));
}
