"""Linux X11 clipboard peer for the Flatpak portal smoke check."""

import sys
from pathlib import Path

import gi

gi.require_version('Gdk', '3.0')
gi.require_version('GdkPixbuf', '2.0')
gi.require_version('Gtk', '3.0')
from gi.repository import Gdk, GdkPixbuf, GLib, Gtk


state = Path(sys.argv[1])
clipboard = Gtk.Clipboard.get(Gdk.SELECTION_CLIPBOARD)
image_mode = len(sys.argv) > 2 and sys.argv[2] == '--png'
if image_mode:
    local_image = GdkPixbuf.Pixbuf.new(GdkPixbuf.Colorspace.RGB, False, 8, 2, 2)
    local_image.fill(0xa14070ff)
    clipboard.set_image(local_image)
else:
    clipboard.set_text('Linux → Flatpak 剪贴板 café\n', -1)
(state / 'local-ready').touch()


def pasted(_clipboard, text, *_):
    if text != 'Flatpak → Linux 遠程 café\n' * 5000:
        (state / 'peer-error').write_text(f'Unexpected X11 paste length: {len(text or "")}\n', encoding='utf-8')
        Gtk.main_quit()
        return
    (state / 'pasted').touch()
    GLib.timeout_add(25, verify_closed)


def pasted_image(_clipboard, image, *_):
    if image is None or (image.get_width(), image.get_height()) != (2, 2) or image.get_pixels()[:3] != bytes((35, 101, 199)):
        (state / 'peer-error').write_text('Unexpected clipboard image pixels\n', encoding='utf-8')
        Gtk.main_quit()
        return
    (state / 'pasted').touch()
    GLib.timeout_add(25, verify_closed)


def paste_when_ready():
    if (state / 'denied').exists():
        if clipboard.wait_for_text() == 'Linux → Flatpak 剪贴板 café\n':
            (state / 'local-intact').touch()
        else:
            (state / 'peer-error').write_text('The current Linux clipboard was lost on denial\n', encoding='utf-8')
        Gtk.main_quit()
        return GLib.SOURCE_REMOVE
    if not (state / 'remote-ready').exists():
        return GLib.SOURCE_CONTINUE
    if image_mode:
        clipboard.request_image(pasted_image, None)
    else:
        clipboard.request_text(pasted, None)
    return GLib.SOURCE_REMOVE


def verify_closed():
    if not (state / 'closed').exists():
        return GLib.SOURCE_CONTINUE
    remaining = clipboard.wait_for_image() if image_mode else clipboard.wait_for_text()
    if remaining is not None:
        (state / 'peer-error').write_text('Remote content remained available after session close\n', encoding='utf-8')
    else:
        clipboard.set_text('Linux clipboard after remote session', -1)
        (state / 'local-restored').touch()
    Gtk.main_quit()
    return GLib.SOURCE_REMOVE


GLib.timeout_add(25, paste_when_ready)
Gtk.main()
