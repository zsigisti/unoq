#!/usr/bin/env python3
"""A Bluetooth LE keyboard with a mouse, played by a Linux host (BlueZ), to
test btd on the board.  Reads commands from stdin:
  key USAGE...   press and release each      down USAGE / up
  move DX DY WHEEL BUTTONS                   media USAGE
  yes / no       answer a number comparison  number N   enter a passkey
  drop           disconnect the board        forget     remove its pairing
  quit
usage: blekbd.py [KeyboardDisplay|DisplayYesNo|KeyboardOnly|NoInputNoOutput]
"""
import sys, struct, dbus, dbus.service, dbus.mainloop.glib
from gi.repository import GLib

BZ, NAME = 'org.bluez', 'unoq-test-kbd'
PROP = 'org.freedesktop.DBus.Properties'
IOCAP = sys.argv[1] if len(sys.argv) > 1 else 'KeyboardDisplay'
MAP = bytes([
    5,1,9,6,0xa1,1,0x85,1,5,7,0x19,0xe0,0x29,0xe7,0x15,0,0x25,1,0x75,1,0x95,8,0x81,2,
    0x95,1,0x75,8,0x81,1,0x95,6,0x75,8,0x15,0,0x25,0x65,5,7,0x19,0,0x29,0x65,0x81,0,0xc0,
    5,1,9,2,0xa1,1,0x85,2,9,1,0xa1,0,5,9,0x19,1,0x29,3,0x15,0,0x25,1,0x95,3,0x75,1,0x81,2,
    0x95,1,0x75,5,0x81,1,5,1,9,0x30,9,0x31,9,0x38,0x15,0x81,0x25,0x7f,0x75,8,0x95,3,0x81,6,
    0xc0,0xc0,
    5,0xc,9,1,0xa1,1,0x85,3,0x15,0,0x26,0xff,3,0x19,0,0x2a,0xff,3,0x75,16,0x95,1,0x81,0,0xc0])

def log(*a): print(*a, flush=True)
def arr(b): return dbus.Array([dbus.Byte(x) for x in b], signature='y')

class Obj(dbus.service.Object):
    def __init__(self, bus, path, iface, props):
        self.path, self.iface, self.props = path, iface, props
        super().__init__(bus, path)
    @dbus.service.method(PROP, in_signature='s', out_signature='a{sv}')
    def GetAll(self, i): return self.props if i == self.iface else {}
    @dbus.service.signal(PROP, signature='sa{sv}as')
    def PropertiesChanged(self, i, ch, inv): pass

class Chr(Obj):
    def __init__(self, bus, path, svc, uuid, flags, value=b''):
        self.value, self.on = value, False
        super().__init__(bus, path, 'org.bluez.GattCharacteristic1', {
            'Service': dbus.ObjectPath(svc), 'UUID': uuid,
            'Flags': dbus.Array(flags, signature='s')})
    @dbus.service.method('org.bluez.GattCharacteristic1', in_signature='a{sv}', out_signature='ay')
    def ReadValue(self, o): return arr(self.value[int(o.get('offset', 0)):])
    @dbus.service.method('org.bluez.GattCharacteristic1', in_signature='aya{sv}')
    def WriteValue(self, v, o): self.value = bytes(v)
    @dbus.service.method('org.bluez.GattCharacteristic1')
    def StartNotify(self): self.on = True; log('subscribed', self.path[-2:])
    @dbus.service.method('org.bluez.GattCharacteristic1')
    def StopNotify(self): self.on = False; log('unsubscribed', self.path[-2:])
    def send(self, v):
        self.value = v
        self.PropertiesChanged(self.iface, {'Value': arr(v)}, [])

class Desc(Obj):
    def __init__(self, bus, path, chrc, value):
        self.value = value
        super().__init__(bus, path, 'org.bluez.GattDescriptor1', {
            'Characteristic': dbus.ObjectPath(chrc), 'UUID': '2908',
            'Flags': dbus.Array(['read'], signature='s')})
    @dbus.service.method('org.bluez.GattDescriptor1', in_signature='a{sv}', out_signature='ay')
    def ReadValue(self, o): return arr(self.value)

class App(dbus.service.Object):
    def __init__(self, bus):
        self.objs = []
        super().__init__(bus, '/t')
        s = '/t/s0'
        self.objs.append(Obj(bus, s, 'org.bluez.GattService1', {'UUID': '1812', 'Primary': True}))
        r = ['encrypt-read']
        self.objs += [Chr(bus, s + '/c0', s, '2a4a', r, bytes([0x11, 1, 0, 2])),
                      Chr(bus, s + '/c1', s, '2a4b', r, MAP),
                      Chr(bus, s + '/c2', s, '2a4c', ['write-without-response'])]
        self.rep = {}
        for i in (1, 2, 3):
            p = f'{s}/r{i}'
            c = Chr(bus, p, s, '2a4d', ['encrypt-read', 'notify'], bytes({1: 8, 2: 4, 3: 2}[i]))
            self.objs += [c, Desc(bus, p + '/d', p, bytes([i, 1]))]
            self.rep[i] = c
    @dbus.service.method('org.freedesktop.DBus.ObjectManager', out_signature='a{oa{sa{sv}}}')
    def GetManagedObjects(self):
        return {dbus.ObjectPath(o.path): {o.iface: o.props} for o in self.objs}

class Agent(dbus.service.Object):
    ok = err = None
    I = 'org.bluez.Agent1'
    @dbus.service.method(I)
    def Release(self): pass
    @dbus.service.method(I)
    def Cancel(self): log('ask cancelled')
    @dbus.service.method(I, in_signature='ou', async_callbacks=('ok', 'err'))
    def RequestConfirmation(self, dev, n, ok, err):
        Agent.ok, Agent.err = ok, err; log(f'compare {n:06d}')
    @dbus.service.method(I, in_signature='o', out_signature='u', async_callbacks=('ok', 'err'))
    def RequestPasskey(self, dev, ok, err):
        Agent.ok, Agent.err = ok, err; log('enter')
    @dbus.service.method(I, in_signature='ouq')
    def DisplayPasskey(self, dev, n, k): log(f'show {n:06d}')
    @dbus.service.method(I, in_signature='o')
    def RequestAuthorization(self, dev): log('authorized')
    @dbus.service.method(I, in_signature='os')
    def AuthorizeService(self, dev, u): pass

class No(dbus.DBusException): _dbus_error_name = 'org.bluez.Error.Rejected'

dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
bus, loop = dbus.SystemBus(), GLib.MainLoop()
om = dbus.Interface(bus.get_object(BZ, '/'), 'org.freedesktop.DBus.ObjectManager')
ad = next(p for p, i in om.GetManagedObjects().items() if 'org.bluez.GattManager1' in i)
adapter = bus.get_object(BZ, ad)
app, agent = App(bus), Agent(bus, '/t/agent')
adv = Obj(bus, '/t/adv', 'org.bluez.LEAdvertisement1', {
    'Type': 'peripheral', 'ServiceUUIDs': dbus.Array(['1812'], signature='s'),
    'LocalName': NAME, 'Appearance': dbus.UInt16(0x3c1), 'Discoverable': True})
def bad(e): log('error', e); loop.quit()
am = dbus.Interface(bus.get_object(BZ, '/org/bluez'), 'org.bluez.AgentManager1')
am.RegisterAgent('/t/agent', IOCAP); am.RequestDefaultAgent('/t/agent')
props = dbus.Interface(adapter, PROP)
was = props.Get('org.bluez.Adapter1', 'Pairable')
props.Set('org.bluez.Adapter1', 'Pairable', True)
dbus.Interface(adapter, 'org.bluez.GattManager1').RegisterApplication('/t', {},
    reply_handler=lambda: log('app'), error_handler=bad)
dbus.Interface(adapter, 'org.bluez.LEAdvertisingManager1').RegisterAdvertisement('/t/adv', {},
    reply_handler=lambda: log('advertising'), error_handler=bad)
log('address', props.Get('org.bluez.Adapter1', 'Address'))

board = None                    # only the device that connects while we run
def changed(i, ch, inv, path):
    global board
    if i == 'org.bluez.Device1' and 'Connected' in ch:
        if ch['Connected']:
            d = dbus.Interface(bus.get_object(BZ, path), PROP).GetAll('org.bluez.Device1')
            if not d['Paired'] or path == board or d.get('Name') == 'unoq': board = path
        if path == board: log('connected' if ch['Connected'] else 'disconnected')
    if path == board and 'Paired' in ch: log('paired', bool(ch['Paired']))
bus.add_signal_receiver(changed, 'PropertiesChanged', PROP, BZ, path_keyword='path')

def command(fd, cond):
    line = sys.stdin.readline()
    a = line.split()
    if not line or (a and a[0] == 'quit'): loop.quit(); return False
    if not a: return True
    n = [int(x, 0) for x in a[1:]] if len(a) > 1 else []
    r = app.rep
    if a[0] == 'key':
        for u in n: r[1].send(bytes([0, 0, u, 0, 0, 0, 0, 0])); r[1].send(bytes(8))
    elif a[0] == 'down': r[1].send(bytes([0, 0] + (n + [0] * 6)[:6]))
    elif a[0] == 'up': r[1].send(bytes(8))
    elif a[0] == 'move': r[2].send(struct.pack('Bbbb', n[3], n[0], n[1], n[2]))
    elif a[0] == 'media': r[3].send(struct.pack('<H', n[0])); r[3].send(bytes(2))
    elif a[0] in ('yes', 'number') and Agent.ok:
        Agent.ok(*([dbus.UInt32(n[0])] if n else [])); Agent.ok = None
    elif a[0] == 'no' and Agent.err: Agent.err(No('no')); Agent.err = None
    elif a[0] == 'drop' and board:
        dbus.Interface(bus.get_object(BZ, board), 'org.bluez.Device1').Disconnect()
    elif a[0] == 'forget' and board:
        dbus.Interface(adapter, 'org.bluez.Adapter1').RemoveDevice(board)
    return True
GLib.io_add_watch(sys.stdin.fileno(), GLib.IO_IN | GLib.IO_HUP, command)
try: loop.run()
finally: props.Set('org.bluez.Adapter1', 'Pairable', was)
