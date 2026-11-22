# FastRoute for Linux: plan

A port of FastRoute (`../FastRoute`, Win32 + WASAPI) to Linux, keeping its
design, its document format and its keyboard-first, screen-reader-first UI,
and adding virtual devices (the Linux answer to a virtual audio cable).

## Decisions

- **Audio system: PipeWire**, through libpipewire directly. Every input and
  output block is a `pw_stream`. WASAPI's ideas map across:
  - Input Device: capture stream with `target.object` = the source's `node.name`.
  - System Audio, nothing excluded: capture stream on the sink's monitor
    (`stream.capture.sink = true`).
  - Application / System Audio with exclusions: one capture stream per
    application *output stream node* (`Stream/Output/Audio`, matched by
    `application.process.id` / `application.process.binary` and the process
    tree from /proc), each targeted at that node, mixed. PipeWire tells us the
    instant a stream appears, so the Windows build's half-second rescan becomes
    a registry event.
  - Output Device: playback stream with `target.object` = the sink's `node.name`.
  - The master output's `process` callback pulls `Engine::Render` directly, as
    the WASAPI event did; every other output runs in ring mode. The Ring and
    its drift correction are unchanged.
  - Device ids are PipeWire `node.name`s (stable across restarts); "" is the
    default device.
- **Virtual devices** (new):
  - *Virtual Speaker* input block: a `pw_stream` with `media.class =
    Audio/Sink`, so it shows up as an output device other programs can play
    into while the session runs.
  - *Virtual Microphone* output block: a `pw_stream` with `media.class =
    Audio/Source`, a microphone other programs can record from.
  - *Virtual Devices* window (main window menu): persistent speakers,
    microphones and cables (`support.null-audio-sink` nodes; a cable is a
    sink and a source joined by a loopback). "Keep" ones are also written to
    `~/.config/pipewire/pipewire.conf.d/fastroute-virtual-devices.conf` so
    they exist from login whether FastRoute runs or not; the rest live while
    FastRoute is open. Stored in `AppSettings::virtualDevices`.
- **UI: wxWidgets** (GTK 3), the same pinned commit as FastChat and FastPlay,
  for its accessibility. Native controls only, every control labelled, the
  same menus, keys and wording as the Windows build.
- **Codecs:** the vendored Ogg/Vorbis/Opus/FLAC/SpeexDSP/RNNoise stay as they
  are. FFmpeg replaces Media Foundation (MP3/AAC recording, MP3/AAC/FLAC
  stream decoding); curl replaces WinHTTP.
- **Keys:** stored as Windows virtual-key codes (`src/platform/vkeys.h`), so
  sessions.json moves between the builds unchanged. Global hotkeys are X11
  passive grabs (`XGrabKey` on the root window).
- **Foreground application:** X11 `_NET_ACTIVE_WINDOW` + `_NET_WM_PID`.
- **Plugins:** CLAP (`.clap`) and VST3 (`.vst3` bundles, `Contents/x86_64-linux`)
  from `~/.clap`, `/usr/lib/clap`, `~/.vst3`, `/usr/lib/vst3`...; editors
  embedded through X11 window ids; the CLAP posix-fd/timer and VST3
  `Linux::IRunLoop` host interfaces run from `PluginsPumpMainThread`.
- **Dropped:** ASIO (PipeWire's JACK and pro-audio paths cover it; ASIO
  blocks in a document from Windows load and are reported as unavailable),
  the self-updater (distribution packages), Windows 7 workarounds.
- **Document:** `~/.config/FastRoute/sessions.json`, or beside the executable
  if a `sessions.json` or a `portable` file is already there.

## Conventions

- Strings stay `std::wstring` as in the Windows code; convert with
  `ToUtf8` / `FromUtf8` (util.h) at the edges.
- `FormatW` takes Windows-style formats (`%s` is wide). Anything calling
  `swprintf` itself must use `%ls` or `PortableWideFormat`.
- Paths use `/`. `WFopen`, `ReadTextFile`, `WriteTextFileAtomic`,
  `MakeDirectories` in util.h.
- Keep the original's comments where they are still true; rewrite the ones a
  port makes wrong.

## Building

    PKG_CONFIG_PATH=... cmake -S . -B build -G Ninja \
        -DFASTROUTE_DEVEL_PREFIX=$HOME/.local/opt/fastroute-devel/usr \
        -DFETCHCONTENT_SOURCE_DIR_WXWIDGETS=$HOME/git/FastChat/build/_deps/wxwidgets-src
    ninja -C build

(`~/.local/opt/fastroute-devel` holds pipewire-devel and the ffmpeg-free
-devel packages unpacked without root; with them installed by dnf, drop the
prefix.)
