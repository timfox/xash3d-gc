"""Retile the ATI ball cube maps and their blur mip levels for GX."""
import struct
import zipfile

import numpy as np

import sushi_probe as sp
from export_room import ROOT, SUSHI


def normal_lookup(cube, mip):
    size = 32
    edge = 128 >> mip
    plane = (np.arange(size) + .5)*2/size - 1
    nx, ny = np.meshgrid(plane, -plane)
    nz = np.sqrt(np.maximum(0, 1-nx*nx-ny*ny))
    direction = np.stack([2*nx*nz, 2*ny*nz, 2*nz*nz-1], axis=-1)
    axis = np.abs(direction).argmax(axis=2)
    major = np.take_along_axis(direction, axis[..., None], axis=2)[..., 0]
    face = 2*axis + (major < 0)
    x, y, z = direction.transpose(2, 0, 1)
    u = np.choose(face, [-z, z, x, x, x, -x])
    v = np.choose(face, [-y, -y, z, -z, -y, -y])
    ix, iy = [np.clip(((c/abs(major)+1)*edge/2).astype(int), 0, edge-1) for c in (u, v)]
    offset = sum((128 >> i)**2 for i in range(mip))
    bgra = np.frombuffer(cube, np.uint8).reshape(6, -1, 4)[face, offset + iy*edge + ix]
    # A reflection mip changes RGB detail. Keep the opacity profile shared
    # so switching mips cannot make the capsule change diameter mid-flight.
    facing = .18*nz + .82*nz**32
    argb = np.stack([np.rint(255*facing).astype(np.uint8), bgra[..., 2], bgra[..., 1], bgra[..., 0]], axis=2)
    tiles = argb.reshape(8, 4, 8, 4, 4).transpose(0, 2, 1, 3, 4)
    return tiles.reshape(-1, 16, 2, 2).transpose(0, 2, 1, 3).tobytes()


def main():
    textures, cubes, balls = {}, {}, []
    with zipfile.ZipFile(SUSHI) as archive:
        for line in archive.read("Objects/animusic.ini").decode("latin1").splitlines():
            fields = line.split()
            if len(fields) < 4 or "Ball" not in fields[2]:
                continue
            name = fields[2]
            if name not in textures:
                reader = sp.Reader(archive.read("Objects/"+name))
                reader.magic(sp.SOL_MAGIC_BYTES, sp.SOL_MAGIC)
                reader.magic(sp.MATERIAL_BYTES, sp.MATERIAL_BANNER)
                records = reader.records(reader.u32(), sp.TEXTURE_RECORD)
                rec = records[0]
                w, h = struct.unpack_from("<HH", rec, 0x1d0)
                cube = reader.bytes(sp.u32(rec, sp.TEXEL_BYTES_AT))
                key = rec[:180].split(bytes(1), 1)[0]
                if (w, h, rec[0x1d4]) != (128, 128, 6):
                    raise ValueError(f"Unsupported ball cube map in {name}")
                if cube:
                    if len(cube) != 524280:
                        raise ValueError(f"Truncated cube map in {name}")
                    cubes[key] = cube
                textures[name] = key
            balls.append(textures[name])
    slots = {key: i for i, key in enumerate(cubes)}
    data = bytearray(struct.pack(">II", len(balls), len(cubes)) + bytes(slots[key] for key in balls))
    data.extend(bytes(-len(data)%32))
    for cube in cubes.values():
        for mip in (0, 2, 4):
            data.extend(normal_lookup(cube, mip))
    (ROOT/"demos/mesh-frame/data/ball_env.bin").write_bytes(data)
    print(f"{len(cubes)} ball cube maps for {len(balls)} instances")


if __name__ == "__main__":
    main()
