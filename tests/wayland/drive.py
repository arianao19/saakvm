# Moves mutter's pointer and types through its RemoteDesktop API, the way a person would.
# Each step prints a line so a failure shows where it happened.
import time
from gi.repository import Gio, GLib

bus = Gio.bus_get_sync(Gio.BusType.SESSION)
M = 'org.gnome.Mutter.RemoteDesktop'
path = bus.call_sync(M, '/org/gnome/Mutter/RemoteDesktop', M, 'CreateSession', None, None, 0, -1, None).unpack()[0]


def session(method, args=None):
    bus.call_sync(M, path, M + '.Session', method, args, None, 0, -1, None)


def move(dx, dy, times=1):
    for _ in range(times):
        session('NotifyPointerMotionRelative', GLib.Variant('(dd)', (dx, dy)))
        time.sleep(0.01)


def key(code, down=None):
    for state in ((True, False) if down is None else (down,)):
        session('NotifyKeyboardKeycode', GLib.Variant('(ub)', (code, state)))
        time.sleep(0.03)


def step(text, wait):
    time.sleep(wait)
    print('drive:', text, flush=True)


session('Start')
step('push across the right edge', 0.5)
move(50, 0, 40)
step('on the client: move, a, Shift+b, click', 0.8)
move(20, 5, 10)
key(30)
key(42, True); key(48); key(42, False)
session('NotifyPointerButton', GLib.Variant('(ib)', (0x110, True)))
session('NotifyPointerButton', GLib.Variant('(ib)', (0x110, False)))
step('back across the left edge', 0.3)
move(-50, 0, 40)
step('type c locally', 0.8)
key(46)
step('across again, F8 home, type e locally', 0.3)
move(50, 0, 40)
time.sleep(0.8)
key(66)
time.sleep(0.5)
key(18)
step('across again, d', 0.3)
move(50, 0, 40)
time.sleep(0.8)
key(32)
step('done', 0.5)
session('Stop')
