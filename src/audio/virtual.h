#pragma once
// ---------------------------------------------------------------------------
// Persistent virtual devices
//
// The devices in AppSettings::virtualDevices, made real. Each is one or two
// PipeWire null-audio-sink nodes, tagged fastroute.virtual = <its nodeName>
// so FastRoute can tell its own from anybody else's and never touches the
// rest:
//
//   speaker  an Audio/Sink called nodeName. Programs play into it; its
//            monitor is what they played.
//   mic      an Audio/Source/Virtual called nodeName. Something plays into
//            it (usually a FastRoute Output Device block) and programs
//            record from it.
//   cable    both: a sink called nodeName and a source called nodeName.mic,
//            joined by links from the sink's monitor to the source's input.
//
// A device with `keep` is made with object.linger, so it outlives FastRoute,
// and is also written into
//   ~/.config/pipewire/pipewire.conf.d/fastroute-virtual-devices.conf
// so that PipeWire makes it itself from the next login on (a kept cable is
// written there as libpipewire-module-loopback, which is the recipe PipeWire
// documents and which needs no links made after the fact). When FastRoute
// starts and the device is already there by name, it is left alone rather
// than made twice. A device without `keep` exists only while FastRoute is
// running: it belongs to FastRoute's own connection, so PipeWire takes it
// away even if FastRoute crashes.
//
// Nothing here ever changes a default device or a volume, or restarts
// PipeWire. A change to the file takes effect at the next login; the live
// graph is brought into line at once.
// ---------------------------------------------------------------------------
#include "model.h"
#include <string>
#include <vector>

// Makes the live graph match `devices` (the enabled ones), and the
// configuration file match the kept and enabled ones. Devices FastRoute made
// that are no longer wanted - removed, disabled, or changed in kind, name or
// channel count - are destroyed; ones that are already right are left alone,
// so programs playing into them are not disturbed. Call it at startup and
// after every change in the Virtual Devices window. False with `err` said
// plainly when any part of it failed; whatever could be done still is.
bool VirtualDevicesSync(const std::vector<VirtualDevice>& devices, std::wstring* err);

// At exit: destroys the devices from the last Sync that are not kept. The
// kept ones stay, as promised.
void VirtualDevicesShutdown();

// A node name for a new device called `name`: "fastroute." and the name made
// safe ("Discord Mix" -> "fastroute.discord-mix"), with a number added if one
// of `existing` - or anything else in the graph - already has it. Made once
// when the device is created and kept, so renaming the device later does not
// orphan the blocks that point at it.
std::wstring MakeVirtualNodeName(const std::wstring& name,
                                 const std::vector<VirtualDevice>& existing);

// Whether this device's node(s) are in the graph right now.
bool VirtualDeviceLive(const VirtualDevice& d);

// The node names a device has: one, or two for a cable (speaker end first).
std::vector<std::wstring> VirtualDeviceNodeNames(const VirtualDevice& d);

// Where the kept devices are written, and what would be written there for
// `devices` - empty when none of them is kept and enabled, in which case the
// file is removed. Exposed so the format can be checked without a PipeWire.
std::wstring VirtualDevicesConfPath();
std::wstring VirtualDevicesConfText(const std::vector<VirtualDevice>& devices);
