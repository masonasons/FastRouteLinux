#!/bin/sh
# Installs FastRoute for the current user, no root needed:
#   ~/.local/share/FastRoute/      the program, its icon and the readme
#   ~/.local/bin/fastroute         and frplay, the headless runner
#   a menu entry under Sound & Video
# Run it again after rebuilding to update. ./install.sh --uninstall removes it
# (your sessions in ~/.config/FastRoute are left alone).
set -e
here=$(cd "$(dirname "$0")" && pwd)
build=${BUILD_DIR:-$here/build}
dest=${XDG_DATA_HOME:-$HOME/.local/share}/FastRoute
bin=$HOME/.local/bin
apps=${XDG_DATA_HOME:-$HOME/.local/share}/applications
icons=${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/256x256/apps

if [ "$1" = "--uninstall" ]; then
    rm -rf "$dest"
    rm -f "$bin/fastroute" "$bin/frplay" "$apps/fastroute.desktop" "$icons/fastroute.png"
    update-desktop-database "$apps" 2>/dev/null || true
    echo "FastRoute removed. Your sessions in ~/.config/FastRoute were kept."
    exit 0
fi

for f in FastRoute frplay; do
    [ -x "$build/$f" ] || { echo "$build/$f is missing; build first (ninja -C build)." >&2; exit 1; }
done

mkdir -p "$dest" "$bin" "$apps" "$icons"
# Copied, not linked, so rebuilding never pulls the program out from under a
# copy that is running. Stripped: the debug information is most of the size.
for f in FastRoute frplay; do
    install -m 755 "$build/$f" "$dest/$f.new"
    strip --strip-debug "$dest/$f.new" 2>/dev/null || true
    mv -f "$dest/$f.new" "$dest/$f"
done
install -m 644 "$here/res/fastroute.png" "$dest/fastroute.png"
install -m 644 "$here/res/fastroute.png" "$icons/fastroute.png"
install -m 644 "$here/docs/readme.txt" "$dest/readme.txt"
ln -sf "$dest/FastRoute" "$bin/fastroute"
ln -sf "$dest/frplay" "$bin/frplay"

cat > "$apps/fastroute.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=FastRoute
GenericName=Audio Router
Comment=Route, process and record audio between applications and devices
Exec="$dest/FastRoute"
Path=$dest
Icon=fastroute
Terminal=false
Categories=AudioVideo;Audio;Mixer;
Keywords=audio;routing;record;virtual cable;pipewire;
StartupNotify=true
EOF
update-desktop-database "$apps" 2>/dev/null || true
gtk-update-icon-cache -q "${icons%/256x256/apps}" 2>/dev/null || true

echo "FastRoute installed in $dest"
echo "Run it from the Sound & Video menu, or type: fastroute"
