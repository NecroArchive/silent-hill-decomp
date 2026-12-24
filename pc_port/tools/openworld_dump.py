#!/usr/bin/env python3
"""Print what is needed to author an open-world island (docs/OpenWorld_Guide.md).

    python openworld_dump.py SC0300.IPD
    python openworld_dump.py SC0300.IPD --near 140 18.4 1.5
    python openworld_dump.py --offset 140.0 18.4 100.0 23.2

The .IPD files are the map chunks in the BG folder of an extracted disc. All
figures are world units in the disc's own coordinates, +Y down: the ORIGINAL
space every table in pc_openworld.c is written in.
"""
import argparse
import struct

COLL = 0x54  # collision block; its offsets are relative to here


def name8(raw):
    return raw.split(b"\0")[0].rstrip().decode("ascii", "replace")


def span(vals):
    return f"{min(vals):8.2f}..{max(vals):8.2f}"


class Chunk:
    def __init__(self, data):
        if data[0] != 0x14:
            raise SystemExit("not an IPD chunk")
        self.d = data
        self.cx, self.cz = struct.unpack_from("<bb", data, 2)

    def walls(self):
        """(index, x0, z0, x1, z1, floor side A, floor side B, flag gate)"""
        d = self.d
        px, pz, _ = struct.unpack_from("<iiI", d, COLL)
        count = d[COLL + 10]
        o_vert, _o_floor, o_wall = struct.unpack_from("<III", d, COLL + 0xC)
        for i in range(count):
            w0, w1, _len, v0, v1, s0, s1 = struct.unpack_from("<HHh4B", d, COLL + o_wall + i * 10)
            ax, _, az = struct.unpack_from("<3h", d, COLL + o_vert + v0 * 6)
            bx, _, bz = struct.unpack_from("<3h", d, COLL + o_vert + v1 * 6)
            yield (i, (px + ax) / 256, (pz + az) / 256, (px + bx) / 256, (pz + bz) / 256,
                   s0, s1, (w0 >> 14) * 4 | (w1 >> 14))

    def floors(self):
        d = self.d
        count = d[COLL + 9]
        o_floor = struct.unpack_from("<I", d, COLL + 0x10)[0]
        for i in range(count):
            _rx, base, _rz, _bits, tx, tz = struct.unpack_from("<hhhHhh", d, COLL + o_floor + i * 12)
            yield i, base / 256, tx, tz

    def meshes(self):
        """model name -> [(prim count, [vertices, q8 model-local])]"""
        d = self.d
        lm = struct.unpack_from("<I", d, 4)[0]
        n = d[lm + 8]
        hdrs = lm + struct.unpack_from("<I", d, lm + 12)[0]
        out = {}
        for i in range(n):
            off = hdrs + i * 16
            first = lm + struct.unpack_from("<I", d, off + 12)[0]
            lst = []
            for j in range(d[off + 8]):
                prims, verts, _n, _s, _p, o_xy, o_z = struct.unpack_from("<4B3I", d, first + j * 24)
                lst.append((prims, [struct.unpack_from("<hh", d, lm + o_xy + k * 4) +
                                    struct.unpack_from("<h", d, lm + o_z + k * 2)
                                    for k in range(verts)]))
            out[name8(d[off:off + 8])] = lst
        return out

    def instances(self):
        """(model name, x, y, z, rotation rows q12)"""
        d = self.d
        n_buf = d[9]
        o_info, o_buf = struct.unpack_from("<II", d, 0x14)
        for i in range(n_buf):
            buf = o_buf + i * 24
            o_inst = struct.unpack_from("<I", d, buf + 0xC)[0]
            for j in range(d[buf]):
                p = o_inst + j * 36
                info = o_info + struct.unpack_from("<I", d, p)[0] * 16
                m = struct.unpack_from("<9h", d, p + 4)
                x, y, z = struct.unpack_from("<3i", d, p + 0x18)
                yield (name8(d[info + 4:info + 12]), x / 256 + self.cx * 40, y / 256,
                       z / 256 + self.cz * 40, (m[0:3], m[3:6], m[6:9]))


def dump(chunk, near):
    def shown(x0, x1, z0, z1):
        if near is None:
            return True
        x, z, r = near
        return x0 <= x + r and x1 >= x - r and z0 <= z + r and z1 >= z - r

    print(f"cell ({chunk.cx}, {chunk.cz})  origin x {chunk.cx * 40}  z {chunk.cz * 40}")
    print("\nCOLLISION SPLIT LINES (floor index each side, 255 = none; gate = event-flag bit)")
    for i, x0, z0, x1, z1, s0, s1, gate in chunk.walls():
        if shown(min(x0, x1), max(x0, x1), min(z0, z1), max(z0, z1)):
            print(f"  {i:3}  x {span((x0, x1))}  z {span((z0, z1))}  floors {s0:3}/{s1:3}  gate {gate}")
    print("\nFLOOR SURFACES (base height, tilt x/z q12; the lowest number is the highest floor)")
    for i, base, tx, tz in chunk.floors():
        print(f"  {i:3}  y {base:7.2f}  tilt {tx}/{tz}")

    meshes = chunk.meshes()
    placed = list(chunk.instances())
    uses = {}
    for name, *_ in placed:
        uses[name] = uses.get(name, 0) + 1
    print("\nMODEL INSTANCES (translation, then world bounds per mesh; x1 = safe to cut prims from)")
    for name, tx, ty, tz, rot in placed:
        rows = []
        for mi, (prims, verts) in enumerate(meshes.get(name, [])):
            if not verts:
                continue
            w = [[sum(rot[r][c] * v[c] for c in range(3)) / 4096 / 256 + t
                  for r, t in enumerate((tx, ty, tz))] for v in verts]
            xs, ys, zs = zip(*w)
            if shown(min(xs), max(xs), min(zs), max(zs)):
                rows.append(f"       mesh {mi:2} {prims:3} prims  x {span(xs)}  y {span(ys)}  z {span(zs)}")
        if rows or (name not in meshes and shown(tx, tx, tz, tz)):
            note = "" if name in meshes else "  (model lives in the map's shared .PLM)"
            print(f"  {name:8} x{uses[name]}  at {tx:8.2f} {ty:7.2f} {tz:8.2f}{note}")
            print("\n".join(rows) if rows else "", end="\n" if rows else "")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("ipd", nargs="?")
    ap.add_argument("--near", nargs=3, type=float, metavar=("X", "Z", "RADIUS"),
                    help="only what touches this square, e.g. around a door's map point")
    ap.add_argument("--offset", nargs=4, type=float, metavar=("HERE_X", "HERE_Z", "THERE_X", "THERE_Z"),
                    help="island offset that makes two door map points coincide")
    a = ap.parse_args()
    if a.offset:
        hx, hz, tx, tz = a.offset
        print(f"move the other room by x {hx - tx:+.2f}  z {hz - tz:+.2f}")
    if a.ipd:
        with open(a.ipd, "rb") as f:
            dump(Chunk(f.read()), a.near)
    elif not a.offset:
        ap.error("give an .IPD file or --offset")


if __name__ == "__main__":
    main()
