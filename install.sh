#!/usr/bin/env bash
# Instala o actualiza twv (Arch / CachyOS / EndeavourOS).
#   curl -fsSL https://raw.githubusercontent.com/laopro/twv/main/install.sh | bash
# Después, para actualizar: twv update
set -euo pipefail
REPO=https://github.com/laopro/twv
MINER_REPO=https://github.com/rdavydov/Twitch-Channel-Points-Miner-v2
APP="${TWV_APP:-$HOME/.local/share/twv/app}"
DEPS=(base-devel git gtk4 libsoup3 glib-networking json-glib mpv libepoxy libwebp wayland python streamlink)

say() { printf '\033[1;35m==>\033[0m %s\n' "$*"; }

command -v pacman >/dev/null || { echo "Este instalador es para Arch (pacman)." >&2; exit 1; }

# 1. paquetes del sistema: solo los que falten
missing=$(pacman -T "${DEPS[@]}" || true)
if [[ -n $missing ]]; then
    say "Instalando paquetes que faltan: $(echo $missing)"
    sudo pacman -S --needed --noconfirm $missing </dev/tty
fi

# 2. código
if [[ ! -d $APP/.git ]]; then
    say "Descargando twv en $APP"
    mkdir -p "$(dirname "$APP")"
    git clone -q "$REPO" "$APP"
fi
cd "$APP"

# 3. miner de puntos (rdavydov), en la versión probada con twv
rev=$(cat MINER_REV)
if [[ ! -d miner/.git ]]; then
    say "Descargando el miner de puntos"
    git clone -q "$MINER_REPO" miner
fi
if [[ $(git -C miner rev-parse HEAD) != "$rev" ]]; then
    git -C miner fetch -q origin
    git -C miner checkout -q "$rev"
fi

# 4. compilar
say "Compilando"
make -s -j"$(nproc)"

# 5. comando, menú e ícono
mkdir -p "$HOME/.local/bin" "$HOME/.local/share/applications" "$HOME/.local/share/icons/hicolor/256x256/apps"
sed "s|@APP@|$APP|" bin/twv > "$HOME/.local/bin/twv.new"
chmod +x "$HOME/.local/bin/twv.new"
mv -f "$HOME/.local/bin/twv.new" "$HOME/.local/bin/twv"
[[ -e $HOME/.local/bin/tw ]] || ln -s twv "$HOME/.local/bin/tw"
install -m644 data/twv.png "$HOME/.local/share/icons/hicolor/256x256/apps/twv.png"
cat > "$HOME/.local/share/applications/io.github.laopro.twv.desktop" <<DESK
[Desktop Entry]
Type=Application
Name=twv
GenericName=Twitch
Comment=Twitch ligero: video, chat y puntos de canal
Exec=$HOME/.local/bin/twv %u
Icon=twv
Terminal=false
Categories=AudioVideo;Video;Network;
StartupWMClass=io.github.laopro.twv
DESK
update-desktop-database -q "$HOME/.local/share/applications" 2>/dev/null || true

v=$(git log -1 --date=format:'%Y-%m-%d %H:%M' --format='%cd (%h)')
if [[ ${1:-} == --update ]]; then
    say "Actualizado a $v"
    pgrep -x twv >/dev/null && echo "    Cierra y vuelve a abrir twv para usar la versión nueva."
else
    say "Listo: twv $v"
    echo "    Ábrelo desde el menú o con: twv CANAL"
    echo "    Para actualizar después: twv update"
fi
case ":$PATH:" in *":$HOME/.local/bin:"*) ;; *) echo "    Ojo: agrega ~/.local/bin a tu PATH para usar el comando twv." ;; esac
