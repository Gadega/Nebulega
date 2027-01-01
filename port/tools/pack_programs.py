#!/usr/bin/env python3
"""The RSX's pixel programs in one file (programs.bin, USRDIR), from tools/hlsl_to_cg.py's output compiled by cgcomp.

    pack_programs.py <cg folder> <out programs.bin>

Big-endian, like the console:
    "SMGPROG1", u32 count, u32 reserved
    count entries of 40 bytes, sorted by id: u64 id, u32 offset, u32 size, u8 layout[24]
    the compiled programs (rsxFragmentProgram as cgcomp writes it), each at a 16-byte boundary

layout: up to twelve (field, slot) pairs, 0xFF after the last. field: 0 pos, 1 color, 2 color1, 3-10 uv0-uv7, 11 lit_eye,
12 lit_nrm, 13 lit_light (render.h RVarying). slot: 0-7 TEXCOORD0-7, 8 COLOR0, 9 COLOR1.
"""
import os
import struct
import sys

FIELDS = {'pos': 0, 'color': 1, 'color1': 2, 'lit_eye': 11, 'lit_nrm': 12, 'lit_light': 13}
FIELDS.update({'uv%d' % i: 3 + i for i in range(8)})


def slot_of(sem):
    if sem.startswith('TEXCOORD'):
        return int(sem[8:])
    return {'COLOR0': 8, 'COLOR1': 9}[sem]


def add_aliases(entries, table_path, kind):
    """Nebula's table.tsv maps every program id the game asks for to the program that compiles the same: an id whose
    text deduplicated to another's has no file of its own (78 pixel and 7 vertex programs; the Honeyhive waterfall's
    75dce3f7cdb920d0 runs p007ac9d323cbedf9). Each such id gets the entry of the program it names."""
    if not table_path or not os.path.exists(table_path):
        return 0
    have = {pid: (layout, blob) for pid, layout, blob in entries}
    added = 0
    for line in open(table_path):
        parts = line.rstrip('\n').split('\t')
        if len(parts) != 3 or parts[0] != kind:
            continue
        pid, target = int(parts[1], 16), int(parts[2][1:], 16)
        if pid not in have and target in have:
            entries.append((pid,) + have[target])
            have[pid] = have[target]
            added += 1
    return added


def main():
    src, out = sys.argv[1], sys.argv[2]
    entries = []
    for line in open(os.path.join(src, 'layouts.tsv')):
        name, _, layout = line.rstrip('\n').partition('\t')
        pairs = []
        for item in layout.split():
            field, sem, _comps = item.split(':')
            if field == 'unused':
                continue
            pairs += [FIELDS[field], slot_of(sem)]
        if len(pairs) > 24:
            raise SystemExit('%s: more than twelve varyings' % name)
        blob = open(os.path.join(src, name + '.fpo'), 'rb').read()
        entries.append((int(name[1:], 16), bytes(pairs) + b"\xff" * (24 - len(pairs)), blob))
    aliases = add_aliases(entries, sys.argv[3] if len(sys.argv) > 3 else None, 'p')
    entries.sort()
    header = struct.pack('>8sII', b'SMGPROG1', len(entries), 0)
    at = len(header) + 40 * len(entries)
    table, blobs = [], []
    placed = {}  # identical programs (the aliases among them) share one copy
    for pid, layout, blob in entries:
        if blob in placed:
            table.append(struct.pack('>QII', pid, placed[blob], len(blob)) + layout)
            continue
        at = (at + 15) & ~15
        table.append(struct.pack('>QII', pid, at, len(blob)) + layout)
        blobs.append((at, blob))
        placed[blob] = at
        at += len(blob)
    data = bytearray(header + b''.join(table))
    for offset, blob in blobs:
        data += b'\0' * (offset - len(data)) + blob
    open(out, 'wb').write(data)
    print('%d programs (%d of them aliases), %d bytes' % (len(entries), aliases, len(data)))


if __name__ == '__main__':
    main()
