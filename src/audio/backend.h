#pragma once
// ---------------------------------------------------------------------------
// What the PipeWire backend's own files share with each other: devices.cpp,
// capture.cpp, foreground.cpp, engine.cpp and virtual.cpp. Nothing outside
// the audio backend should need this; audio.h is the contract.
// ---------------------------------------------------------------------------
#include "audio.h"
#include "pw.h"

#include <string>
#include <vector>

// ---- processes ------------------------------------------------------------

// The name a process goes by here, which is what an application block stores
// and what the lists show. Usually the executable's file name ("firefox").
// Two kinds of process need more than that:
//
//  * A Windows program under Wine or Proton is run by "wine64-preloader" or
//    "wine-preloader", but Wine rewrites its command line to the Windows
//    path of the program, so the name is the .exe ("Game.exe") - the same
//    name the Windows build stored, so a document made there still works.
//  * A script is run by its interpreter, and "python3" names every Python
//    program at once; the script's own file name is the useful one.
std::wstring ProcessExeName(unsigned long pid);
unsigned long ProcessParent(unsigned long pid);
bool ProcessAlive(unsigned long pid);

// Whether two program names are the same program: case does not matter, and
// neither does a trailing ".exe" on either, so "Discord.exe" from a Windows
// document matches "discord" here. A name the kernel has cut to fifteen
// characters (a process's comm) matches anything it is the start of.
bool ExeNameMatches(const std::wstring& have, const std::wstring& want);

// Whether `pid` answers to `name` by any of the names it has: the one above,
// the executable's own, the kernel's comm and the first word of its command
// line.
bool ProcessMatchesName(unsigned long pid, const std::wstring& name);

// Whether an application output stream answers to `name`: by its process, or
// by the application name or binary it gave PipeWire - which for a Windows
// program under Wine is usually "Game.exe" again, and for a sandboxed
// program may be the only name there is.
bool NodeMatchesName(const frpw::Node& n, const std::wstring& name);

// A Stream/Output/Audio node that is not one of FastRoute's own.
bool IsAppOutputStream(const frpw::Node& n);

// The name an application stream's program should be listed under.
std::wstring StreamExeName(const frpw::Node& n);

// This process and everything it was started from.
std::vector<unsigned long> SelfAndAbove(const std::vector<ProcessEntry>& all);
// Is `pid` the root of a tree, or somewhere inside it?
bool PidInTree(const std::vector<ProcessEntry>& all, unsigned long root, unsigned long pid);

// The node.name an endpoint id stands for: the id itself, or the current
// default for "". Empty when there is no default yet.
std::string ResolveEndpoint(const std::wstring& id, bool render);

// ---- captures -------------------------------------------------------------

// One capture stream on one application output stream node, by serial.
std::unique_ptr<CaptureSource> MakeNodeCapture(uint64_t serial, int rate);

// A capture that adapts its prime to the packet size PipeWire is actually
// delivering, so a graph running at a larger quantum than we asked for does
// not leave the ring permanently on the edge of empty.
size_t AdaptivePrime(size_t prime, unsigned packetFrames, int rate);
