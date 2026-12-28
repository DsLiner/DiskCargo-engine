#!/usr/bin/env python3
"""Marks a volume for a disk check, as Windows does when it finds something
wrong with it ("needs to be repaired", chkdsk): sets the dirty flag in $Volume
and in its copy in $MFTMirr.
For a volume image without a partition table.
Usage: mark_dirty.py IMAGE"""
import struct, sys

VOLUME, VOLUME_INFORMATION, DIRTY = 3, 0x70, 1
with open(sys.argv[1], 'r+b') as f:
    boot = f.read(512)
    sector, = struct.unpack_from('<H', boot, 11)
    cluster = boot[13] * sector
    mft, mirror = struct.unpack_from('<QQ', boot, 48)
    size, = struct.unpack_from('<b', boot, 64)
    size = 1 << -size if size < 0 else size * cluster     # of one MFT record
    record = mft * cluster + VOLUME * size
    f.seek(record)
    rec = f.read(size)
    assert rec[:4] == b'FILE'
    at, = struct.unpack_from('<H', rec, 20)
    while struct.unpack_from('<I', rec, at)[0] != VOLUME_INFORMATION:
        assert struct.unpack_from('<I', rec, at)[0] < VOLUME_INFORMATION
        at += struct.unpack_from('<I', rec, at + 4)[0]
    flags = at + struct.unpack_from('<H', rec, at + 20)[0] + 10
    assert flags % sector < sector - 2                    # not among the sector's check bytes
    for at in record, mirror * cluster + VOLUME * size:
        f.seek(at + flags)
        f.write(struct.pack('<H', struct.unpack_from('<H', rec, flags)[0] | DIRTY))
