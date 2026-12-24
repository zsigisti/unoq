#!/usr/bin/env python3
"""This PC as a Bluetooth speaker that makes no sound: takes an A2DP stream
through BlueZ and writes the SBC frames to a file (decode with sbcdec).
   usage: sink.py out.sbc [seconds]     (discoverable meanwhile)
Not next to PipeWire's own Bluetooth audio: that answers first, and the sound
comes out of the PC's speakers.  It checks.  Unpair on both sides afterwards,
or the board goes on using the PC as a speaker."""
import os, sys, time
import dbus, dbus.service, dbus.mainloop.glib
from gi.repository import GLib

out, secs = open(sys.argv[1], 'wb'), int(sys.argv[2]) if len(sys.argv) > 2 else 45
dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
bus, loop = dbus.SystemBus(), GLib.MainLoop()
EP, AG = '/unoq/sink', '/unoq/agent'
st = dict(pk=0, frames=0, lost=0, seq=None, t0=0, last=0, gap=0)

class Endpoint(dbus.service.Object):
    I = 'org.bluez.MediaEndpoint1'
    @dbus.service.method(I, in_signature='oa{sv}')
    def SetConfiguration(self, transport, props):
        print('configured', bytes(props['Configuration']).hex(), flush=True)
        self.t = transport
    @dbus.service.method(I, in_signature='ay', out_signature='ay')
    def SelectConfiguration(self, caps):
        return dbus.Array([0x21, 0x15, 2, 53], signature='y')
    @dbus.service.method(I, in_signature='o')
    def ClearConfiguration(self, transport): print('cleared', flush=True)
    @dbus.service.method(I)
    def Release(self): pass

class Agent(dbus.service.Object):
    I = 'org.bluez.Agent1'
    @dbus.service.method(I, in_signature='o')
    def RequestAuthorization(self, d): pass
    @dbus.service.method(I, in_signature='os')
    def AuthorizeService(self, d, u): pass
    @dbus.service.method(I, in_signature='ou')
    def RequestConfirmation(self, d, k): pass
    @dbus.service.method(I)
    def Cancel(self): pass
    @dbus.service.method(I)
    def Release(self): pass

def data(fd, cond):
    try: p = os.read(fd, 4096)
    except BlockingIOError: return True
    except OSError: return False
    if not p: return False
    now, seq = time.time(), p[2] << 8 | p[3]
    if st['seq'] is not None: st['lost'] += (seq - st['seq'] - 1) & 0xffff
    st['t0'] = st['t0'] or now
    if st['last']: st['gap'] = max(st['gap'], now - st['last'])
    st.update(seq=seq, last=now, pk=st['pk'] + 1, frames=st['frames'] + (p[12] & 15))
    out.write(p[13:])
    return True

def changed(iface, ch, inv, path=None):
    if iface == 'org.bluez.MediaTransport1' and 'State' in ch:
        print('transport', ch['State'], flush=True)
        if ch['State'] == 'pending' and path == getattr(ep, 't', None):
            fd, r, w = dbus.Interface(bus.get_object('org.bluez', path), iface).Acquire()
            fd = fd.take(); ep.fd = fd; os.set_blocking(fd, False)
            print('mtu', int(r), flush=True)
            GLib.io_add_watch(fd, GLib.IO_IN | GLib.IO_HUP, data)
    elif iface == 'org.bluez.Device1' and ('Connected' in ch or 'Paired' in ch):
        print(path, {str(k): str(v) for k, v in ch.items() if k in ('Connected', 'Paired')}, flush=True)

ep, ag = Endpoint(bus, EP), Agent(bus, AG)
hci = bus.get_object('org.bluez', '/org/bluez/hci0')
P = dbus.Interface(hci, 'org.freedesktop.DBus.Properties')
if any(u.startswith('0000110b') for u in P.Get('org.bluez.Adapter1', 'UUIDs')):
    sys.exit('this PC is a Bluetooth speaker already (PipeWire?): it would play the sound aloud')
dbus.Interface(hci, 'org.bluez.Media1').RegisterEndpoint(EP, {
    'UUID': '0000110b-0000-1000-8000-00805f9b34fb', 'Codec': dbus.Byte(0),
    'Capabilities': dbus.Array([0xff, 0xff, 2, 53], signature='y')})
m = dbus.Interface(bus.get_object('org.bluez', '/org/bluez'), 'org.bluez.AgentManager1')
m.RegisterAgent(AG, 'NoInputNoOutput'); m.RequestDefaultAgent(AG)
bus.add_signal_receiver(changed, 'PropertiesChanged', path_keyword='path')
P.Set('org.bluez.Adapter1', 'Pairable', True)
P.Set('org.bluez.Adapter1', 'DiscoverableTimeout', dbus.UInt32(secs))
P.Set('org.bluez.Adapter1', 'Discoverable', True)
print('visible as', P.Get('org.bluez.Adapter1', 'Alias'), P.Get('org.bluez.Adapter1', 'Address'), flush=True)
GLib.timeout_add_seconds(secs, loop.quit)
try: loop.run()
finally: P.Set('org.bluez.Adapter1', 'Discoverable', False)
d = st['last'] - st['t0']
print('packets %(pk)d, frames %(frames)d, lost %(lost)d, longest gap %(gap).3f s' % st,
      '; %.1f s of sound in %.1f s' % (st['frames'] * 128 / 44100, d))
