# Stand-in for xdg-desktop-portal's RemoteDesktop and InputCapture that skips the consent
# dialog, which cannot be answered headless. Every call is passed to mutter's own D-Bus API,
# so saakvm talks to the real compositor through the same protocol the real portal speaks.
import sys
from gi.repository import Gio, GLib

XML = '''<node>
<interface name="org.freedesktop.portal.RemoteDesktop">
  <method name="CreateSession"><arg type="a{sv}" direction="in"/><arg type="o" direction="out"/></method>
  <method name="SelectDevices"><arg type="o" direction="in"/><arg type="a{sv}" direction="in"/><arg type="o" direction="out"/></method>
  <method name="Start"><arg type="o" direction="in"/><arg type="s" direction="in"/><arg type="a{sv}" direction="in"/><arg type="o" direction="out"/></method>
  <method name="ConnectToEIS"><arg type="o" direction="in"/><arg type="a{sv}" direction="in"/><arg type="h" direction="out"/></method>
  <property name="version" type="u" access="read"/>
  <property name="AvailableDeviceTypes" type="u" access="read"/>
</interface>
<interface name="org.freedesktop.portal.InputCapture">
  <method name="CreateSession"><arg type="s" direction="in"/><arg type="a{sv}" direction="in"/><arg type="o" direction="out"/></method>
  <method name="GetZones"><arg type="o" direction="in"/><arg type="a{sv}" direction="in"/><arg type="o" direction="out"/></method>
  <method name="SetPointerBarriers"><arg type="o" direction="in"/><arg type="a{sv}" direction="in"/><arg type="aa{sv}" direction="in"/><arg type="u" direction="in"/><arg type="o" direction="out"/></method>
  <method name="Enable"><arg type="o" direction="in"/><arg type="a{sv}" direction="in"/></method>
  <method name="Disable"><arg type="o" direction="in"/><arg type="a{sv}" direction="in"/></method>
  <method name="Release"><arg type="o" direction="in"/><arg type="a{sv}" direction="in"/></method>
  <method name="ConnectToEIS"><arg type="o" direction="in"/><arg type="a{sv}" direction="in"/><arg type="h" direction="out"/></method>
  <property name="version" type="u" access="read"/>
  <property name="SupportedCapabilities" type="u" access="read"/>
</interface>
</node>'''

RD, IC = 'org.freedesktop.portal.RemoteDesktop', 'org.freedesktop.portal.InputCapture'
MRD, MIC = 'org.gnome.Mutter.RemoteDesktop', 'org.gnome.Mutter.InputCapture'
bus = Gio.bus_get_sync(Gio.BusType.SESSION)
sessions = {}  # portal session handle -> mutter session path
barriers = {}  # portal session handle -> {mutter barrier id: saakvm barrier id}


def log(*args):
    print('portal:', *args, flush=True)


def mutter(name, path, iface, method, args=None, reply=None, fds=False):
    if fds:
        result, fdlist = bus.call_with_unix_fd_list_sync(name, path, iface, method, args, reply,
                                                        0, -1, None, None)
        return result, fdlist
    return bus.call_sync(name, path, iface, method, args, reply, 0, -1, None)


def request(sender, options, results):
    """Answers like the portal: a Request path now, its Response signal a moment later."""
    token = options.get('handle_token', 't')
    path = '/org/freedesktop/portal/desktop/request/%s/%s' % (sender[1:].replace('.', '_'), token)
    GLib.timeout_add(20, lambda: bus.emit_signal(sender, path, 'org.freedesktop.portal.Request', 'Response',
                                                 GLib.Variant('(ua{sv})', (0, results))) and False)
    return GLib.Variant('(o)', (path,))


def handle(sender, options):
    return '/org/freedesktop/portal/desktop/session/%s/%s' % (sender[1:].replace('.', '_'),
                                                              options.get('session_handle_token', 's'))


def forward(signal, portal_handle):
    def on(conn, sender, path, iface, member, params):
        args = params.unpack()
        if member == 'Activated':
            barrier, activation, pos = args
            log('activated barrier %d at %d,%d' % (barriers[portal_handle].get(barrier, 0), pos[0], pos[1]))
            opts = {'activation_id': GLib.Variant('u', activation),
                    'barrier_id': GLib.Variant('u', barriers[portal_handle].get(barrier, 0)),
                    'cursor_position': GLib.Variant('(dd)', pos)}
        elif member == 'Deactivated':
            log('deactivated')
            opts = {'activation_id': GLib.Variant('u', args[0])}
        else:
            opts = {}
        bus.emit_signal(None, '/org/freedesktop/portal/desktop', IC, member,
                        GLib.Variant('(oa{sv})', (portal_handle, opts)))
    bus.signal_subscribe(None, MIC + '.Session', signal, sessions[portal_handle], None, 0, on)


def call(conn, sender, path, iface, method, params, invocation):
    a = params.unpack()
    if iface == RD and method == 'CreateSession':
        h = handle(sender, a[0])
        sessions[h] = mutter(MRD, '/org/gnome/Mutter/RemoteDesktop', MRD, 'CreateSession').unpack()[0]
        return invocation.return_value(request(sender, a[0], {'session_handle': GLib.Variant('s', h)}))
    if iface == RD and method == 'SelectDevices':
        return invocation.return_value(request(sender, a[1], {}))
    if iface == RD and method == 'Start':
        mutter(MRD, sessions[a[0]], MRD + '.Session', 'Start')
        log('remote desktop granted')
        return invocation.return_value(request(sender, a[2], {'devices': GLib.Variant('u', 3)}))
    if iface == IC and method == 'CreateSession':
        h = handle(sender, a[1])
        sessions[h] = mutter(MIC, '/org/gnome/Mutter/InputCapture', MIC, 'CreateSession',
                             GLib.Variant('(u)', (3,))).unpack()[0]
        barriers[h] = {}
        for signal in ('Activated', 'Deactivated', 'Disabled', 'ZonesChanged'):
            forward(signal, h)
        log('input capture granted')
        return invocation.return_value(request(sender, a[1], {'session_handle': GLib.Variant('s', h),
                                                              'capabilities': GLib.Variant('u', 3)}))
    if iface == IC and method == 'GetZones':
        serial, zones = mutter(MIC, sessions[a[0]], MIC + '.Session', 'GetZones').unpack()
        log('zones', zones)
        return invocation.return_value(request(sender, a[1], {'zones': GLib.Variant('a(uuii)', zones),
                                                              'zone_set': GLib.Variant('u', serial)}))
    if iface == IC and method == 'SetPointerBarriers':
        session, options, wanted, zone_set = a
        mutter(MIC, sessions[session], MIC + '.Session', 'ClearBarriers')
        barriers[session].clear()
        failed = []
        for b in wanted:
            try:
                got = mutter(MIC, sessions[session], MIC + '.Session', 'AddBarrier',
                             GLib.Variant('(u(iiii))', (zone_set, tuple(b['position'])))).unpack()[0]
                barriers[session][got] = b['barrier_id']
                log('barrier %d at %s' % (b['barrier_id'], tuple(b['position'])))
            except GLib.Error as e:
                log('barrier %d refused: %s' % (b['barrier_id'], e.message))
                failed.append(b['barrier_id'])
        return invocation.return_value(request(sender, options, {'failed_barriers': GLib.Variant('au', failed)}))
    if iface == IC and method in ('Enable', 'Disable', 'Release'):
        if method == 'Release':
            log('release', {k: v for k, v in a[1].items()})
        mutter(MIC, sessions[a[0]], MIC + '.Session', method,
               GLib.Variant('(a{sv})', ({k: GLib.Variant('u' if k == 'activation_id' else '(dd)', v)
                                          for k, v in a[1].items()},)) if method == 'Release' else None)
        return invocation.return_value(None)
    if method == 'ConnectToEIS':
        mif = (MRD if iface == RD else MIC) + '.Session'
        args = GLib.Variant('(a{sv})', ({},)) if iface == RD else None
        result, fds = mutter(MRD if iface == RD else MIC, sessions[a[0]], mif, 'ConnectToEIS', args, None, True)
        return invocation.return_value_with_unix_fd_list(result, fds)
    invocation.return_dbus_error('org.freedesktop.DBus.Error.UnknownMethod', method)


def get(conn, sender, path, iface, prop):
    return GLib.Variant('u', 2 if prop == 'version' else 3)


node = Gio.DBusNodeInfo.new_for_xml(XML)
for info in node.interfaces:
    bus.register_object('/org/freedesktop/portal/desktop', info, call, get, None)
Gio.bus_own_name_on_connection(bus, 'org.freedesktop.portal.Desktop', Gio.BusNameOwnerFlags.REPLACE,
                               lambda *_: log('ready'), lambda *_: sys.exit('portal: name taken'))
GLib.MainLoop().run()
