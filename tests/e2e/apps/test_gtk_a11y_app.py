#!/usr/bin/env python3
"""
Minimal GTK3 app with real AT-SPI2 accessible buttons for Capability 5 E2E tests.
Prints X11 window ID on stdout, logs button clicks to --log file.
"""
import argparse
import os
import signal
import sys

os.environ["GTK_MODULES"] = "gail:atk-bridge"
os.environ["NO_AT_BRIDGE"] = "0"

import gi
gi.require_version("Gtk", "3.0")
gi.require_version("Gdk", "3.0")
from gi.repository import Gtk, Gdk, GLib


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--title", default="qwm-gtk-a11y")
    ap.add_argument("--button-label", default="Submit Form")
    ap.add_argument("--secret-label", default="Token SYNTH_SECRET_9F3A7C")
    ap.add_argument("--x", type=int, default=40)
    ap.add_argument("--y", type=int, default=40)
    ap.add_argument("--w", type=int, default=300)
    ap.add_argument("--h", type=int, default=160)
    ap.add_argument("--log", required=True)
    args = ap.parse_args()

    clicks = {"n": 0}
    logf = open(args.log, "w", buffering=1)

    win = Gtk.Window(title=args.title)
    win.set_default_size(args.w, args.h)
    win.move(args.x, args.y)

    box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
    win.add(box)

    btn1 = Gtk.Button(label=args.button_label)
    def on_click(_b):
        clicks["n"] += 1
        logf.write(f"BTN_CLICK {clicks['n']}\n")
    btn1.connect("clicked", on_click)
    box.pack_start(btn1, True, True, 4)

    btn2 = Gtk.Button(label=args.secret_label)
    box.pack_start(btn2, True, True, 4)

    def on_realize(w):
        gwin = w.get_window()
        if gwin is not None:
            xid = gwin.get_xid()
            sys.stdout.write(f"{xid}\n")
            sys.stdout.flush()

    win.connect("realize", on_realize)
    win.connect("destroy", Gtk.main_quit)
    win.show_all()

    GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, signal.SIGTERM, Gtk.main_quit)
    Gtk.main()
    logf.close()


if __name__ == "__main__":
    main()
