#include "ui/common.h"
#include "plugins/plugins.h"

#include <wx/cmdline.h>
#include <wx/snglinst.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <memory>

#include <csignal>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <glib-unix.h>
#include <X11/Xlib.h>
// Xlib defines Status as a macro, which would break Engine::Status.
#ifdef Status
#undef Status
#endif

#include "audio/virtual.h"

wxWindow* g_mainWnd = nullptr;

// ---------------------------------------------------------------------------
// Before GTK
//
// Plugin editors are X11 windows embedded in ours, and the global hotkeys are
// X11 grabs, so FastRoute wants GTK on X11 even in a Wayland session (where it
// runs through XWayland). A GDK_BACKEND set by hand is left alone.
//
// Xlib is told to be thread safe before anything opens a display: plugin
// editors and the foreground tracking talk to X from threads of their own.
// ---------------------------------------------------------------------------
static int PrepareForGtk()
{
    setenv("GDK_BACKEND", "x11", 0);
    XInitThreads();
    return 0;
}
[[maybe_unused]] static const int s_prepared = PrepareForGtk();

// ---------------------------------------------------------------------------
// One instance at a time
//
// Two FastRoutes on one machine fight over everything that matters. Both read
// sessions.json when they start and both write it when they exit, so whichever
// exits last wins and the other's edits are gone. A global hotkey can only be
// grabbed once, so the second copy's silently do nothing. And two copies of
// one session open the same devices twice, which for an application block
// means capturing the same audio twice into two different places.
//
// So the second one hands over rather than refusing: it asks the copy already
// running to show itself and exits without a word. That is what somebody who
// has just launched FastRoute again wanted anyway - the usual reason for doing
// it is that the window was hidden to the notification area.
//
// The lock is wxSingleInstanceChecker's, and the request goes over a Unix
// socket in $XDG_RUNTIME_DIR, which is private to the logged-in user: two
// people signed into the same machine have their own settings and their own
// devices, and neither is the other's second instance.
// ---------------------------------------------------------------------------

static std::string RuntimeDir()
{
    const char* d = getenv("XDG_RUNTIME_DIR");
    if (d && *d) return d;
    return "/tmp";
}

static std::string SocketPath()
{
    return RuntimeDir() + "/FastRoute-" + std::to_string((unsigned long)getuid()) + ".sock";
}

// Asks the copy already running to show itself. False when it could not be
// reached at all.
static bool AskRunningCopyToShow()
{
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const std::string path = SocketPath();
    strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    bool ok = connect(fd, (sockaddr*)&addr, sizeof(addr)) == 0;
    if (ok) ok = write(fd, "show\n", 5) == 5;
    close(fd);
    return ok;
}

static int g_listenFd = -1;
static guint g_listenWatch = 0;

static gboolean OnShowRequest(gint fd, GIOCondition, gpointer)
{
    int c = accept4(fd, nullptr, nullptr, SOCK_CLOEXEC);
    if (c < 0) return G_SOURCE_CONTINUE;
    // The other copy writes one short line and goes; a moment is plenty.
    timeval tv{ 0, 300000 };
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char buf[32] = { 0 };
    const ssize_t n = read(c, buf, sizeof(buf) - 1);
    close(c);
    if (n > 0 && strncmp(buf, "show", 4) == 0 && g_mainWnd)
    {
        if (IsHiddenToTray()) ShowFromTray(g_mainWnd);
        else                  PresentWindow(g_mainWnd);
    }
    return G_SOURCE_CONTINUE;
}

static void ListenForShowRequests()
{
    const std::string path = SocketPath();
    // Whatever is there is left over from a copy that did not exit cleanly:
    // the instance lock says nobody else is running.
    unlink(path.c_str());

    g_listenFd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (g_listenFd < 0) return;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    if (bind(g_listenFd, (sockaddr*)&addr, sizeof(addr)) != 0 || listen(g_listenFd, 4) != 0)
    {
        LogError(FromUtf8("FastRoute could not listen on " + path + ": " + strerror(errno) +
                          ". Starting it again will not bring this copy back."));
        close(g_listenFd);
        g_listenFd = -1;
        return;
    }
    chmod(path.c_str(), 0600);
    g_listenWatch = g_unix_fd_add(g_listenFd, G_IO_IN, OnShowRequest, nullptr);
}

static void StopListening()
{
    if (g_listenWatch) { g_source_remove(g_listenWatch); g_listenWatch = 0; }
    if (g_listenFd >= 0)
    {
        close(g_listenFd);
        g_listenFd = -1;
        unlink(SocketPath().c_str());
    }
}

// ---------------------------------------------------------------------------
// Being told to go
//
// Logging out, or a kill from a terminal, sends SIGTERM (or SIGHUP, or SIGINT
// from Ctrl+C). Taken as an exit without the question: nobody is there to
// answer it, and going through the main window's close is what stops the
// sessions, closes any recording properly and saves the document.
// ---------------------------------------------------------------------------
static gboolean OnTerminate(gpointer)
{
    // A dialog may be open, running a loop of its own that the main window's
    // close would sit behind. Each is cancelled first, and the window closed
    // once they have all unwound.
    for (wxWindow* w : wxTopLevelWindows)
        if (auto* d = wxDynamicCast(w, wxDialog))
            if (d->IsModal()) d->EndModal(wxID_CANCEL);
    if (wxTheApp)
        wxTheApp->CallAfter([] {
            if (g_mainWnd) g_mainWnd->Close(true);
            else           wxTheApp->ExitMainLoop();
        });
    return G_SOURCE_CONTINUE;
}

// ---------------------------------------------------------------------------

class FastRouteApp : public wxApp
{
public:
    bool OnInit() override;
    int  OnRun() override;
    int  OnExit() override;
    int  FilterEvent(wxEvent& event) override;
    bool OnExceptionInMainLoop() override;

    void OnInitCmdLine(wxCmdLineParser& parser) override
    {
        wxApp::OnInitCmdLine(parser);
        parser.AddSwitch("", "hidden",
                         "start with the main window hidden in the notification area");
    }
    bool OnCmdLineParsed(wxCmdLineParser& parser) override
    {
        m_startHidden = parser.Found("hidden");
        return wxApp::OnCmdLineParsed(parser);
    }

private:
    void SchedulePump(int ms);

    std::unique_ptr<wxSingleInstanceChecker> m_instance;
    bool m_handedOver = false;
    bool m_startHidden = false;
    wxTimer m_pump;
};

bool FastRouteApp::OnInit()
{
    wxDISABLE_ASSERTS_IN_RELEASE_BUILD();
    SetAppName("FastRoute");
    if (!wxApp::OnInit()) return false;

    // Before anything is loaded or opened: there is nothing to undo if this
    // copy is not the one that carries on.
    m_instance = std::make_unique<wxSingleInstanceChecker>();
    if (m_instance->Create("FastRoute-" + wxGetUserId(), wxString(RuntimeDir())) &&
        m_instance->IsAnotherRunning())
    {
        if (!AskRunningCopyToShow())
            fprintf(stderr, "FastRoute is already running, but did not answer.\n");
        m_handedOver = true;
        return true;
    }
    ListenForShowRequests();
    g_unix_signal_add(SIGTERM, OnTerminate, nullptr);
    g_unix_signal_add(SIGHUP, OnTerminate, nullptr);
    g_unix_signal_add(SIGINT, OnTerminate, nullptr);

    g_store.Load();

    // The global keys need an X connection of their own. Without one FastRoute
    // still runs; the error log says why there are no global keys.
    HotkeysStart();

    // Before any session starts, so a block pointed at a virtual device finds
    // it there. A failure is not fatal: the sessions that do not use one run.
    {
        std::wstring err;
        if (!VirtualDevicesSync(g_store.settings.virtualDevices, &err))
            LogError(err.empty() ? L"The virtual devices could not be set up in PipeWire."
                                 : err);
    }

    wxFrame* main = CreateMainWindow();
    SetTopWindow(main);

    // Hidden from the start, when the settings or the command line ask for
    // it: the window is never shown at all rather than shown and then taken
    // away, which would flash on screen and, worse, take the focus from
    // whatever the user was doing.
    //
    // There is a way back even if the hotkey is off and the notification area
    // icon will not go in: launching FastRoute again asks the copy already
    // running to show itself rather than starting beside it.
    if (g_store.settings.startHidden || m_startHidden) HideToTray(main);
    else
    {
        main->Show();
        PresentWindow(main);
    }

    RunStartupSessions();

    // Plugin editors run on this thread and need its loop: see SchedulePump.
    m_pump.SetOwner(this);
    Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
        if (PluginsPumpIntervalMs() >= 0) PluginsPumpMainThread();
        SchedulePump(PluginsPumpIntervalMs());
    });
    SchedulePump(PluginsPumpIntervalMs());
    return true;
}

// A CLAP or VST3 editor hands the host file descriptors to watch and timers to
// fire, on the UI thread. While any are registered the pump runs every ten
// milliseconds or so (sooner if a timer is due); with none it only looks in
// now and then for an editor having been opened, rather than waking the
// machine a hundred times a second for nothing.
void FastRouteApp::SchedulePump(int ms)
{
    int next = ms < 0 ? 100 : (ms < 1 ? 1 : (ms > 10 ? 10 : ms));
    m_pump.StartOnce(next);
}

int FastRouteApp::OnRun()
{
    if (m_handedOver) return 0;
    return wxApp::OnRun();
}

int FastRouteApp::OnExit()
{
    m_pump.Stop();
    if (!m_handedOver)
    {
        // The main window's close handler has stopped every session and saved
        // the document already; this is what is left of the outside world.
        HotkeysStop();
        VirtualDevicesShutdown();
        StopListening();
    }
    // Last, so that a FastRoute started while this one is shutting down cannot
    // come up and read sessions.json while it is still being written.
    m_instance.reset();
    return wxApp::OnExit();
}

int FastRouteApp::FilterEvent(wxEvent& event)
{
    // Window scoped hotkeys go first: they are only read while one of our
    // own windows is in front, and the focused control would otherwise take
    // the key before anything had a chance to look at it.
    const wxEventType t = event.GetEventType();
    if (t == wxEVT_CHAR_HOOK)
    {
        if (HandleWindowHotkey(static_cast<wxKeyEvent&>(event))) return Event_Processed;
    }
    else if (t == wxEVT_KEY_UP)
        HandleWindowKeyUp(static_cast<wxKeyEvent&>(event));
    return Event_Skip;
}

// An exception that reaches the event loop: log it, say so, and carry on
// rather than ending the program and stopping every session with it.
bool FastRouteApp::OnExceptionInMainLoop()
{
    std::wstring what = L"unknown exception";
    try { throw; }
    catch (const std::exception& e) { what = FromUtf8(e.what()); }
    catch (...) {}
    ErrorBox(g_mainWnd, L"Something went wrong: " + what +
                        L"\n\nFastRoute will keep running.");
    return true;
}

wxIMPLEMENT_APP(FastRouteApp);
