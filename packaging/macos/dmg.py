"""Build the ad-hoc installer. The release signer creates its own image."""

import hashlib
from pathlib import Path
import struct
import subprocess
import sys


def normalize_volume(path):
    # TN1150, HFSPlusVolumeHeader and Catalog File. Only handle the fresh,
    # unpartitioned, non-journaled HFS+ volume we just asked hdiutil to make.
    data = bytearray(path.read_bytes())

    def u16(offset):
        return struct.unpack_from(">H", data, offset)[0]

    def u32(offset):
        return struct.unpack_from(">I", data, offset)[0]

    primary = 1024
    block_size = u32(primary + 40)
    # The last sector can fall outside the final complete allocation block.
    # TN1150 places the alternate header 1024 bytes from the volume end.
    headers = (primary, len(data) - 1024)
    epoch = struct.pack(">I", 2082844800)  # Unix epoch in seconds since 1904
    for header in headers:
        if data[header:header + 4] != b"H+\x00\x04" or u32(header + 4) & 0x2000:
            raise ValueError("expected a non-journaled HFS+ volume")
        data[header + 16:header + 32] = epoch * 2 + bytes(4) + epoch
        data[header + 104:header + 112] = bytes(8)  # volume ID in finderInfo

    # The catalog fork starts at byte 272. Its first extent must cover the
    # whole tree so that leaf node numbers map directly to byte offsets.
    fork = primary + 272
    if u32(fork + 20) != u32(fork + 12):
        raise ValueError("fragmented HFS+ catalog")
    catalog = u32(fork + 16) * block_size
    node_size = u16(catalog + 32)
    leaf = u32(catalog + 24)
    while leaf:
        node = catalog + leaf * node_size
        if data[node + 8] != 0xFF:  # kBTLeafNode
            raise ValueError("expected an HFS+ catalog leaf")
        count = u16(node + 10)
        # A node split may leave old records (including dates) in free space.
        table = node + node_size - 2 * (count + 1)
        free = node + u16(table)
        if not node + 14 <= free <= table:
            raise ValueError("invalid HFS+ catalog free space")
        data[free:table] = bytes(table - free)
        for i in range(count):
            # Record offsets grow backwards from the end of the node.
            key = node + u16(node + node_size - 2 * (i + 1))
            record = key + 2 + u16(key)
            if u16(record) in (1, 2):  # folder or file, skip thread records
                data[record + 12:record + 28] = epoch * 4
                data[record + 32:record + 40] = bytes(8)  # uid, gid
                data[record + 68:record + 72] = bytes(4)  # dateAdded
        leaf = u32(node)

    identity = hashlib.sha256(data).digest()
    for header in headers:
        data[header + 104:header + 112] = identity[:8]
    path.write_bytes(data)
    return identity


def make_dmg(stage, output):
    raw = stage.parent / "volume.dmg"
    subprocess.run(["hdiutil", "create", "-quiet", "-fs", "HFS+", "-layout", "NONE",
                    "-format", "UDRW", "-volname", "PinShot", "-srcfolder", stage, raw], check=True)
    identity = normalize_volume(raw)
    subprocess.run(["hdiutil", "convert", raw, "-quiet", "-format", "UDZO",
                    "-imagekey", "zlib-level=9", "-o", output], check=True)

    # convert computes the checksums but chooses a random UDIF segment ID.
    # This field in the trailer is outside the checksummed data and block map.
    with output.open("r+b") as dmg:
        dmg.seek(-512, 2)
        if dmg.read(8) != b"koly\x00\x00\x00\x04":
            raise ValueError("expected a UDIF v4 trailer")
        dmg.seek(-512 + 64, 2)
        dmg.write(identity[:16])


if __name__ == "__main__":
    make_dmg(Path(sys.argv[1]), Path(sys.argv[2]))
