"""Two-part enclosure for the rp2040zeroAmp board.

Run with FreeCAD's Python:  FreeCADCmd make_case.py
Writes case_bottom.stl / case_top.stl (print orientation, open side up),
plus STEP files in assembled position.

Coordinates (mm): x across the board (0..20), y along it (0 = USB end,
49 = jack end), z up, with the PCB bottom face at z = 0. All board positions
are taken from rp2040zeroAmp.kicad_pcb (board origin at 100, 100).

The shells meet at the PCB top face. The PCB sits on two bosses with pins
through the M2 mounting holes and on four corner ledges; tubes in the top
shell press it down around the pins. The halves are held by a friction-fit
tongue and rebate, no screws.
"""
import os

import FreeCAD as App
import MeshPart
import Part

V = App.Vector

# ---- board ---------------------------------------------------------------
PCB_X, PCB_Y, PCB_T = 20.0, 49.0, 1.6
HOLES = [(2.8, 26.7), (17.2, 26.7)]  # M2 mounting holes H1, H2
USB_X = 10.0                          # centre of the RP2040-Zero USB-C connector
MODULE_OVERHANG = 3.4                 # module + connector past the PCB edge at the USB end

# ---- clearances ----------------------------------------------------------
GAP = 0.35            # PCB edge to cavity wall
BELOW = 8.0           # under the PCB: SMD parts, pin stubs and the extra 220 uF capacitor lying flat
ABOVE = 13.0          # over the PCB: 11 mm electrolytics are the tallest parts

# ---- shell ---------------------------------------------------------------
WALL, FLOOR, CEIL = 2.0, 1.6, 1.6
CORNER_R = 2.0
TONGUE_T, TONGUE_H = 0.9, 2.0
FIT = 0.12            # tongue to rebate clearance per side

# ---- openings (both span the split line) ---------------------------------
USB_W = 13.5          # wide enough for the plug overmold
USB_Z = (-0.6, PCB_T + 8.6)   # covers the module mounted flush or on pin headers
JACK_X = (0.6, 19.4)  # one window for both 3.5 mm jacks, fits plug bodies up to 9 mm
JACK_Z = (-0.5, PCB_T + 7.4)

# ---- PCB supports --------------------------------------------------------
BOSS_R, PIN_R, PIN_H = 2.2, 0.95, 1.2
TUBE_R, TUBE_BORE = 2.0, 1.2
LEDGE_X, LEDGE_Y = 1.3, 1.6

x0, x1 = -GAP, PCB_X + GAP
y0, y1 = -MODULE_OVERHANG, PCB_Y + GAP
z_floor = -BELOW
z_split = PCB_T
z_ceil = PCB_T + ABOVE


def box(xa, xb, ya, yb, za, zb):
    return Part.makeBox(xb - xa, yb - ya, zb - za, V(xa, ya, za))


def rounded_box(xa, xb, ya, yb, za, zb, r):
    b = box(xa, xb, ya, yb, za, zb)
    vertical = [e for e in b.Edges if abs(e.Vertexes[0].X - e.Vertexes[1].X) < 1e-6
                and abs(e.Vertexes[0].Y - e.Vertexes[1].Y) < 1e-6]
    return b.makeFillet(r, vertical)


def cyl(x, y, r, za, zb):
    return Part.makeCylinder(r, zb - za, V(x, y, za))


def windows():
    usb = box(USB_X - USB_W / 2, USB_X + USB_W / 2, y0 - WALL - 1, y0 + 0.01, USB_Z[0], USB_Z[1])
    jack = box(JACK_X[0], JACK_X[1], y1 - 0.01, y1 + WALL + 1, JACK_Z[0], JACK_Z[1])
    return usb.fuse(jack)


def make_bottom():
    s = rounded_box(x0 - WALL, x1 + WALL, y0 - WALL, y1 + WALL, z_floor - FLOOR, z_split, CORNER_R)
    s = s.cut(box(x0, x1, y0, y1, z_floor, z_split + 1))

    tongue = box(x0 - TONGUE_T, x1 + TONGUE_T, y0 - TONGUE_T, y1 + TONGUE_T, z_split, z_split + TONGUE_H)
    tongue = tongue.cut(box(x0, x1, y0, y1, z_split - 1, z_split + TONGUE_H + 1))
    s = s.fuse(tongue)

    for hx, hy in HOLES:
        s = s.fuse(cyl(hx, hy, BOSS_R, z_floor, 0))
        s = s.fuse(cyl(hx, hy, PIN_R, 0, PCB_T + PIN_H))

    for xa, xb in ((x0, LEDGE_X), (PCB_X - LEDGE_X, x1)):
        s = s.fuse(box(xa, xb, y0, LEDGE_Y, z_floor, 0))
        s = s.fuse(box(xa, xb, PCB_Y - LEDGE_Y, y1, z_floor, 0))

    return s.cut(windows()).removeSplitter()


def make_top():
    s = rounded_box(x0 - WALL, x1 + WALL, y0 - WALL, y1 + WALL, z_split, z_ceil + CEIL, CORNER_R)
    s = s.cut(box(x0, x1, y0, y1, z_split - 1, z_ceil))

    t = TONGUE_T + FIT
    s = s.cut(box(x0 - t, x1 + t, y0 - t, y1 + t, z_split - 1, z_split + TONGUE_H + 0.2))

    for hx, hy in HOLES:
        tube = cyl(hx, hy, TUBE_R, z_split + 0.05, z_ceil + 0.01)
        s = s.fuse(tube.cut(cyl(hx, hy, TUBE_BORE, z_split - 1, z_split + PIN_H + 1.0)))

    return s.cut(windows()).removeSplitter()


def export(shape, name, flip):
    here = os.path.dirname(os.path.abspath(__file__))
    shape.exportStep(os.path.join(here, name + ".step"))
    printed = shape.copy()
    if flip:
        printed.rotate(V(0, 0, 0), V(0, 1, 0), 180)
    bb = printed.BoundBox
    printed.translate(V(-bb.XMin, -bb.YMin, -bb.ZMin))
    mesh = MeshPart.meshFromShape(Shape=printed, LinearDeflection=0.03, AngularDeflection=0.2)
    mesh.write(os.path.join(here, name + ".stl"))
    bb = printed.BoundBox
    print(f"{name}: {bb.XLength:.1f} x {bb.YLength:.1f} x {bb.ZLength:.1f} mm, "
          f"volume {shape.Volume / 1000:.2f} cm3, valid={shape.isValid()}, solids={len(shape.Solids)}")


export(make_bottom(), "case_bottom", flip=False)
export(make_top(), "case_top", flip=True)
