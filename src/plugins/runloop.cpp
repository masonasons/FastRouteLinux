#include "plugins.h"
#include "runloop.h"
#include "../util.h"

#include <poll.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

// See runloop.h for what this is and why it is here.

namespace {

struct FdEntry
{
    void* owner;
    const void* key;
    int fd;
    int events;
    std::function<void(int, int)> cb;
    unsigned serial;         // tells a re-registered descriptor from the old one
};

struct TimerEntry
{
    void* owner;
    const void* key;
    unsigned id;
    unsigned periodMs;
    unsigned long long due;  // TickMs() at which it next fires
    std::function<void()> cb;
};

struct PostEntry
{
    void* owner;
    std::function<void()> cb;
};

// Recursive, because a callback is made with it held and the first thing a
// plugin does in a callback is often to register or unregister something.
std::recursive_mutex g_lock;
std::vector<FdEntry> g_fds;
std::vector<TimerEntry> g_timers;
unsigned g_nextTimer = 1;
unsigned g_serial = 1;

// Posts come from any thread, the audio thread included, so they have a lock
// of their own that is never held across a call into a plugin. Taking g_lock
// there would make a plugin wait on its own editor's callback.
std::mutex g_postLock;
std::vector<PostEntry> g_posts;
std::atomic<bool> g_havePosts{ false };

}   // namespace

bool RunLoopIsMainThread()
{
    // The main thread's id is the process id on Linux. Asking that, rather
    // than remembering whichever thread happened to get here first, keeps the
    // answer right however the first plugin came to be loaded.
    return (pid_t)syscall(SYS_gettid) == getpid();
}

void RunLoopAddFd(void* owner, const void* key, int fd, int events,
                  std::function<void(int, int)> cb)
{
    std::lock_guard<std::recursive_mutex> g(g_lock);
    for (FdEntry& e : g_fds)
        if (e.owner == owner && e.fd == fd && e.key == key)
        {
            e.events = events;
            e.cb = std::move(cb);
            return;
        }
    g_fds.push_back(FdEntry{ owner, key, fd, events, std::move(cb), g_serial++ });
}

void RunLoopModifyFd(void* owner, int fd, int events)
{
    std::lock_guard<std::recursive_mutex> g(g_lock);
    for (FdEntry& e : g_fds)
        if (e.owner == owner && e.fd == fd) e.events = events;
}

void RunLoopRemoveFd(void* owner, int fd)
{
    std::lock_guard<std::recursive_mutex> g(g_lock);
    g_fds.erase(std::remove_if(g_fds.begin(), g_fds.end(),
                               [&](const FdEntry& e) { return e.owner == owner && e.fd == fd; }),
                g_fds.end());
}

void RunLoopRemoveFdsByKey(void* owner, const void* key)
{
    std::lock_guard<std::recursive_mutex> g(g_lock);
    g_fds.erase(std::remove_if(g_fds.begin(), g_fds.end(),
                               [&](const FdEntry& e) { return e.owner == owner && e.key == key; }),
                g_fds.end());
}

unsigned RunLoopAddTimer(void* owner, const void* key, unsigned periodMs,
                         std::function<void()> cb)
{
    std::lock_guard<std::recursive_mutex> g(g_lock);
    // A zero period would be a timer that is always due, which is a busy loop
    // by another name. The pump runs every ten milliseconds or so anyway.
    if (periodMs < 1) periodMs = 1;
    const unsigned id = g_nextTimer++;
    if (g_nextTimer == 0) g_nextTimer = 1;
    g_timers.push_back(TimerEntry{ owner, key, id, periodMs, TickMs() + periodMs, std::move(cb) });
    return id;
}

bool RunLoopRemoveTimer(void* owner, unsigned id)
{
    std::lock_guard<std::recursive_mutex> g(g_lock);
    const size_t before = g_timers.size();
    g_timers.erase(std::remove_if(g_timers.begin(), g_timers.end(),
                                  [&](const TimerEntry& t) { return t.owner == owner && t.id == id; }),
                   g_timers.end());
    return g_timers.size() != before;
}

void RunLoopRemoveTimersByKey(void* owner, const void* key)
{
    std::lock_guard<std::recursive_mutex> g(g_lock);
    g_timers.erase(std::remove_if(g_timers.begin(), g_timers.end(),
                                  [&](const TimerEntry& t) { return t.owner == owner && t.key == key; }),
                   g_timers.end());
}

void RunLoopPost(void* owner, std::function<void()> cb)
{
    std::lock_guard<std::mutex> g(g_postLock);
    for (const PostEntry& p : g_posts)
        if (p.owner == owner) return;
    g_posts.push_back(PostEntry{ owner, std::move(cb) });
    g_havePosts.store(true);
}

void RunLoopRemoveOwner(void* owner)
{
    std::lock_guard<std::recursive_mutex> g(g_lock);
    g_fds.erase(std::remove_if(g_fds.begin(), g_fds.end(),
                               [&](const FdEntry& e) { return e.owner == owner; }),
                g_fds.end());
    g_timers.erase(std::remove_if(g_timers.begin(), g_timers.end(),
                                  [&](const TimerEntry& t) { return t.owner == owner; }),
                   g_timers.end());
    std::lock_guard<std::mutex> p(g_postLock);
    g_posts.erase(std::remove_if(g_posts.begin(), g_posts.end(),
                                 [&](const PostEntry& e) { return e.owner == owner; }),
                  g_posts.end());
}

void PluginsPumpMainThread()
{
    std::lock_guard<std::recursive_mutex> g(g_lock);

    // --- descriptors ---------------------------------------------------------
    // Polled with a zero timeout: this runs on the UI thread, and the wait
    // between pumps is the UI's timer, not ours.
    if (!g_fds.empty())
    {
        std::vector<pollfd> pfds;
        std::vector<unsigned> serials;
        for (const FdEntry& e : g_fds)
        {
            pollfd p{};
            p.fd = e.fd;
            p.events = (short)(e.events & (POLLIN | POLLOUT | POLLPRI));
            pfds.push_back(p);
            serials.push_back(e.serial);
        }
        if (poll(pfds.data(), (nfds_t)pfds.size(), 0) > 0)
        {
            for (size_t i = 0; i < pfds.size(); ++i)
            {
                if (!pfds[i].revents) continue;
                // Looked up again rather than used by index: an earlier
                // callback may have unregistered this one, or anything else.
                for (size_t k = 0; k < g_fds.size(); ++k)
                {
                    if (g_fds[k].serial != serials[i]) continue;
                    std::function<void(int, int)> cb = g_fds[k].cb;
                    if (cb) cb(pfds[i].fd, pfds[i].revents);
                    break;
                }
            }
        }
    }

    // --- timers --------------------------------------------------------------
    if (!g_timers.empty())
    {
        const unsigned long long now = TickMs();
        std::vector<unsigned> due;
        for (const TimerEntry& t : g_timers)
            if (t.due <= now) due.push_back(t.id);
        for (unsigned id : due)
        {
            for (size_t k = 0; k < g_timers.size(); ++k)
            {
                if (g_timers[k].id != id) continue;
                // A timer that fell well behind (the UI was busy) fires once
                // and catches up, rather than firing once per missed period.
                TimerEntry& t = g_timers[k];
                t.due += t.periodMs;
                if (t.due <= now) t.due = now + t.periodMs;
                std::function<void()> cb = t.cb;
                if (cb) cb();
                break;
            }
        }
    }

    // --- one-off requests ----------------------------------------------------
    if (g_havePosts.load())
    {
        std::vector<PostEntry> posts;
        {
            std::lock_guard<std::mutex> p(g_postLock);
            posts.swap(g_posts);
            g_havePosts.store(false);
        }
        for (PostEntry& p : posts)
        {
            // Removed since it was taken off the list? RemoveOwner holds
            // g_lock, which we hold, so it cannot have run since the swap.
            if (p.cb) p.cb();
        }
    }
}

int PluginsPumpIntervalMs()
{
    std::lock_guard<std::recursive_mutex> g(g_lock);
    const bool posts = g_havePosts.load();
    if (g_fds.empty() && g_timers.empty() && !posts) return -1;
    if (posts) return 0;

    // Descriptors get the ten milliseconds the UI's timer runs at anyway; a
    // timer asks for exactly as long as it has left, which with only slow
    // timers registered lets the UI's timer idle.
    int wait = g_fds.empty() ? 1000 : 10;
    const unsigned long long now = TickMs();
    for (const TimerEntry& t : g_timers)
    {
        const long long left = (long long)t.due - (long long)now;
        if (left < wait) wait = left < 0 ? 0 : (int)left;
    }
    return wait;
}
