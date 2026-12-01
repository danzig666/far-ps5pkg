#!/usr/bin/env python3
# pkgdump: prints the structure of a PS5 nwonly package (\x7FFIH) as "name = value" lines, so two
# packages (e.g. one from Sony's publishing tool and one from ps5img) can be compared with diff.
#
#   python pkgdump.py <package.pkg> [--inner <inner_image.bin>]
#
# Covers the FIH header, the CNT header and entry table, the outer PFS (superblock, signed inodes,
# directory tree) and naps_pkg_layout.dat. --inner adds the inner PPR-PFS from a decoded inner image
# (krakencheck -inner writes one). Hashes are shortened to 16 hex digits.
#
# SPDX-License-Identifier: GPL-3.0-or-later
import hashlib
import struct
import sys


def h16(b):
    return hashlib.sha256(b).hexdigest()[:16]


def le(fmt, d, o):
    return struct.unpack_from('<' + fmt, d, o)[0]


def be(fmt, d, o):
    return struct.unpack_from('>' + fmt, d, o)[0]


out = []


def p(k, v):
    out.append('%s = %s' % (k, v))


def dump_words(prefix, d, start, end, endian):
    for o in range(start, end, 4):
        w = d[o:o + 4]
        if w != b'\0\0\0\0':
            v = struct.unpack('<I' if endian == 'le' else '>I', w)[0]
            p('%s.%04x' % (prefix, o), '%08x' % v)


def dump_fih(d):
    p('file.size', hex(len(d)))
    dump_words('fih', d, 0, 0x100, 'le')
    rest = d[0x100:0x10000]
    p('fih.tail_nonzero', sum(1 for b in rest if b))


def dump_cnt(d):
    cnt = le('Q', d, 0x58)
    c = d[cnt:]
    p('cnt.offset', hex(cnt))
    dump_words('cnt', c, 0, 0x1000, 'be')
    n = be('I', c, 0x10)
    tab = be('I', c, 0x18)
    names = b''
    ents = []
    for k in range(n):
        e = struct.unpack_from('>IIIIII', c, tab + k * 32)
        ents.append(e)
        if e[0] == 0x200:
            names = c[e[4]:e[4] + e[5]]
    for k, (eid, noff, f1, f2, off, size) in enumerate(ents):
        name = ''
        if noff and names:
            z = names.find(b'\0', noff)
            name = names[noff:z].decode('latin1')
        p('cnt.entry[%02d]' % k, 'id=%04x name=%s f1=%08x f2=%08x off=%#x size=%#x sha=%s' %
          (eid, name, f1, f2, off, size, h16(c[off:off + size])))
    return cnt


def inode_s32(d, o):
    mode, nlink, flags = le('H', d, o), le('H', d, o + 2), le('I', d, o + 4)
    size, size2 = le('q', d, o + 8), le('q', d, o + 0x10)
    times = [le('q', d, o + 0x18 + 8 * i) for i in range(4)]
    nsec = [le('I', d, o + 0x38 + 4 * i) for i in range(4)]
    uid, gid = le('I', d, o + 0x48), le('I', d, o + 0x4c)
    unk = (le('Q', d, o + 0x50), le('Q', d, o + 0x58))
    blocks = le('I', d, o + 0x60)
    ptr = []
    for k in range(17):
        q = o + 0x64 + k * 36
        ptr.append((d[q:q + 32], le('i', d, q + 32)))
    return dict(mode=mode, nlink=nlink, flags=flags, size=size, size2=size2, times=times, nsec=nsec,
                uid=uid, gid=gid, unk=unk, blocks=blocks, ptr=ptr)


def dump_outer(d):
    base = 0x10000
    sbabs = le('Q', d, 0x20)
    sb = d[sbabs:sbabs + 0x10000]
    bs = le('I', sb, 0x20)
    p('outer.sb.offset_in_image', hex(sbabs - base))
    for o, name, f in [(0, 'version', 'Q'), (8, 'magic', 'Q'), (0x10, 'id', 'Q'), (0x18, 'fmode', 'I'),
                       (0x1c, 'mode', 'H'), (0x20, 'bsize', 'I'), (0x24, 'nbackup', 'I'), (0x28, 'nblock', 'q'),
                       (0x30, 'ninodes', 'q'), (0x38, 'ndblock', 'q'), (0x40, 'ninodeblocks', 'q'),
                       (0x48, 'w48', 'Q'), (0x368, 'w368', 'I'), (0x36c, 'w36c', 'I')]:
        p('outer.sb.' + name, hex(le(f, sb, o)))
    p('outer.sb.seed', sb[0x370:0x380].hex())
    p('outer.sb.inodeblocksig', h16(sb[0x50:0x360]))
    itab = le('q', sb, 0xd8)
    p('outer.sb.inode_table_block', itab)
    dump_words('outer.sb', sb, 0x380, 0x400, 'le')
    p('outer.sb.tail_nonzero', sum(1 for b in sb[0x400:] if b))
    nin = le('q', sb, 0x30)
    isz = 0x2c8
    per = bs // isz
    inodes = []
    for i in range(nin):
        o = base + (itab + i // per) * bs + (i % per) * isz
        inodes.append(inode_s32(d, o))
    for i, ino in enumerate(inodes):
        p('outer.inode[%d]' % i, 'mode=%04x nlink=%d flags=%x size=%#x size2=%#x blocks=%d uid=%d gid=%d unk=%x,%x' % (
            ino['mode'], ino['nlink'], ino['flags'], ino['size'], ino['size2'], ino['blocks'], ino['uid'], ino['gid'],
            *ino['unk']))
        p('outer.inode[%d].times' % i, ' '.join(str(t) for t in ino['times'] + ino['nsec']))
        used = [(k, b) for k, (hm, b) in enumerate(ino['ptr']) if b not in (0, -1) or hm != b'\0' * 32]
        p('outer.inode[%d].ptr' % i, ' '.join('%d:%d/%s' % (k, b, ino['ptr'][k][0].hex()[:8]) for k, b in used))

    def blocks_of(ino):
        bl = [b for hm, b in ino['ptr'][:12] if b > 0 or (b == 0 and ino['blocks'] > 0)]
        if ino['blocks'] > 12:
            ib = ino['ptr'][12][1]
            q = base + ib * bs
            for k in range(min(ino['blocks'] - 12, bs // 36)):
                bl.append(le('i', d, q + k * 36 + 32))
        return bl[:ino['blocks']] if ino['blocks'] else bl[:1]

    def dirents(ino):
        res = []
        for blk in blocks_of(ino):
            q = base + blk * bs
            e = q
            while e < q + bs:
                i, t, nl, es = le('I', d, e), le('i', d, e + 4), le('i', d, e + 8), le('i', d, e + 12)
                if es == 0:
                    break
                res.append((d[e + 16:e + 16 + nl].decode('latin1'), i, t, es))
                e += es
        return res

    def walk(i, path, depth):
        for name, ci, t, es in dirents(inodes[i]):
            p('outer.dirent %s/%s' % (path, name), 'ino=%d type=%d entsize=%d' % (ci, t, es))
            if t == 3 and depth < 8:
                walk(ci, path + '/' + name, depth + 1)

    walk(0, '', 0)
    files = {}

    def collect(i, path):
        for name, ci, t, es in dirents(inodes[i]):
            if t == 3:
                collect(ci, path + '/' + name)
            elif t == 2:
                files[path + '/' + name] = ci

    collect(0, '')
    for path, ci in sorted(files.items()):
        bl = blocks_of(inodes[ci])
        p('outer.file %s' % path, 'ino=%d blocks=%s..%s count=%d' % (ci, bl[0] if bl else '-', bl[-1] if bl else '-', len(bl)))
    return files, inodes, blocks_of, bs, base


def file_bytes(d, files, inodes, blocks_of, bs, base, path):
    ino = inodes[files[path]]
    data = b''.join(d[base + b * bs:base + (b + 1) * bs] for b in blocks_of(ino))
    return data[:ino['size']]


def dump_naps(lay):
    p('naps.size', hex(len(lay)))
    w0, w1 = le('Q', lay, 0), le('Q', lay, 8)
    nfiles = (w0 & 0xffffff) + 1
    nshuf = (w0 >> 28) & 0xf
    nub = (w0 >> 32) & 0x7fffff
    nouter = w1 & 0xffffff
    ncb = ((w1 >> 24) & 0xffffff) + 2
    p('naps.w0', '%016x' % w0)
    p('naps.w1', '%016x' % w1)
    p('naps.counts', 'files=%d comp=%d keys=%d shuffle=%d ublocks=%d outer=%d cblocks=%d' % (
        nfiles, (w0 >> 24) & 3, ((w0 >> 26) & 3) + 1, nshuf, nub, nouter, ncb))
    at = 16
    for k in range(nouter):
        p('naps.outer_digest[%d]' % k, lay[at + 8 * k:at + 8 * k + 8].hex())
    at += nouter * 8
    for k in range(nshuf):
        p('naps.shuffle[%d]' % k, lay[at + 8 * k:at + 8 * k + 8].hex())
    at += nshuf * 8
    for k in range(nfiles):
        r = lay[at + 6 * k:at + 6 * k + 6]
        p('naps.fidx[%d]' % k, 'off=%#x type=%02x' % (int.from_bytes(r[:5], 'little'), r[5]))
    at += nfiles * 6
    nu2c = (nub + 8) >> 3
    for k in range(nu2c):
        r = lay[at + 10 * k:at + 10 * k + 10]
        p('naps.u2c[%d]' % k, 'base=%d deltas=%s' % (int.from_bytes(r[:3], 'little'), r[3:].hex()))
    at += nu2c * 10
    at = (at + 7) & ~7
    for k in range(ncb):
        r = int.from_bytes(lay[at + 9 * k:at + 9 * k + 9], 'little')
        bits = lambda lo, n: (r >> lo) & ((1 << n) - 1)
        if bits(18, 1):
            p('naps.cb[%d]' % k, 'RUN cend=%#x tweak=%d key=%d coff256k=%d' % (bits(0, 18), bits(20, 28), bits(48, 2), bits(50, 22)))
        else:
            p('naps.cb[%d]' % k, 'cstart=%#x term=%d uoff=%#x clen_even-1=%#x even=%d odd=%d kde=%d shuf=%d raw=%018x' % (
                bits(0, 18), bits(19, 1), bits(20, 18), bits(38, 17), bits(55, 3), bits(58, 3), bits(61, 6), bits(68, 4), r))
    at += ncb * 9
    p('naps.trailing', '%d bytes %s' % (len(lay) - at, lay[at:].hex()[:64]))


def dump_inner(img):
    p('inner.size', hex(len(img)))
    # the PPR-PFS superblock is at a 64 KiB boundary near the end (metadata is the last NAPS file)
    for o in range(len(img) - 0x10000, -1, -0x10000):
        if le('Q', img, o + 8) == 20130315 and le('Q', img, o) in (1, 2):
            break
    else:
        p('inner.sb', 'not found')
        return
    sb = img[o:o + 0x10000]
    p('inner.sb.offset', hex(o))
    for so, name, f in [(0, 'version', 'Q'), (0x10, 'id', 'Q'), (0x18, 'fmode', 'I'), (0x1c, 'mode', 'H'),
                        (0x20, 'bsize', 'I'), (0x24, 'nbackup', 'I'), (0x28, 'nblock', 'q'), (0x30, 'ninodes', 'q'),
                        (0x38, 'ndblock', 'q'), (0x40, 'ninodeblocks', 'q'), (0x48, 'w48', 'Q')]:
        p('inner.sb.' + name, hex(le(f, sb, so)))
    dump_words('inner.sb', sb, 0x50, 0x400, 'le')
    p('inner.sb.tail_nonzero', sum(1 for b in sb[0x400:] if b))
    bs = le('I', sb, 0x20)
    nin = le('q', sb, 0x30)
    itab = le('q', sb, 0xd8)
    inodes = []
    for i in range(nin):
        q = itab * bs + i * 0xa8
        inodes.append(dict(mode=le('H', img, q), nlink=le('H', img, q + 2), flags=le('I', img, q + 4),
                           size=le('q', img, q + 8), size2=le('q', img, q + 0x10), off=le('q', img, q + 0x60),
                           times=[le('q', img, q + 0x18 + 8 * k) for k in range(4)],
                           nsec=[le('I', img, q + 0x38 + 4 * k) for k in range(4)],
                           rest=img[q + 0x40:q + 0x60].hex() + '|' + img[q + 0x68:q + 0xa8].hex()))
    for i, n in enumerate(inodes):
        p('inner.inode[%d]' % i, 'mode=%04x nlink=%d flags=%x size=%#x size2=%#x off=%#x rest=%s' % (
            n['mode'], n['nlink'], n['flags'], n['size'], n['size2'], n['off'], n['rest'].rstrip('0|') or '0'))
        p('inner.inode[%d].times' % i, ' '.join(str(t) for t in n['times'] + n['nsec']))

    def dirents(n):
        res, e, end = [], n['off'], n['off'] + n['size']
        while e < end:
            ci, t, nl, es = le('I', img, e), le('i', img, e + 4), le('i', img, e + 8), le('i', img, e + 12)
            if es == 0:
                break
            res.append((img[e + 16:e + 16 + nl].decode('latin1'), ci, t, es))
            e += es
        return res

    def walk(i, path, depth):
        for name, ci, t, es in dirents(inodes[i]):
            n = inodes[ci]
            p('inner.dirent %s/%s' % (path, name), 'ino=%d type=%d entsize=%d off=%#x size=%#x' % (ci, t, es, n['off'], n['size']))
            if t == 3 and name not in ('.', '..') and depth < 12:
                walk(ci, path + '/' + name, depth + 1)

    walk(0, '', 0)


def main():
    path = sys.argv[1]
    d = open(path, 'rb').read()
    dump_fih(d)
    dump_cnt(d)
    files, inodes, blocks_of, bs, base = dump_outer(d)
    for f in files:
        if f.endswith('naps_pkg_layout.dat'):
            dump_naps(file_bytes(d, files, inodes, blocks_of, bs, base, f))
    if '--inner' in sys.argv:
        dump_inner(open(sys.argv[sys.argv.index('--inner') + 1], 'rb').read())
    print('\n'.join(out))


if __name__ == '__main__':
    main()
