#!/usr/bin/env python3
"""
On-demand AT-SPI2 semantic anchor extractor for qwm.
Emits TSV lines: x\ty\tw\th\trole\tname
Exits 0 if AT-SPI2 bus was queried cleanly; exits 1 if unavailable.
"""
import sys

CLICKABLE_ROLES = {
    "push button", "toggle button", "check box", "radio button",
    "text", "entry", "password text", "link", "menu item",
    "page tab", "combo box", "spin button", "list item",
}

def main():
    try:
        import gi
        gi.require_version("Atspi", "2.0")
        from gi.repository import Atspi
    except Exception:
        return 1

    try:
        desktop = Atspi.get_desktop(0)
        if desktop is None:
            return 1
        emitted = 0

        def walk(node, depth=0):
            nonlocal emitted
            if node is None or depth > 12 or emitted >= 96:
                return
            try:
                role = (node.get_role_name() or "").lower()
                if role in CLICKABLE_ROLES:
                    comp = node.get_component_iface()
                    if comp is not None:
                        ext = comp.get_extents(Atspi.CoordType.SCREEN)
                        if ext.width > 0 and ext.height > 0:
                            name = (node.get_name() or "").replace("\t", " ").replace("\n", " ")[:60]
                            sys.stdout.write(f"{ext.x}\t{ext.y}\t{ext.width}\t{ext.height}\t{role[:20]}\t{name}\n")
                            emitted += 1
                cnt = node.get_child_count()
                for i in range(min(cnt, 64)):
                    walk(node.get_child_at_index(i), depth + 1)
            except Exception:
                return

        for i in range(desktop.get_child_count()):
            walk(desktop.get_child_at_index(i), 0)
        return 0
    except Exception:
        return 1

if __name__ == "__main__":
    sys.exit(main())
