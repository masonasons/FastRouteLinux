#pragma once
#include <functional>

// ---------------------------------------------------------------------------
// The plugins' share of the UI thread's event loop
//
// On Windows a plugin editor is a window like any other, and the system's own
// message loop drives it. Linux has no such thing to lean on: an editor is an
// X11 window whose connection the plugin opened itself, and nothing reads that
// connection unless somebody is asked to. So both formats ask the host. CLAP
// has its posix-fd-support and timer-support extensions, VST3 has
// Linux::IRunLoop, and they amount to the same two requests: tell me when this
// file descriptor has something to read, and call me every so many
// milliseconds.
//
// Both hosts put those requests here, and PluginsPumpMainThread (plugins.h)
// services them from a timer on the UI thread. Everything is filed under an
// owner - the plugin instance that asked - so a plugin being closed can take
// everything it registered away in one call, whatever state it left it in.
//
// Every callback is made on the UI thread with the registry locked, and
// RunLoopRemoveOwner takes the same lock: a plugin torn down on some other
// thread waits for a callback already running into it to come back, rather
// than having its object freed underneath it.
// ---------------------------------------------------------------------------

// poll() flags, as both formats pass them through: POLLIN, POLLOUT, POLLERR.
// `key` is whatever the caller wants to find the entry by again: the CLAP host
// uses the descriptor, the VST3 host the handler object.
void RunLoopAddFd(void* owner, const void* key, int fd, int events,
                  std::function<void(int fd, int revents)> cb);
void RunLoopModifyFd(void* owner, int fd, int events);
// Every descriptor under `key` (the VST3 handler that registered them).
void RunLoopRemoveFdsByKey(void* owner, const void* key);
void RunLoopRemoveFd(void* owner, int fd);

// Returns an id unique to this process, never 0.
unsigned RunLoopAddTimer(void* owner, const void* key, unsigned periodMs,
                         std::function<void()> cb);
bool RunLoopRemoveTimer(void* owner, unsigned id);
void RunLoopRemoveTimersByKey(void* owner, const void* key);

// A one-off call on the UI thread at the next pump: CLAP's request_callback.
// Safe from any thread, including the audio thread; repeated requests before
// the pump runs are one call.
void RunLoopPost(void* owner, std::function<void()> cb);

// Everything `owner` registered, gone. Waits for a callback in progress.
void RunLoopRemoveOwner(void* owner);

// True on the process's main thread, which is the UI thread: wxWidgets runs
// its loop on the thread main() was called on.
bool RunLoopIsMainThread();
