#!/usr/bin/env python3
"""The parts of a desktop a headless one lacks: a tray that shows icons, and notifications with buttons. engine_test.py drives it.

One JSON line per command on standard input, one answer line on standard output:
  "tray"            the icon's facts and its menu, or null while no icon came
  {"press": id}     clicks a menu row
  {"answer": word}  presses that button of the newest notification, or null when none has it
"""
import json, sys

from gi.repository import Gio, GLib

TEXT = """<node>
<interface name="org.kde.StatusNotifierWatcher">
 <method name="RegisterStatusNotifierItem"><arg type="s" direction="in"/></method>
 <property name="IsStatusNotifierHostRegistered" type="b" access="read"/>
</interface>
<interface name="org.freedesktop.Notifications">
 <method name="GetCapabilities"><arg type="as" direction="out"/></method>
 <method name="Notify"><arg type="s" direction="in"/><arg type="u" direction="in"/><arg type="s" direction="in"/><arg type="s" direction="in"/>
  <arg type="s" direction="in"/><arg type="as" direction="in"/><arg type="a{sv}" direction="in"/><arg type="i" direction="in"/>
  <arg type="u" direction="out"/></method>
 <method name="CloseNotification"><arg type="u" direction="in"/></method>
 <signal name="ActionInvoked"><arg type="u"/><arg type="s"/></signal>
</interface></node>"""
bus = Gio.bus_get_sync(Gio.BusType.SESSION)
about = Gio.DBusNodeInfo.new_for_xml(TEXT)
item = None  # (bus name, object path)
notices = []  # (id, title, buttons)
last = 0


def on_call(_bus, sender, _path, _interface, method, arguments, call):
    global item, last
    arguments = arguments.unpack()
    if method == "RegisterStatusNotifierItem":
        item = (sender, arguments[0]) if arguments[0].startswith("/") else (arguments[0], "/StatusNotifierItem")
        call.return_value(None)
    elif method == "GetCapabilities":
        call.return_value(GLib.Variant("(as)", (["actions", "body"],)))
    elif method == "Notify":
        last += 1
        notices.append((last, arguments[3], arguments[5][::2]))
        call.return_value(GLib.Variant("(u)", (last,)))
    else:
        notices[:] = [n for n in notices if n[0] != arguments[0]]
        call.return_value(None)


def ask(path, interface, method, arguments):
    return bus.call_sync(item[0], path, interface, method, arguments, None, Gio.DBusCallFlags.NONE, 5000, None)


def handle(command):
    if command == "tray":
        if not item:
            return None
        facts = ask(item[1], "org.freedesktop.DBus.Properties", "GetAll", GLib.Variant("(s)", ("org.kde.StatusNotifierItem",))).unpack()[0]
        rows = ask(facts["Menu"], "com.canonical.dbusmenu", "GetLayout", GLib.Variant("(iias)", (0, -1, []))).unpack()[1][2]
        # The middle of the dot, as A R G B, of the biggest picture.
        width, height, pixels = max(facts["IconPixmap"], key=lambda p: p[0])
        at = int(width * 0.73) * (width + 1) * 4
        return dict(id=facts["Id"], tooltip=facts["ToolTip"][3], sizes=[p[0] for p in facts["IconPixmap"]], whole=len(pixels) == width * height * 4,
                    dot=list(pixels[at:at + 4]), rows=[dict(id=r[0], **r[1]) for r in rows])
    if "press" in command:
        ask("/StatusNotifierItem/Menu", "com.canonical.dbusmenu", "Event", GLib.Variant("(isvu)", (command["press"], "clicked", GLib.Variant("i", 0), 0)))
        return True
    for number, title, buttons in reversed(notices):
        if command["answer"] in buttons:
            bus.emit_signal(None, "/org/freedesktop/Notifications", "org.freedesktop.Notifications", "ActionInvoked",
                            GLib.Variant("(us)", (number, command["answer"])))
            return title
    return None


def on_line(_source, _condition):
    line = sys.stdin.readline()
    if not line:
        loop.quit()
        return False
    try:
        answer = handle(json.loads(line))
    except GLib.Error as error:
        answer = {"error": error.message}
    print(json.dumps(answer), flush=True)
    return True


for path, name, interface in (("/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher", about.interfaces[0]),
                              ("/org/freedesktop/Notifications", "org.freedesktop.Notifications", about.interfaces[1])):
    bus.register_object(path, interface, on_call, lambda *_: GLib.Variant("b", True), None)
    Gio.bus_own_name_on_connection(bus, name, Gio.BusNameOwnerFlags.NONE, None, None)
GLib.io_add_watch(sys.stdin.fileno(), GLib.IO_IN | GLib.IO_HUP, on_line)
loop = GLib.MainLoop()
loop.run()
