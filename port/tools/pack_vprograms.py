#!/usr/bin/env python3
"""The RSX's vertex programs in one file (vprograms.bin, USRDIR), from tools/hlsl_to_cg_vertex.py's output compiled by
cgcomp -v. The same shape as programs.bin (tools/pack_programs.py), magic "SMGVPRG1":
    "SMGVPRG1", u32 count, u32 reserved
    count entries of 40 bytes, sorted by id: u64 id, u32 offset, u32 size, u8 layout[24]
    the compiled programs (rsxVertexProgram as cgcomp writes it), each at a 16-byte boundary
layout: the varyings the program writes, (field, slot) pairs as programs.bin's, the clip position's copy as field 0
(pos) when there is a free slot for it; 0xFF after the last. A pixel program whose pairs are all among these reads what
this program writes.

    pack_vprograms.py <vcg folder> <out vprograms.bin>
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


def strip(blob):
    """The program's header, its constants and its microcode. Without relative addressing cgc gives registers only to
    the rc[] rows a program reads, packed, and its literals among them: each entry keeps its register (index), a literal
    its value (is_internal 1), a row of rc[] its row number in values[0] (as a u32). The names (13 KB) go."""
    magic, pad, regs, attrs, consts, insns, attr_off, const_off, ucode_off, in_mask, out_mask, const_start, insn_start = \
        struct.unpack_from('>HHHHHHIIIIIHH', blob, 0)
    kept = []
    for i in range(consts):
        entry = blob[const_off + i * 28: const_off + (i + 1) * 28]
        name_off, index, typ, is_internal, count, _ = struct.unpack_from('>IIBBBB', entry, 0)
        if index == 0xffffffff:
            continue
        if is_internal:
            kept.append(struct.pack('>IIBBBB', 0, index, typ, 1, count, 0) + entry[12:28])
            continue
        end = blob.index(b'\0', name_off)
        name = blob[name_off:end].decode()
        if not (name.startswith('rc[') and name.endswith(']')):
            raise SystemExit('a constant of another name: %s' % name)
        kept.append(struct.pack('>IIBBBBIIII', 0, index, typ, 0, count, 0, int(name[3:-1]), 0, 0, 0))
    table = b''.join(kept)
    new_const_off = 48
    new_ucode_off = (new_const_off + len(table) + 15) & ~15
    ucode = blob[ucode_off:ucode_off + insns * 16]
    header = struct.pack('>HHHHHHIIIIIHH', magic, pad, regs, 0, len(kept), insns, 0, new_const_off, new_ucode_off, in_mask,
                         out_mask, const_start, insn_start)
    out = header + b'\0' * (48 - len(header)) + table
    return out + b'\0' * (new_ucode_off - len(out)) + ucode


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
    for line in open(os.path.join(src, 'vlayouts.tsv')):
        name, pos_slot, layout = line.rstrip('\n').split('\t')
        path = os.path.join(src, name + '.vpo')
        if not os.path.exists(path):
            continue
        pairs = []
        if int(pos_slot) >= 0:
            pairs += [0, int(pos_slot)]
        for item in layout.split():
            field, sem = item.split(':')
            pairs += [FIELDS[field], slot_of(sem)]
        if len(pairs) > 24:
            raise SystemExit('%s: more than twelve varyings' % name)
        entries.append((int(name[1:], 16), bytes(pairs) + b'\xff' * (24 - len(pairs)), strip(open(path, 'rb').read())))
    aliases = add_aliases(entries, sys.argv[3] if len(sys.argv) > 3 else None, 'v')
    entries.sort()
    header = struct.pack('>8sII', b'SMGVPRG1', len(entries), 0)
    at = len(header) + 40 * len(entries)
    table, blobs = [], []
    for pid, layout, blob in entries:
        at = (at + 15) & ~15
        table.append(struct.pack('>QII', pid, at, len(blob)) + layout)
        blobs.append((at, blob))
        at += len(blob)
    data = bytearray(header + b''.join(table))
    for offset, blob in blobs:
        data += b'\0' * (offset - len(data)) + blob
    open(out, 'wb').write(data)
    print('%d vertex programs (%d of them aliases), %d bytes' % (len(entries), aliases, len(data)))


if __name__ == '__main__':
    main()
