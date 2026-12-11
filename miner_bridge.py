"""Corre el miner para UN canal y emite eventos JSON (una línea por evento) en stdout.

Se ejecuta con el venv del miner (TWV_STATE/.venv):
    python miner_bridge.py USUARIO CANAL
"""
import json
import logging
import os
import re
import sys
import threading
import time
import types

MINER = os.path.expanduser("~/.local/share/twitch-miner")
STATE = os.environ.get("TWV_STATE", MINER)      # cookies/ vive aquí
SRC = os.environ.get("TWV_MINER_SRC", MINER)    # código de TwitchChannelPointsMiner
sys.path.insert(0, SRC)


# Módulos que el miner importa pero twv no usa (chat IRC del miner apagado, login por navegador,
# emojis en sus logs): stubs vacíos para no cargarlos (~6 MB menos de RAM).
class _Stub(types.ModuleType):
    def __getattr__(self, k):
        if k.startswith("__"):
            raise AttributeError(k)
        return type(k, (), {"__init__": lambda self, *a, **kw: None})


for _m in ("irc", "irc.bot", "irc.client", "irc.connection", "irc.events", "irc.strings",
           "seleniumwire", "selenium", "undetected_chromedriver"):
    sys.modules.setdefault(_m, _Stub(_m))
_emoji = types.ModuleType("emoji")
_emoji.emojize = lambda s, *a, **kw: s
sys.modules.setdefault("emoji", _emoji)
os.makedirs(STATE, exist_ok=True)
os.chdir(STATE)

from TwitchChannelPointsMiner import TwitchChannelPointsMiner  # noqa: E402
from TwitchChannelPointsMiner.classes.Chat import ChatPresence  # noqa: E402
from TwitchChannelPointsMiner.classes.Settings import Priority  # noqa: E402
from TwitchChannelPointsMiner.classes.entities.Streamer import (  # noqa: E402
    Streamer, StreamerSettings)
from TwitchChannelPointsMiner.logger import LoggerSettings  # noqa: E402

user, channel = sys.argv[1], sys.argv[2].lower()
out_lock = threading.Lock()
real_stdout = sys.stdout


def emit(**ev):
    ev["t"] = time.time()
    with out_lock:
        real_stdout.write(json.dumps(ev) + "\n")
        real_stdout.flush()


GAIN = re.compile(r"^\+(\d+) → .* - Reason: (\w+)\.")
NOISE = re.compile(r"Loading data for|Starting|Connected|ws|websocket|PubSub|Ping", re.I)


class Bridge(logging.Handler):
    def emit(self, rec):
        try:
            msg = rec.getMessage()
        except Exception:
            return
        m = GAIN.match(msg)
        if m:
            emit(type="gain", points=int(m.group(1)), reason=m.group(2))
        elif rec.levelno >= logging.WARNING:
            emit(type="warn", msg=msg[:200])
        elif rec.levelno >= logging.INFO and not NOISE.search(msg):
            emit(type="log", msg=msg[:200])


miner = TwitchChannelPointsMiner(
    username=user,
    claim_drops_startup=False,
    priority=[Priority.STREAK, Priority.ORDER],
    enable_analytics=False,
    logger_settings=LoggerSettings(save=False, console_level=logging.CRITICAL,
                                   less=True, colored=False),
    streamer_settings=StreamerSettings(
        make_predictions=False, follow_raid=False, claim_drops=True,
        claim_moments=True, watch_streak=True, community_goals=False,
        chat=ChatPresence.NEVER),
)
h = Bridge(level=logging.INFO)
logging.getLogger().addHandler(h)


def status():
    last = None
    while True:
        time.sleep(1.5)
        for s in getattr(miner, "streamers", []) or []:
            if s.username != channel:
                continue
            cur = (s.channel_points, bool(s.is_online))
            if cur != last:
                last = cur
                emit(type="status", points=s.channel_points, online=cur[1])


threading.Thread(target=status, daemon=True).start()
emit(type="log", msg="miner iniciando")
miner.mine([Streamer(channel)], followers=False)
