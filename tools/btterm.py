#!/usr/bin/env python3
"""A terminal on the board over Bluetooth, from a Linux PC (BlueZ).
  first time:  "btctl accept" on the board, then this; say yes on both sides
               if they show the same number
  afterwards:  just this.  Ctrl-] ends it.
usage: btterm.py [name, default unoq]      (stdin may be a pipe, for tests)"""
import os, sys, termios, tty, dbus, dbus.service, dbus.mainloop.glib
from gi.repository import GLib

NAME = sys.argv[1] if len(sys.argv) > 1 else 'unoq'
BZ, PROP, DEV = 'org.bluez', 'org.freedesktop.DBus.Properties', 'org.bluez.Device1'
NUS = '6e40000%d-b5a3-f393-e0a9-e50e24dcca9e'
dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
bus, loop = dbus.SystemBus(), GLib.MainLoop()
def iface(path, i): return dbus.Interface(bus.get_object(BZ, path), i)
def objects(): return iface('/', 'org.freedesktop.DBus.ObjectManager').GetManagedObjects()
def say(*a): print(*a, file=sys.stderr, flush=True)
def die(*a): say('btterm:', *a); sys.exit(1)

class Rejected(dbus.DBusException): _dbus_error_name = 'org.bluez.Error.Rejected'
class Agent(dbus.service.Object):
    @dbus.service.method('org.bluez.Agent1', in_signature='ou')
    def RequestConfirmation(self, dev, n):
        say(f'does the board show {n:06d}? (yes/no)')
        if sys.stdin.readline().strip() != 'yes': raise Rejected('no')
    @dbus.service.method('org.bluez.Agent1')
    def Cancel(self): say('cancelled')
    @dbus.service.method('org.bluez.Agent1')
    def Release(self): pass

adapter = next((p for p, i in objects().items() if 'org.bluez.Adapter1' in i), None)
if not adapter: die('no Bluetooth adapter')
def find():
    for p, i in objects().items():
        d = i.get(DEV)
        if d and d.get('Name') == NAME and (d['Paired'] or 'RSSI' in d): return p, d
    return None, None

def wait(test, secs, what):
    box, n = [], [0]
    def tick():
        r = test()
        n[0] += 1
        if r: box.append(r)
        if r or n[0] > secs * 5: loop.quit(); return False
        return True
    GLib.timeout_add(200, tick); loop.run()
    return box[0] if box else die(what)

def call(f, secs):                      # a slow call, while the agent can answer
    box = []
    f(reply_handler=lambda *a: (box.append(None), loop.quit()),
      error_handler=lambda e: (box.append(e), loop.quit()), timeout=secs)
    if not box: loop.run()
    return box[0]

ad = iface(adapter, 'org.bluez.Adapter1')
path, dev = find()
if not path:
    say(f'looking for {NAME}')
    ad.SetDiscoveryFilter({'Transport': 'le'}); ad.StartDiscovery()
    try: path, dev = wait(lambda: find()[0] and find(), 20, f'{NAME} not found')
    finally: ad.StopDiscovery()
d = iface(path, DEV)
def pause(ms): GLib.timeout_add(ms, loop.quit); loop.run()
# Linux connects when it hears the board, but its radio reports a device only
# once per scan: without a fresh one Connect may wait forever.
for i in range(6):
    try: ad.StartDiscovery(); pause(400); ad.StopDiscovery()
    except dbus.DBusException: pause(400)
    e = call(d.Connect, 5)
    if not e: break
    try: d.Disconnect()
    except dbus.DBusException: pass
else: die('cannot connect:', e.get_dbus_message())
if not dev['Paired']:
    agent = Agent(bus, '/btterm/agent')
    am = iface('/org/bluez', 'org.bluez.AgentManager1')
    am.RegisterAgent('/btterm/agent', 'DisplayYesNo'); am.RequestDefaultAgent('/btterm/agent')
    e = call(d.Pair, 60)
    if e: die('pairing failed:', e.get_dbus_message())
    say('paired')
P = iface(path, PROP)
wait(lambda: P.Get(DEV, 'ServicesResolved'), 20, 'no answer from the board')
ch = {str(i['org.bluez.GattCharacteristic1']['UUID']): p for p, i in objects().items()
      if p.startswith(path + '/') and 'org.bluez.GattCharacteristic1' in i}
if NUS % 3 not in ch: die('no terminal service there')
G = 'org.bluez.GattCharacteristic1'
wfd, mtu = iface(ch[NUS % 2], G).AcquireWrite({}); wfd = wfd.take()
rfd, _ = iface(ch[NUS % 3], G).AcquireNotify({}); rfd = rfd.take()
say(f'connected, {mtu} bytes per packet; Ctrl-] ends it')

old = termios.tcgetattr(0) if os.isatty(0) else None
def output(fd, cond):
    b = os.read(fd, 4096) if cond & GLib.IO_IN else b''
    if not b: say('\r\nconnection lost\r'); loop.quit(); return False
    os.write(1, b); return True
def typed(fd, cond):
    b = os.read(0, min(int(mtu), 512))
    if not b or (old and b'\x1d' in b): loop.quit(); return False
    while b:
        try: b = b[os.write(wfd, b):]
        except BlockingIOError: GLib.usleep(5000)
    return True
GLib.io_add_watch(rfd, GLib.IO_IN | GLib.IO_HUP | GLib.IO_ERR, output)
GLib.io_add_watch(0, GLib.IO_IN | GLib.IO_HUP, typed)
try:
    if old: tty.setraw(0)
    loop.run()
finally:
    if old: termios.tcsetattr(0, termios.TCSADRAIN, old)
    try: d.Disconnect()
    except dbus.DBusException: pass
    say('\rended')
