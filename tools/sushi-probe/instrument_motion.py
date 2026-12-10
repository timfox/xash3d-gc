"""Stable pose IDs shared by both mesh exporters and the 15 Hz motion bank."""
from collections import defaultdict
import math
import struct


def instrument_clips(archive):
    clips = defaultdict(list)
    for line in archive.read("Objects/animusic.ini").decode("latin1").splitlines():
        fields = line.split()
        if len(fields) == 4 and fields[2].endswith(".so2") and "ball" not in fields[2].lower():
            clips[fields[2]].append(fields[3])
    # The monorail has many separately placed instances of one mesh.
    return sorted((name, values[0]) for name, values in clips.items() if len(values) == 1)


def pack_tracks(tracks):
    """Store u16 indices into a dictionary of 16-sample XYZ blocks."""
    blocks = {}
    table = bytearray()
    for track in tracks:
        for start in range(0, len(track), 16):
            group = track[start:start + 16]
            group += [group[-1]] * (16 - len(group))
            block = b"".join(struct.pack(f">{len(point)}h", *point) for point in group)
            index = blocks.setdefault(block, len(blocks))
            table.extend(struct.pack(">H", index))
    return table + b"".join(blocks)


def bone_tracks(archive):
    """Read timed matrix, translation-only and quaternion SOA bone tracks."""
    result = {}
    clips = instrument_clips(archive)
    for line in archive.read("Objects/animusic.ini").decode("latin1").splitlines():
        fields = line.split()
        if len(fields) == 4 and fields[2] == "MonoRail-00.so2":
            clips.append((fields[3], fields[3]))
    for name, clip in clips:
        data = archive.read("Objects/" + clip)
        bones = struct.unpack_from("<I", data, 68)[0]
        offset = 76
        tracks = []
        for _ in range(bones):
            count, kind, _ = struct.unpack_from("<III", data, offset)
            if kind not in (2, 4, 5):
                raise ValueError(f"unexpected bone track in {clip}")
            offset += 12
            end = offset + count * {2: 52, 4: 16, 5: 32}[kind]
            tracks.append((kind, memoryview(data)[offset:end]))
            offset = end
        result[name] = tracks
    return result


def bone_ids(tracks):
    ids = {}
    index = 1
    for name, bones in tracks.items():
        ids[name] = index
        index += len(bones)
    ids["MonoRail-00.so2"] = ids["MonoRail-00-S.sa2"]
    return ids


def rotation_quat(row):
    # ATI serializes the three basis vectors consecutively (matrix columns).
    m = [[row[j*3+i] for j in range(3)] for i in range(3)]
    trace = sum(m[i][i] for i in range(3))
    if trace > 0:
        w = math.sqrt(1 + trace) / 2
        return ((m[2][1]-m[1][2])/(4*w), (m[0][2]-m[2][0])/(4*w),
                (m[1][0]-m[0][1])/(4*w), w)
    i = max(range(3), key=lambda j: m[j][j])
    j, k = (i+1)%3, (i+2)%3
    q = [0.0]*4
    q[i] = math.sqrt(1+m[i][i]-m[j][j]-m[k][k])/2
    q[j] = (m[j][i]+m[i][j])/(4*q[i])
    q[k] = (m[k][i]+m[i][k])/(4*q[i])
    q[3] = (m[k][j]-m[j][k])/(4*q[i])
    return q


def reduce_keys(keys):
    # Keep the source keys needed to reconstruct translation within 1/4 unit
    # and quaternion components within 1/1024. Evaluate every omitted key.
    import numpy as np
    a = np.asarray([(tick, *v) for tick, v in keys], dtype=np.float64)
    tolerance = np.array([8, 8, 8, 16, 16, 16, 16])
    keep = {0, len(keys)-1}
    spans = [(0, len(keys)-1)]
    while spans:
        first, last = spans.pop()
        if last <= first + 1:
            continue
        interior = a[first+1:last]
        duration = a[last, 0] - a[first, 0]
        if duration <= 0:
            continue
        u = (interior[:, :1] - a[first, 0]) / duration
        estimate = a[first, 1:] + u*(a[last, 1:]-a[first, 1:])
        errors = np.max(np.abs(estimate-interior[:, 1:])/tolerance, axis=1)
        i = int(np.argmax(errors))
        if errors[i] > 1:
            split = first + i + 1
            keep.add(split)
            spans.extend(((first, split), (split, last)))
    return [keys[i] for i in sorted(keep)]


def transform_keys(kind, bone):
    if kind == 4:
        # Three padded basis rows precede the timed translations.
        rows = struct.iter_unpack("<4f", bone)
        basis = [v for _ in range(3) for v in next(rows)[1:]]
        quat = rotation_quat(basis)
        for dt, x, y, z in rows:
            yield dt, quat, (x, y, z)
    else:
        for row in struct.iter_unpack("<8f" if kind == 5 else "<13f", bone):
            quat = row[1:5] if kind == 5 else rotation_quat(row[1:10])
            yield row[0], quat, row[-3:]


def bone_bank(tracks):
    directory = bytearray()
    body = bytearray()
    for bones in tracks.values():
        for kind, bone in bones:
            keys = []
            elapsed = 0.0
            for dt, rotation, translation in transform_keys(kind, bone):
                value = tuple(round(v*32) for v in translation) + tuple(
                    round(v*16384) for v in rotation)
                if keys and sum(a*b for a,b in zip(value[3:], keys[-1][1][3:])) < 0:
                    value = value[:3] + tuple(-v for v in value[3:])
                key = (round(elapsed*240), value)
                elapsed += dt
                if len(keys) >= 2 and keys[-2][1] == keys[-1][1] == value:
                    keys[-1] = key
                else:
                    keys.append(key)
            keys = reduce_keys(keys)
            directory.extend(struct.pack(">II", len(body), len(keys)))
            for tick, value in keys:
                body.extend(struct.pack(">H7h", tick, *value))
    rails = [v for k,v in tracks.items() if k.endswith(".sa2")]
    if not rails or any(len(v) != len(rails[0]) for v in rails):
        raise ValueError("inconsistent monorail bone counts")
    return struct.pack(">III", len(directory)//8, len(rails), len(rails[0])) + directory + body


def rigid_parts(geom, base):
    """Split triangles by the first (sole weighted) skin index."""
    if not base:
        yield base or 0, geom
        return
    groups = defaultdict(list)
    indices = geom["indices"]
    blend = geom.get("bones")
    draws = geom.get("bone_draws") or [(0, len(indices), {})]
    for first, stop, palette in draws:
        if first % 3 or stop % 3 or stop > len(indices):
            raise ValueError("invalid indexed skin draw range")
        for i in range(first, stop, 3):
            triangle = indices[i:i+3]
            slots = [blend[j] for j in triangle] if blend else [0]
            slot = max(slots, key=slots.count)
            groups[palette.get(slot, slot)].extend(triangle)
    for bone, indices in groups.items():
        used = sorted(set(indices))
        remap = {old: new for new, old in enumerate(used)}
        part = {k: [geom[k][j] for j in used] if geom.get(k) else None
                for k in ("positions", "normals", "uvs")}
        part["indices"] = [remap[j] for j in indices]
        yield base + bone, part
