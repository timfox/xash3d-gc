"""Project the opening pipe bank onto its steel backdrop from the front lamp."""
import struct
import zipfile

import numpy as np
from PIL import Image, ImageDraw, ImageFilter

from export_room import ROOT, SUSHI
from scene_read import read_scene


def gx_rgba8(rgb, alpha=255):
    """Store each 4x4 tile as an AR plane followed by a GB plane."""
    height, width = rgb.shape[:2]
    rgba = np.empty((height, width, 4), dtype=np.uint8)
    rgba[:, :, 0] = alpha
    rgba[:, :, 1:] = np.clip(rgb, 0, 255)
    tiles = rgba.reshape(height//4, 4, width//4, 4, 4).transpose(0, 2, 1, 3, 4)
    tiles = tiles.reshape(-1, 16, 2, 2).transpose(0, 2, 1, 3)
    return tiles.tobytes()


def back_wall_masks(scene, instruments):
    # Two independent light silhouettes occupy intensity and alpha in one
    # GX IA8 map. Positions map directly to the rear steel wall in world XY.
    width, height, supersample = 256, 128, 3
    masks = []
    for lamp in (5, 3, 1):
        light = np.array(scene.lights[lamp].position())
        canvas = Image.new("L", (width*supersample, height*supersample))
        draw = ImageDraw.Draw(canvas)
        def project(xyz, idx):
            tri = np.asarray(idx, dtype=int).reshape(-1, 3)
            z = xyz[tri, 2]
            tri = tri[(z.min(1) > -47) & (z.max(1) < light[2]-1)]
            if not len(tri):
                return
            delta = xyz-light
            t = (-48-light[2])/np.minimum(delta[:, 2:3], -1)
            xy = light[:2]+t*delta[:, :2]
            uv = (xy-[-312, 8])*[width/392, height/226]*supersample
            poly = uv[tri]
            visible = ((poly.max(1)>=0) & (poly.min(1)<canvas.size)).all(1)
            for polygon in poly[visible]:
                draw.polygon(polygon.ravel().tolist(), fill=255)

        for group in scene.groups:
            for draw_id, _, vb, start, count in group.items:
                item = scene.draws[draw_id]
                if item.geometry() not in (1, 2, 3) or item.texture(0) == 11:
                    continue
                geometry = scene.geometry[item.geometry()].chunk
                stream = geometry.streams[0]
                ib = stream.index_buffer_of(vb)
                if ib is None:
                    continue
                raw = stream.buffers[0][vb][1]
                xyz = np.ndarray((len(raw)//stream.stride(), 3), '<f4',
                                 buffer=raw, strides=(stream.stride(), 4))
                idx = geometry.indices[ib][start:start+count//3*3]
                project(xyz, idx)
        for xyz, idx in instruments:
            project(xyz, idx)
        mask = np.asarray(canvas.filter(ImageFilter.GaussianBlur(1.5)).resize(
            (width, height), Image.Resampling.LANCZOS))
        yy, xx = np.mgrid[:height, :width]
        ray = np.stack([-312+(xx+.5)*392/width-light[0],
                        8+(yy+.5)*226/height-light[1],
                        np.full_like(xx, -48-light[2], dtype=float)], axis=-1)
        direction = struct.unpack_from("<3f", scene.lights[lamp].raw, 0x9f)
        cone = struct.unpack_from("<f", scene.lights[lamp].raw, 0x57)[0]
        cutoff = np.cos(np.deg2rad(cone))
        cosine = (ray @ direction)/np.linalg.norm(ray, axis=-1)
        incident = np.clip((cosine-cutoff)/(1-cutoff), 0, 1)
        blocked = np.rint(mask * incident).astype(np.uint8)
        if lamp == 1:
            visible = incident * (1 - mask / 255)
            gold = gx_rgba8(np.rint(visible[:, :, None] * [20, 9, 8]), blocked)
        else:
            masks.append(blocked)
    # IA8 is stored as alpha then intensity in each 4x4 GX tile.
    paired = np.stack(masks[::-1], axis=-1).reshape(height//4,4,width//4,4,2).transpose(0,2,1,3,4).tobytes()
    return paired, gold


def percussion_depth(scene):
    """Nearest static metal from the drum lamp, in the runtime depth-map layout."""
    width, height = 256, 128
    lamp = np.asarray(scene.lights[3].position())
    polys, depths = [], []
    for gi in (1, 2, 4):
        geo = scene.geometry[gi].chunk
        stream = geo.streams[0]
        for vb, (_, raw) in enumerate(stream.buffers[0]):
            ib = stream.index_buffer_of(vb)
            if ib is None:
                continue
            xyz = np.ndarray((len(raw)//stream.stride(), 3), '<f4', buffer=raw,
                             strides=(stream.stride(), 4))
            tri = np.asarray(geo.indices[ib], dtype=int).reshape(-1, 3)
            dz = lamp[2]-xyz[:, 2]
            uv = ((xyz[:, :2]-lamp[:2])/np.maximum(dz[:, None], 1)+[.60,1.14])*[width/.80,height/.60]
            poly = uv[tri]
            visible = (dz[tri].min(1)>1) & (poly.max(1)>=0).all(1) & (poly.min(1)<[width,height]).all(1)
            polys.append(poly[visible])
            # Use the farthest point of a face to avoid self-shadowing a long tube.
            depths.append(np.clip(xyz[tri[visible],2].min(1)+64,0,255).astype(np.uint8))
    polys, depths = np.concatenate(polys), np.concatenate(depths)
    canvas = Image.new("L", (width,height))
    draw = ImageDraw.Draw(canvas)
    for i in np.argsort(depths):
        draw.polygon(polys[i].ravel().tolist(), fill=int(depths[i]))
    depth = np.array(canvas)
    depth[[0,-1],:] = 0
    depth[:,[0,-1]] = 0
    return depth.reshape(height//4,4,width//8,8).transpose(0,2,1,3).tobytes()


def main():
    with zipfile.ZipFile(SUSHI) as archive:
        scene = read_scene(archive.read("Scenes/Animusic.ati"))
        from sushi_probe import parse_object
        instruments = []
        for name in archive.namelist():
            if not name.endswith(".so2") or not name.startswith(
                ("Objects/DrumCycle-", "Objects/Cym-", "Objects/BD-", "Objects/Tom-", "Objects/Triple-")
            ):
                continue
            for mesh in parse_object(archive.read(name), keep_geom=True)["meshes"]:
                geom = mesh["geom"]
                if geom and "shadow" not in mesh["shader"].lower():
                    instruments.append((np.asarray(geom["positions"]), geom["indices"]))
    lx, ly, lz = scene.lights[5].position()
    # Aim at the movie's pool center on the back wall. A homography gives
    # the same coordinates for a caster and the point it shadows.
    wall_z = -48
    k = (lz-wall_z)/230
    sx, sy = (-202-lx)/(lz-wall_z), (26-ly)/(lz-wall_z)
    projection = np.array([[k, 0, k*sx-.5, -k*lx+(.5-k*sx)*lz],
                           [0, k, k*sy-.5, -k*ly+(.5-k*sy)*lz],
                           [0, 0, -1, lz]])
    size = 128
    resolution = size*4
    occlusion = Image.new("L", (resolution, resolution))
    draw = ImageDraw.Draw(occlusion)
    geometry = scene.geometry[1].chunk
    stream = geometry.streams[0]
    for vb, (_, raw) in enumerate(stream.buffers[0]):
        points = np.ndarray((len(raw)//stream.stride(), 3), '<f4', buffer=raw,
                            strides=(stream.stride(), 4))
        indices = geometry.indices[stream.index_buffer_of(vb)]
        triangles = np.array(indices[:len(indices)//3*3]).reshape(-1, 3)
        # Only include casters between this receiver and the light.
        depth = points[:, 2][triangles]
        triangles = triangles[(depth.min(1) > wall_z+.5) & (depth.max(1) < lz-1)]
        tex = points @ projection[:, :3].T + projection[:, 3]
        uv = tex[:, :2] / np.maximum(tex[:, 2:], 1) * resolution
        for tri in uv[triangles]:
            if tri.max(0).min() < 0 or tri.min(0).max() >= resolution:
                continue
            draw.polygon(tri.flatten().tolist(), fill=255)
    occlusion = occlusion.filter(ImageFilter.GaussianBlur(1.7))
    mask = np.asarray(occlusion.resize((size, size), Image.Resampling.LANCZOS))/255
    coords = (np.arange(size)+.5)*2/size-1
    radius = np.hypot(coords[None, :], coords[:, None])
    edge = np.clip((.54-radius)/.19, 0, 1)
    edge = edge*edge*(3-2*edge)
    surround = np.clip((1-radius)/.26, 0, 1)
    color = np.array([112, 98, 32])
    base = 128 - surround[:, :, None]*np.array([40, 31, 9])
    beam = (surround*edge)[:, :, None]*color
    data = projection.astype('>f4').tobytes().ljust(64, b'\0')
    data += gx_rgba8(base+beam)
    # Wall-only incident light. Keep the penumbra in the spare alpha plane.
    falloff = np.interp(radius, [0,.35,.46,.56,.70,.90,1], [1,1,.82,.32,.25,.12,0])
    wall_light = np.rint(255*falloff*(1-.34*mask))
    data += gx_rgba8(base+beam*(1-.80*mask[:, :, None]), wall_light)
    wall_masks, gold_wall = back_wall_masks(scene, instruments)
    data += wall_masks
    data += percussion_depth(scene)
    data += gold_wall
    (ROOT/'demos/mesh-frame/data/front_pool.bin').write_bytes(data)


if __name__ == "__main__":
    main()
