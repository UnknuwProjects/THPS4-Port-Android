#!/usr/bin/env python3
"""Convert a Wavefront OBJ model into a THPS4 Xbox .skin.xbx part.

The game format was worked out against the skater part files
(head/shirt/pant): a material section, then one sector holding planar
vertex arrays (positions, normals, weights, bone indices, UVs, colors)
and one mesh of degenerate-stitched triangle-strip indices, closed by
a hierarchy link count. This tool keeps the donor part's material
section and sector flags, and writes your geometry in place of the
donor's, so the result loads wherever the donor part did.

Bones: put faces in OBJ groups named after the donor bone they ride:

    g bone_5            rigid: every vertex weighted 1.0 to bone 5
    g bone_2_3_50       blend: 50% bone 2, 50% bone 3

Faces outside such a group use --bone (default 1, the pelvis).
Useful donor bones: 1 pelvis, 2 spine, 3 chest, 5 head,
10-13 one arm (shoulder to hand), 22-25 the other arm,
34-46 the legs. Model units are the game's: a skater stands about
74 units tall, feet at y=0, facing +z. Blender exports need
"Y up" axis conversion and a scale that lands near that height;
--scale and --offset adjust after the fact.

A PNG texture can be baked into the donor's .tex.xbx slot 0 with
--texture; it is resized to the slot's real size.

Examples:
    model_converter.py crown.obj --template head_hawk.skin.xbx \\
        --out head_mine.skin.xbx --bone 5
    model_converter.py crown.obj --template head_hawk.skin.xbx \\
        --template-tex head_hawk.tex.xbx --texture crown.png \\
        --out head_mine.skin.xbx --out-tex head_mine.tex.xbx --bone 5

Needs Pillow and numpy only for --texture.
"""
import argparse
import math
import struct
import sys


# ---------------------------------------------------------------- skin read

def parse_skin(data):
    """Walk a .skin.xbx; return material bytes length and sector fields."""
    p = 0

    def u32():
        nonlocal p
        v = struct.unpack_from('<I', data, p)[0]
        p += 4
        return v

    def i32():
        nonlocal p
        v = struct.unpack_from('<i', data, p)[0]
        p += 4
        return v

    ver = (u32(), u32(), u32())
    if ver != (1, 1, 1):
        raise ValueError('unexpected skin version %r' % (ver,))
    mats = []
    for _ in range(i32()):
        checksum = u32()
        passes = i32()
        p += 11
        for _ in range(passes):
            p += 93
        mats.append(checksum)
    mat_bytes = p
    if i32() != 1:
        raise ValueError('template must hold exactly one sector')
    checksum = u32()
    bone = i32()
    flags = u32()
    mesh_count = i32()
    p += 24 + 16  # bbox + bounding sphere
    if flags & 0x00800000:
        p += 4 + 36
    vcount = i32()
    stride = u32()
    p += vcount * 12
    if flags & 0x04:
        p += vcount * 12
    if flags & 0x10:
        p += vcount * 16 + vcount * 8
    uv_sets = 0
    if flags & 0x01:
        uv_sets = i32()
        p += vcount * 8 * uv_sets
    if flags & 0x02:
        p += vcount * 4
    if flags & (1 << 11):
        p += vcount
    for _ in range(mesh_count):
        p += 8
        icount = i32()
        p += icount * 2
    links = i32() if p < len(data) else 0
    p += links * 80
    if p != len(data):
        raise ValueError('template walk ended at %d of %d bytes' % (p, len(data)))
    return {'mat_bytes': mat_bytes, 'mats': mats, 'checksum': checksum,
            'bone': bone, 'flags': flags, 'stride': stride,
            'uv_sets': uv_sets}


def write_skin(template, verts, tris):
    """verts: (pos, normal, [(bone, weight), ...], uv); tris: index triples."""
    info = parse_skin(template)
    if len(verts) > 65535:
        raise ValueError('%d vertices: the index format stops at 65535'
                         % len(verts))
    out = bytearray(template[:info['mat_bytes']])
    xs = [v[0][0] for v in verts]
    ys = [v[0][1] for v in verts]
    zs = [v[0][2] for v in verts]
    c = ((min(xs) + max(xs)) / 2, (min(ys) + max(ys)) / 2,
         (min(zs) + max(zs)) / 2)
    radius = max(math.dist(v[0], c) for v in verts)
    out += struct.pack('<I', 1)
    out += struct.pack('<IiII', info['checksum'], info['bone'],
                       info['flags'], 1)
    out += struct.pack('<6f', min(xs), min(ys), min(zs),
                       max(xs), max(ys), max(zs))
    out += struct.pack('<4f', c[0], c[1], c[2], radius)
    if info['flags'] & 0x00800000:
        raise ValueError('template sector carries the extra transform block; '
                         'pick another donor part')
    out += struct.pack('<iI', len(verts), info['stride'])
    for pos, _, _, _ in verts:
        out += struct.pack('<3f', *pos)
    if info['flags'] & 0x04:
        for _, n, _, _ in verts:
            out += struct.pack('<3f', *n)
    if info['flags'] & 0x10:
        for _, _, bones, _ in verts:
            w = [0.0, 0.0, 0.0, 0.0]
            for i, (_, weight) in enumerate(bones[:4]):
                w[i] = weight
            out += struct.pack('<4f', *w)
        for _, _, bones, _ in verts:
            b = [0, 0, 0, 0]
            for i, (bone, _) in enumerate(bones[:4]):
                b[i] = bone
            out += struct.pack('<4H', *b)
    if info['flags'] & 0x01:
        out += struct.pack('<i', info['uv_sets'])
        for _, _, _, uv in verts:
            for _ in range(info['uv_sets']):
                out += struct.pack('<2f', *uv)
    if info['flags'] & 0x02:
        out += bytes((255, 255, 255, 128)) * len(verts)
    if info['flags'] & (1 << 11):
        out += bytes(len(verts))
    idx = []
    for a, b, cc in tris:
        if idx:
            idx += [idx[-1], a]
        idx += [a, b, cc]
    out += struct.pack('<IIi', 0, info['mats'][0], len(idx))
    out += struct.pack('<%dH' % len(idx), *idx)
    out += struct.pack('<I', 0)  # hierarchy link count
    parse_skin(bytes(out))  # read back: the walk must land on EOF
    return bytes(out)


# ------------------------------------------------------------------- OBJ in

def parse_group_bones(name, default):
    """bone_5 -> [(5, 1.0)]; bone_2_3_50 -> [(2, .5), (3, .5)]."""
    if not name.startswith('bone_'):
        return [(default, 1.0)]
    parts = name[5:].split('_')
    try:
        if len(parts) == 1:
            return [(int(parts[0]), 1.0)]
        if len(parts) == 3:
            pct = int(parts[2]) / 100.0
            return [(int(parts[0]), pct), (int(parts[1]), 1.0 - pct)]
    except ValueError:
        pass
    raise ValueError('group %r: name it bone_<id> or bone_<id>_<id>_<pct>'
                     % name)


def read_obj(path, default_bone, scale, offset, flip_uv):
    pos, uv, normal = [], [], []
    verts, tris = [], []
    seen = {}
    bones = [(default_bone, 1.0)]

    def vertex(token):
        fields = token.split('/')
        pi = int(fields[0]) - 1
        ti = int(fields[1]) - 1 if len(fields) > 1 and fields[1] else None
        ni = int(fields[2]) - 1 if len(fields) > 2 and fields[2] else None
        key = (pi, ti, ni, tuple(bones))
        if key in seen:
            return seen[key]
        p = tuple(pos[pi][i] * scale + offset[i] for i in range(3))
        t = uv[ti] if ti is not None else (0.0, 0.0)
        if flip_uv:
            t = (t[0], 1.0 - t[1])
        n = normal[ni] if ni is not None else None
        seen[key] = len(verts)
        verts.append([p, n, list(bones), t])
        return seen[key]

    for line in open(path, encoding='utf-8', errors='replace'):
        fields = line.split()
        if not fields:
            continue
        if fields[0] == 'v':
            pos.append(tuple(float(x) for x in fields[1:4]))
        elif fields[0] == 'vt':
            uv.append((float(fields[1]), float(fields[2])))
        elif fields[0] == 'vn':
            normal.append(tuple(float(x) for x in fields[1:4]))
        elif fields[0] in ('g', 'o') and len(fields) > 1:
            bones = parse_group_bones(fields[1], default_bone)
        elif fields[0] == 'f':
            ids = [vertex(tok) for tok in fields[1:]]
            for i in range(1, len(ids) - 1):
                tris.append((ids[0], ids[i], ids[i + 1]))

    if not tris:
        raise ValueError('%s holds no faces' % path)
    # normals: average the face normals where the OBJ gave none
    acc = [[0.0, 0.0, 0.0] for _ in verts]
    for a, b, c in tris:
        pa, pb, pc = verts[a][0], verts[b][0], verts[c][0]
        u = [pb[i] - pa[i] for i in range(3)]
        v = [pc[i] - pa[i] for i in range(3)]
        n = (u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2],
             u[0] * v[1] - u[1] * v[0])
        for i in (a, b, c):
            for k in range(3):
                acc[i][k] += n[k]
    out = []
    for (p, n, bones, t), a in zip(verts, acc):
        if n is None:
            length = math.sqrt(sum(x * x for x in a)) or 1.0
            n = tuple(x / length for x in a)
        else:
            length = math.sqrt(sum(x * x for x in n)) or 1.0
            n = tuple(x / length for x in n)
        out.append((p, n, bones, t))
    return out, tris


# -------------------------------------------------------------- texture in

def bake_texture(template_tex, png_path):
    """Replace slot 0 of a .tex.xbx with a PNG, keeping the file layout."""
    import numpy as np
    from PIL import Image

    data = open(template_tex, 'rb').read()
    _, count = struct.unpack_from('<2I', data, 0)
    texs = []
    off = 8
    for _ in range(count):
        rec = data[off:off + 32]
        _, w, h, lv, _, _, fmt, _ = struct.unpack('<8I', rec)
        levels = []
        p = off + 32
        for _ in range(lv):
            size = struct.unpack_from('<I', data, p)[0]
            levels.append(data[p + 4:p + 4 + size])
            p += 4 + size
        texs.append([rec, w, h, lv, fmt, levels])
        off = p
    if off != len(data):
        raise ValueError('template .tex walk mismatch')

    rec, w, h, lv, fmt, _ = texs[0]
    img = Image.open(png_path).convert('RGBA').resize((w, h), Image.LANCZOS)
    levels = []
    for level in range(lv):
        mw, mh = max(1, w >> level), max(1, h >> level)
        lvl = img if level == 0 else img.resize((mw, mh), Image.BOX)
        levels.append(encode_rgba(lvl) if fmt == 0 else encode_dxt1(lvl))
    texs[0][5] = levels

    out = bytearray(struct.pack('<2I', 1, len(texs)))
    for rec, w, h, lv, fmt, levels in texs:
        out += rec
        for level_data in levels:
            out += struct.pack('<I', len(level_data)) + level_data
    if len(out) != len(data):
        raise ValueError('baked .tex changed size (%d -> %d)'
                         % (len(data), len(out)))
    return bytes(out)


def morton_idx(w, h):
    import numpy as np
    x = np.arange(w, dtype=np.uint32)[None, :]
    y = np.arange(h, dtype=np.uint32)[:, None]

    def spread(v):
        v = (v | (v << 8)) & 0x00FF00FF
        v = (v | (v << 4)) & 0x0F0F0F0F
        v = (v | (v << 2)) & 0x33333333
        v = (v | (v << 1)) & 0x55555555
        return v

    return (spread(x) | (spread(y) << 1)).ravel()


def encode_rgba(img):
    import numpy as np
    w, h = img.size
    arr = np.frombuffer(img.tobytes(), dtype=np.uint8).reshape(-1, 4)
    stored = np.empty_like(arr)
    stored[morton_idx(w, h)] = arr[:, [2, 1, 0, 3]]
    return stored.tobytes()


def encode_dxt1(img):
    import numpy as np

    def q565(c):
        return ((int(c[0]) >> 3) << 11) | ((int(c[1]) >> 2) << 5) | (int(c[2]) >> 3)

    def e565(v):
        r, g, b = (v >> 11) & 31, (v >> 5) & 63, v & 31
        return np.array([r * 255 // 31, g * 255 // 63, b * 255 // 31],
                        dtype=np.float32)

    w, h = img.size
    arr = np.asarray(img.convert('RGB')).astype(np.float32)
    bw, bh = max(1, w // 4), max(1, h // 4)
    padded = np.zeros((bh * 4, bw * 4, 3), dtype=np.float32)
    padded[:h, :w] = arr
    blocks = (padded.reshape(bh, 4, bw, 4, 3).transpose(0, 2, 1, 3, 4)
              .reshape(-1, 16, 3))
    out = bytearray()
    for blk in blocks:
        cand = [(int(np.argmin(blk[:, a])), int(np.argmax(blk[:, a])))
                for a in range(3)]
        d2 = ((blk[:, None, :] - blk[None, :, :]) ** 2).sum(axis=2)
        fi, fj = np.unravel_index(int(np.argmax(d2)), d2.shape)
        cand.append((int(fi), int(fj)))
        best = None
        for i0, i1 in cand:
            v0, v1 = q565(blk[i1]), q565(blk[i0])
            if v0 == v1:
                v1 = v0 - 1 if v0 > 0 else v0 + 1
            if v0 < v1:
                v0, v1 = v1, v0
            c0, c1 = e565(v0), e565(v1)
            pal = np.stack([c0, c1, (2 * c0 + c1) / 3, (c0 + 2 * c1) / 3])
            dist = ((blk[:, None, :] - pal[None, :, :]) ** 2).sum(axis=2)
            sse = float(dist.min(axis=1).sum())
            if best is None or sse < best[0]:
                best = (sse, v0, v1, np.argmin(dist, axis=1))
        _, v0, v1, idx = best
        bits = 0
        for i, ix in enumerate(idx):
            bits |= int(ix) << (2 * i)
        out += struct.pack('<HHI', v0, v1, bits)
    return bytes(out)


# --------------------------------------------------------------------- main

def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('obj', help='the model, Wavefront OBJ')
    ap.add_argument('--template', required=True,
                    help='donor part .skin.xbx from the game files')
    ap.add_argument('--out', required=True, help='where to write the .skin.xbx')
    ap.add_argument('--bone', type=int, default=1,
                    help='bone for faces outside a bone_<id> group (default 1)')
    ap.add_argument('--scale', type=float, default=1.0)
    ap.add_argument('--offset', default='0,0,0', help='x,y,z added after scale')
    ap.add_argument('--no-flip-uv', action='store_true',
                    help='keep OBJ v as-is (default flips it to image space)')
    ap.add_argument('--template-tex', help='donor .tex.xbx for --texture')
    ap.add_argument('--texture', help='PNG to bake into texture slot 0')
    ap.add_argument('--out-tex', help='where to write the baked .tex.xbx')
    args = ap.parse_args(argv)

    offset = tuple(float(x) for x in args.offset.split(','))
    verts, tris = read_obj(args.obj, args.bone, args.scale, offset,
                           not args.no_flip_uv)
    template = open(args.template, 'rb').read()
    skin = write_skin(template, verts, tris)
    open(args.out, 'wb').write(skin)
    ys = [v[0][1] for v in verts]
    print('%s: %d verts, %d tris, y %.1f..%.1f, %d bytes'
          % (args.out, len(verts), len(tris), min(ys), max(ys), len(skin)))

    if args.texture:
        if not args.template_tex or not args.out_tex:
            ap.error('--texture needs --template-tex and --out-tex')
        tex = bake_texture(args.template_tex, args.texture)
        open(args.out_tex, 'wb').write(tex)
        print('%s: texture baked, %d bytes' % (args.out_tex, len(tex)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
