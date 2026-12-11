#!/usr/bin/env bash
# Empaqueta twv como AppImage (para otra compu Arch/CachyOS).
# Uso: ./build-appimage.sh [ruta/appimagetool]
set -euo pipefail
cd "$(dirname "$0")"
ROOT=$PWD
TOOL=${1:-$ROOT/build/appimagetool}
MINER_SRC=${MINER_SRC:-$HOME/.local/share/twitch-miner}
APP=$ROOT/build/AppDir
rm -rf "$APP"
mkdir -p "$APP/usr/bin" "$APP/usr/lib/gio/modules" "$APP/usr/share/twv/miner" "$APP/usr/share/icons/hicolor/scalable/actions"

make -s OPT="-O2 -march=x86-64-v2 -pipe" clean twv
install -m755 twv "$APP/usr/bin/twv"
install -m644 miner_bridge.py "$APP/usr/share/twv/"
cp -r "$MINER_SRC/TwitchChannelPointsMiner" "$APP/usr/share/twv/miner/"
cp "$MINER_SRC/LICENSE" "$APP/usr/share/twv/miner/LICENSE" 2>/dev/null || true
find "$APP/usr/share/twv" -name __pycache__ -prune -exec rm -rf {} +
cp /usr/lib/gio/modules/libgiognutls.so "$APP/usr/lib/gio/modules/"

# librerías: todo excepto lo que debe venir del sistema (drivers, gráficos, audio, glibc)
EXCL='^(ld-linux|libc|libm|libdl|libpthread|librt|libresolv|libutil|libGL|libEGL|libGLX|libGLdispatch|libOpenGL|libgbm|libdrm|libwayland-|libxcb|libX|libva|libvdpau|libvulkan|libasound|libpulse|libpipewire|libjack|libstdc\+\+|libgcc_s|libsystemd|libudev|libdbus|libcuda|libnvidia|libxshmfence|libxkbcommon)'
collect() {
    ldd "$1" | awk '/=> \//{print $3}' | while read -r lib; do
        name=$(basename "$lib")
        [[ $name =~ $EXCL ]] && continue
        [[ -e $APP/usr/lib/$name ]] && continue
        cp -L "$lib" "$APP/usr/lib/$name"
    done
}
collect "$APP/usr/bin/twv"
collect "$APP/usr/lib/gio/modules/libgiognutls.so"
patchelf --set-rpath '$ORIGIN/../lib' "$APP/usr/bin/twv"
patchelf --set-rpath '$ORIGIN/../..' "$APP/usr/lib/gio/modules/libgiognutls.so"
for f in "$APP"/usr/lib/*.so*; do patchelf --set-rpath '$ORIGIN' "$f" 2>/dev/null || true; done

# íconos simbólicos usados (por si la otra compu no tiene un tema con ellos)
for i in audio-volume-high audio-volume-muted view-refresh view-restore view-fullscreen system-search emblem-system; do
    src=$(find /usr/share/icons/Adwaita -name "$i-symbolic.svg" | head -1)
    [[ -n $src ]] && cp "$src" "$APP/usr/share/icons/hicolor/scalable/actions/"
done

cp /usr/share/icons/Papirus/64x64/apps/gnome-twitch.svg "$APP/twv.svg" 2>/dev/null ||
    cp "$(find /usr/share/icons -name 'gnome-twitch.svg' | head -1)" "$APP/twv.svg"
rsvg-convert -w 256 -h 256 "$APP/twv.svg" -o "$APP/twv.png" && rm "$APP/twv.svg"
cat >"$APP/twv.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=twv
Comment=Twitch ligero: video, chat y puntos de canal
Exec=twv %u
Icon=twv
Terminal=false
Categories=AudioVideo;Video;Network;
EOF
cat >"$APP/AppRun" <<'EOF'
#!/bin/sh
HERE="$(dirname "$(readlink -f "$0")")"
export APPDIR="$HERE"
export GIO_MODULE_DIR="$HERE/usr/lib/gio/modules"
export GIO_USE_VFS=local
export XDG_DATA_DIRS="$HERE/usr/share:${XDG_DATA_DIRS:-/usr/local/share:/usr/share}"
exec "$HERE/usr/bin/twv" "$@"
EOF
chmod +x "$APP/AppRun"

ARCH=x86_64 APPIMAGE_EXTRACT_AND_RUN=1 "$TOOL" --no-appstream "$APP" "$ROOT/twv-x86_64.AppImage" >/dev/null
make -s clean twv   # volver a compilar la versión local optimizada (-march=native)
ls -lh "$ROOT/twv-x86_64.AppImage"
