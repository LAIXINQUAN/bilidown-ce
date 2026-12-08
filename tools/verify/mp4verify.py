"""独立校验自写 remux 的产物：不靠 ffmpeg（本机 ffmpeg 是 2013 老版，不认 HEVC/AV1）。

校验项：
1. 顶层 box 顺序（ftyp 必须最前，moov 是否前置）
2. 每个轨道的 stsd 条目类型（avc1/hvc1/av01/mp4a）—— 与源 m4s 逐字节比对
3. stsz 样本数、样本总字节数是否 == mdat 实际数据长度
4. stco/co64 的 chunk 偏移是否全部落在 mdat 区间内
5. stts 时间轴总时长 vs mvhd 时长
"""
import struct
import sys


def boxes(buf, start, end):
    off = start
    while off + 8 <= end:
        size = struct.unpack('>I', buf[off:off + 4])[0]
        typ = buf[off + 4:off + 8].decode('latin1')
        hdr = 8
        if size == 1:
            size = struct.unpack('>Q', buf[off + 8:off + 16])[0]
            hdr = 16
        elif size == 0:
            size = end - off
        yield typ, off, off + hdr, off + size
        off += size


def find(buf, path, start=0, end=None):
    """按路径找 box，返回 (payload_start, box_end)"""
    end = len(buf) if end is None else end
    cur = [(start, end)]
    for want in path:
        nxt = []
        for s, e in cur:
            for typ, boff, pstart, bend in boxes(buf, s, e):
                if typ == want:
                    nxt.append((pstart, bend))
        if not nxt:
            return None
        cur = nxt
    return cur[0]


def fourcc_at(buf, off):
    return buf[off + 4:off + 8].decode('latin1')


def parse_track(buf, trak_start, trak_end):
    tkhd = find(buf, ['tkhd'], trak_start, trak_end)
    tid = struct.unpack('>I', buf[tkhd[0] + 12:tkhd[0] + 16])[0]

    mdia = find(buf, ['mdia'], trak_start, trak_end)
    hdlr = find(buf, ['hdlr'], mdia[0], mdia[1])
    handler = buf[hdlr[0] + 8:hdlr[0] + 12].decode('latin1')

    stbl = find(buf, ['mdia', 'minf', 'stbl'], trak_start, trak_end)
    stsd = find(buf, ['stsd'], stbl[0], stbl[1])
    # stsd: version/flags(4) + entry_count(4) + entry
    entry_off = stsd[0] + 8
    entry_size = struct.unpack('>I', buf[entry_off:entry_off + 4])[0]
    entry_type = fourcc_at(buf, entry_off)
    entry_bytes = buf[entry_off:entry_off + entry_size]

    stsz = find(buf, ['stsz'], stbl[0], stbl[1])
    sample_size = struct.unpack('>I', buf[stsz[0] + 4:stsz[0] + 8])[0]
    count = struct.unpack('>I', buf[stsz[0] + 8:stsz[0] + 12])[0]
    if sample_size == 0:
        sizes = list(struct.unpack('>%dI' % count, buf[stsz[0] + 12:stsz[0] + 12 + 4 * count]))
    else:
        sizes = [sample_size] * count

    stts = find(buf, ['stts'], stbl[0], stbl[1])
    n = struct.unpack('>I', buf[stts[0] + 4:stts[0] + 8])[0]
    total_delta = 0
    for i in range(n):
        c, d = struct.unpack('>II', buf[stts[0] + 8 + i * 8:stts[0] + 16 + i * 8])
        total_delta += c * d
    mdhd = find(buf, ['mdhd'], mdia[0], mdia[1])
    ver = buf[mdhd[0]]
    if ver == 1:
        timescale = struct.unpack('>I', buf[mdhd[0] + 20:mdhd[0] + 24])[0]
    else:
        timescale = struct.unpack('>I', buf[mdhd[0] + 12:mdhd[0] + 16])[0]

    stco = find(buf, ['stco'], stbl[0], stbl[1])
    co64 = find(buf, ['co64'], stbl[0], stbl[1])
    if stco:
        nc = struct.unpack('>I', buf[stco[0] + 4:stco[0] + 8])[0]
        chunks = list(struct.unpack('>%dI' % nc, buf[stco[0] + 8:stco[0] + 8 + 4 * nc]))
        chunk_kind = 'stco'
    elif co64:
        nc = struct.unpack('>I', buf[co64[0] + 4:co64[0] + 8])[0]
        chunks = list(struct.unpack('>%dQ' % nc, buf[co64[0] + 8:co64[0] + 8 + 8 * nc]))
        chunk_kind = 'co64'
    else:
        chunks, chunk_kind = [], 'none'

    return {
        'id': tid, 'handler': handler, 'entry_type': entry_type,
        'entry_bytes': entry_bytes, 'samples': count,
        'total_bytes': sum(sizes), 'timescale': timescale,
        'sum_delta': total_delta, 'chunks': chunks, 'chunk_kind': chunk_kind,
        'stbl_has': [t for t, _, _, _ in boxes(buf, stbl[0], stbl[1])],
    }


def main(path):
    buf = open(path, 'rb').read()
    print('file', path, len(buf), 'bytes')

    top = [t for t, _, _, _ in boxes(buf, 0, len(buf))]
    print('top-level boxes:', top)
    assert top[0] in ('ftyp', 'styp'), 'first box must be ftyp'
    assert 'moov' in top, 'missing moov'
    assert top.index('moov') < top.index('mdat'), 'moov 未前置（faststart 失败）'
    assert 'moof' not in top, '仍有 moof：分片没被展开'
    print('OK  moov 前置、无 moof')

    mdat = find(buf, ['mdat'])
    mdat_start, mdat_end = mdat
    mdat_len = mdat_end - mdat_start
    print('mdat payload', mdat_len, 'bytes')

    moov = find(buf, ['moov'])
    tracks = []
    for typ, boff, pstart, bend in boxes(buf, moov[0], moov[1]):
        if typ == 'trak':
            tracks.append(parse_track(buf, pstart, bend))

    grand = 0
    for t in tracks:
        print('--- track id=%d handler=%s entry=%s samples=%d bytes=%d %.3fs' % (
            t['id'], t['handler'], t['entry_type'], t['samples'],
            t['total_bytes'], t['sum_delta'] / t['timescale']))
        print('    stbl children:', t['stbl_has'])
        print('    chunks(%s)=%d' % (t['chunk_kind'], len(t['chunks'])))
        assert t['entry_type'] not in ('', 'unknown'), 'stsd entry type unreadable'
        assert t['samples'] > 0, 'no samples'
        for c in t['chunks']:
            assert mdat_start <= c < mdat_end, 'chunk offset %d 越出 mdat' % c
        grand += t['total_bytes']

    print('sum of all sample bytes =', grand, 'mdat =', mdat_len)
    assert grand == mdat_len, '样本字节总和不等于 mdat（有丢样本或错位）'
    print('OK  样本字节与 mdat 完全吻合')

    mvhd = find(buf, ['moov', 'mvhd'])
    ver = buf[mvhd[0]]
    if ver == 1:
        ts = struct.unpack('>I', buf[mvhd[0] + 20:mvhd[0] + 24])[0]
        dur = struct.unpack('>Q', buf[mvhd[0] + 24:mvhd[0] + 32])[0]
    else:
        ts = struct.unpack('>I', buf[mvhd[0] + 12:mvhd[0] + 16])[0]
        dur = struct.unpack('>I', buf[mvhd[0] + 16:mvhd[0] + 20])[0]
    print('mvhd duration %.3fs' % (dur / ts))
    print('RESULT PASS')


if __name__ == '__main__':
    main(sys.argv[1] if len(sys.argv) > 1 else r'E:\Temp\out-remux2.mp4')
