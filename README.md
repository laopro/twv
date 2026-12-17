# twv

Twitch ligero en C/GTK4: video de baja latencia (cliente HLS propio → libmpv, vaapi; streamlink solo de respaldo) a un lado y
puntos de canal + chat (emotes 7TV/BTTV/FFZ) al otro. Sin servicios en segundo plano: el miner
de puntos solo corre mientras twv está abierto.

## Instalar (Arch / CachyOS / EndeavourOS)

```sh
curl -fsSL https://raw.githubusercontent.com/laopro/twv/main/install.sh | bash
```

Instala solo los paquetes que falten, baja el código en `~/.local/share/twv/app`, lo compila para
tu CPU y agrega `twv` al menú. La primera vez que lo abres prepara el miner y te pide iniciar sesión
con un código de Twitch.

## Actualizar

```sh
twv update     # baja lo nuevo y lo compila; tu sesión y ajustes se quedan
twv check      # solo dice si hay algo nuevo
twv version
```

## Usar

```sh
twv CANAL      # sin canal: el último que viste
```

Teclas: `q` calidad · `p` PiP · `f` pantalla completa · `c` mostrar/ocultar chat (también en pantalla completa) ·
`m` silencio · `espacio` pausa · `r` reconectar · ↑/↓ volumen. Doble clic en el video: pantalla completa.

Arriba del chat, como en twitch.tv: mensaje fijado, encuestas (votar), predicciones (apostar puntos) y
"compartir racha" cuando llegas a una racha de directos seguidos. Abajo del chat, tu nombre abre tu identidad
(insignia global o del canal y color del nombre), y el botón de puntos muestra tu racha y cuánto falta para el próximo mensaje.

Mientras se reproduce, la compu no se bloquea ni se suspende, y aparece como reproductor
(MPRIS: teclas multimedia, widgets).

## Desinstalar

```sh
twv uninstall
```

Los puntos usan [Twitch-Channel-Points-Miner-v2](https://github.com/rdavydov/Twitch-Channel-Points-Miner-v2)
(GPL-3.0), que se descarga aparte en la versión indicada en `MINER_REV`.
