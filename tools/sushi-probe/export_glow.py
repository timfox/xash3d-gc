"""Pack the marimba's timed SOLGlow properties by instrument pose ID."""
import struct
import zipfile

from export_room import ROOT, SUSHI
from instrument_motion import bone_ids, bone_tracks, instrument_clips


def main():
    keys = bytearray()
    with zipfile.ZipFile(SUSHI) as archive:
        poses = bone_ids(bone_tracks(archive))
        channels = {}
        for mesh, clip in instrument_clips(archive):
            data = archive.read('Objects/' + clip)
            prop = data.find(b'SOLGlow' + bytes(57))
            if prop < 0:
                continue
            count, = struct.unpack_from('<I', data, prop + 80)
            channels[poses[mesh]] = (len(keys), count)
            elapsed = 0.0
            for index in range(count):
                dt, level = struct.unpack_from('<ff', data, prop + 88 + index*20)
                if not 0 <= level <= 1.001 or (dt < 0 and index+1 < count):
                    raise ValueError(f'invalid SOLGlow key in {clip}')
                keys.extend(struct.pack('>HBB', round(elapsed*240), round(min(1, level)*255), 0))
                elapsed += dt
    directory = b''.join(struct.pack('>II', *channels.get(i, (0, 0)))
                         for i in range(max(channels)+1))
    output = struct.pack('>I', len(directory)//8) + directory + keys
    (ROOT/'demos/mesh-frame/data/glow.bin').write_bytes(output)
    print(f'{len(channels)} SOLGlow tracks, {len(keys)//4} keys')


if __name__ == '__main__':
    main()
