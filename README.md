# FastRoute for Linux

Per-session audio routing with a plain, keyboard driven, screen reader first
UI: a port of [FastRoute](https://github.com/masonasons/FastRoute) from
Windows to Linux, on PipeWire and wxWidgets.

A **session** is a pipeline of **blocks** - inputs, effects and outputs - that
you build from the blocks library, reorder, and run. Everything the Windows
build does is here except ASIO (PipeWire covers it) and the self-updater, and
`sessions.json` is the same document in both, hotkeys included. See
`docs/readme.txt` for using it and the Windows build's README for how each
block behaves.

New on Linux: **virtual devices**, for what a virtual audio cable does on
Windows - a *Virtual Speaker* input block, a *Virtual Microphone* output
block, and persistent virtual speakers, microphones and cables under
Tools > Virtual Devices. `PLAN.md` has the design.

## Building

Needs PipeWire, FFmpeg, curl, X11 and GTK 3 development files. On Fedora:

    sudo dnf install cmake ninja-build gcc-c++ pipewire-devel libcurl-devel \
        libX11-devel gtk3-devel libavformat-free-devel libavcodec-free-devel \
        libswresample-free-devel libavutil-free-devel

then

    cmake -S . -B build -G Ninja
    ninja -C build

which fetches wxWidgets and the codec libraries the first time. The program is
`build/FastRoute`; `build/frplay` runs a session with no window
(`frplay --list` shows the devices and the applications playing).

## Licence

GPL version 3, as the Windows build. See [LICENSE](LICENSE) and
`docs/Third-party notices.txt`.

## Installing

    ./install.sh

puts it in `~/.local/share/FastRoute`, adds `fastroute` and `frplay` to
`~/.local/bin` and a menu entry under Sound & Video. Run it again after a
rebuild to update; `./install.sh --uninstall` removes it and keeps your
sessions.
