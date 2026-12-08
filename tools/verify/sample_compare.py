"""终极验证：自写 remux 是否真的「只搬字节、不重新编码」。

方法：把源分片 m4s 里所有样本按 trun 顺序拼成一个 blob，
把产物 mp4 里所有样本按 stco/stsc/stsz 顺序拼成另一个 blob，
两者逐字节相同 ⇒ 每个样本都没被动过一个字节。

同时检查每个 HEVC 样本开头的 4 字节长度前缀是否落在样本内部
（写错了就会出现 0 长度或超界，那是最典型的 remux bug）。
"""
import hashlib
import struct
import sys


def iter_boxes(buf, start, end):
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
        if size < hdr:
            break
        yield typ, off, off + hdr, off + size
        off += size


def kids(buf, start, end, want):
    return [(p, e) for t, _, p, e in iter_boxes(buf, start, end) if t == want]


def path_box(buf, start, end, chain):
    cur = [(start, end)]
    for want in chain:
        nxt = []
        for s, e in cur:
            nxt.extend(kids(buf, s, e, want))
        if not nxt:
            return None
        cur = nxt
    return cur[0]


# ---------------------------------------------------------------- 源分片 m4s
def fmp4_samples(buf):
    """按出现顺序返回 {track_id: [sample bytes, ...]}，来自所有 moof/trun。"""
    out = {}
    moofs = []
    for typ, boff, pstart, bend in iter_boxes(buf, 0, len(buf)):
        if typ == 'moof':
            # 记 box 起点、载荷起点、box 终点三样：
            # default-base-is-moof 的基准是 **box 本身**，不是载荷；
            # 而遍历子 box 必须从载荷起点开始。
            moofs.append((boff, pstart, bend))

    for mbox, ms, me in moofs:
        prev_end = None
        for ts, te in kids(buf, ms, me, 'traf'):
            tfhd = kids(buf, ts, te, 'tfhd')
            if not tfhd:
                continue
            tfhd_s, tfhd_e = tfhd[0]
            flags = struct.unpack('>I', buf[tfhd_s:tfhd_s + 4])[0] & 0xFFFFFF
            tid = struct.unpack('>I', buf[tfhd_s + 4:tfhd_s + 8])[0]
            out.setdefault(tid, [])

            p = tfhd_s + 8
            base_data_offset = None
            if flags & 0x000001:                     # base-data-offset-present
                base_data_offset = struct.unpack('>Q', buf[p:p + 8])[0]
                p += 8
            if flags & 0x000002:                     # sample-description-index
                p += 4
            if flags & 0x000008:                     # default-sample-duration
                p += 4
            default_size = None
            if flags & 0x000010:                     # default-sample-size
                default_size = struct.unpack('>I', buf[p:p + 4])[0]
                p += 4
            if flags & 0x000020:                     # default-sample-flags
                p += 4

            # base-data-offset 缺省时：第一个 traf 以 moof 起点为基准，
            # 后续 traf 以上一个 traf 的数据结束位置为基准。
            if base_data_offset is not None:
                base = base_data_offset
            elif prev_end is None:
                base = mbox                       # default-base-is-moof：moof box 起点
            else:
                base = prev_end

            for tr_s, tr_e in kids(buf, ts, te, 'trun'):
                tr_flags = struct.unpack('>I', buf[tr_s:tr_s + 4])[0] & 0xFFFFFF
                count = struct.unpack('>I', buf[tr_s + 4:tr_s + 8])[0]

                p = tr_s + 8
                data_offset = None
                if tr_flags & 0x000001:
                    data_offset = struct.unpack('>i', buf[p:p + 4])[0]
                    p += 4
                if tr_flags & 0x000004:
                    p += 4                            # first-sample-flags

                sizes = []
                for i in range(count):
                    if tr_flags & 0x000100:
                        p += 4
                    if tr_flags & 0x000200:
                        sizes.append(struct.unpack('>I', buf[p:p + 4])[0])
                        p += 4
                    elif default_size is not None:
                        sizes.append(default_size)
                    else:
                        raise RuntimeError('trun 无 sample_size 且无默认值')
                    if tr_flags & 0x000400:
                        p += 4
                    if tr_flags & 0x000800:
                        p += 4

                cur = base if data_offset is None else base + data_offset
                for s in sizes:
                    out[tid].append(buf[cur:cur + s])
                    cur += s
                prev_end = cur
    return out


# ---------------------------------------------------------------- 产物 mp4
def mp4_samples(buf):
    moov = path_box(buf, 0, len(buf), ['moov'])
    if moov is None:
        raise RuntimeError('no moov')

    result = {}
    for tr_s, tr_e in kids(buf, moov[0], moov[1], 'trak'):
        tkhd = path_box(buf, tr_s, tr_e, ['tkhd'])
        tid = struct.unpack('>I', buf[tkhd[0] + 12:tkhd[0] + 16])[0]
        stbl = path_box(buf, tr_s, tr_e, ['mdia', 'minf', 'stbl'])

        stsz = path_box(buf, stbl[0], stbl[1], ['stsz'])
        const_size = struct.unpack('>I', buf[stsz[0] + 4:stsz[0] + 8])[0]
        count = struct.unpack('>I', buf[stsz[0] + 8:stsz[0] + 12])[0]
        if const_size == 0:
            sizes = list(struct.unpack('>%dI' % count, buf[stsz[0] + 12:stsz[0] + 12 + 4 * count]))
        else:
            sizes = [const_size] * count

        stsc = path_box(buf, stbl[0], stbl[1], ['stsc'])
        n = struct.unpack('>I', buf[stsc[0] + 4:stsc[0] + 8])[0]
        stsc_entries = []
        for i in range(n):
            base = stsc[0] + 8 + i * 12
            first_chunk, per_chunk, sdi = struct.unpack('>III', buf[base:base + 12])
            stsc_entries.append((first_chunk, per_chunk))

        stco = path_box(buf, stbl[0], stbl[1], ['stco'])
        co64 = path_box(buf, stbl[0], stbl[1], ['co64'])
        if stco:
            nc = struct.unpack('>I', buf[stco[0] + 4:stco[0] + 8])[0]
            chunks = list(struct.unpack('>%dI' % nc, buf[stco[0] + 8:stco[0] + 8 + 4 * nc]))
        elif co64:
            nc = struct.unpack('>I', buf[co64[0] + 4:co64[0] + 8])[0]
            chunks = list(struct.unpack('>%dQ' % nc, buf[co64[0] + 8:co64[0] + 8 + 8 * nc]))
        else:
            raise RuntimeError('no stco/co64')

        # 每个 chunk 的样本数：取 stsc 里 first_chunk <= idx+1 的最后一条
        per_chunk = []
        for ci in range(1, len(chunks) + 1):
            val = 1
            for fc, n2 in stsc_entries:
                if fc <= ci:
                    val = n2
            per_chunk.append(val)

        samples = []
        si = 0
        for ci, base in enumerate(chunks):
            cur = base
            for _ in range(per_chunk[ci]):
                if si >= len(sizes):
                    break
                s = sizes[si]
                samples.append(buf[cur:cur + s])
                cur += s
                si += 1
        result[tid] = samples
    return result


def main(video_m4s, audio_m4s, out_mp4):
    print('=== 源分片 ===')
    vsrc = fmp4_samples(open(video_m4s, 'rb').read())
    asrc = fmp4_samples(open(audio_m4s, 'rb').read()) if audio_m4s != '-' else {}
    for tid, sm in vsrc.items():
        tot = sum(len(x) for x in sm)
        print('  video track %d: %d samples, %d bytes' % (tid, len(sm), tot))
    for tid, sm in asrc.items():
        tot = sum(len(x) for x in sm)
        print('  audio track %d: %d samples, %d bytes' % (tid, len(sm), tot))

    print('=== 产物 ===')
    buf = open(out_mp4, 'rb').read()
    dst = mp4_samples(buf)
    for tid, sm in dst.items():
        tot = sum(len(x) for x in sm)
        print('  track %d: %d samples, %d bytes' % (tid, len(sm), tot))

    # 按顺序配对：源里第一个轨是视频，第二个是音频（B 站固定）
    src_list = [vsrc[k] for k in sorted(vsrc)] + [asrc[k] for k in sorted(asrc)]
    dst_list = [dst[k] for k in sorted(dst)]
    print('=== 逐字节比对 ===')
    assert len(src_list) == len(dst_list), '轨道数不一致 %d vs %d' % (len(src_list), len(dst_list))

    ok = True
    for ti, (a, b) in enumerate(zip(src_list, dst_list)):
        if len(a) != len(b):
            print('  track %d: 样本数不一致 %d vs %d' % (ti, len(a), len(b)))
            ok = False
            continue
        diff = 0
        for i, (x, y) in enumerate(zip(a, b)):
            if x != y:
                diff += 1
                if diff <= 3:
                    print('  track %d sample %d 不同: %d vs %d bytes' % (ti, i, len(x), len(y)))
        ha = hashlib.sha256(b''.join(a)).hexdigest()
        hb = hashlib.sha256(b''.join(b)).hexdigest()
        print('  track %d: %d samples, sha %s %s' % (
            ti, len(a), ha[:16], 'MATCH' if ha == hb else 'DIFF'))
        if diff:
            print('  track %d: %d 个样本不同' % (ti, diff))
            ok = False

    # HEVC 样本内部长度前缀自检（只在视频轨）
    print('=== 长度前缀自检 ===')
    bad = 0
    for i, s in enumerate(src_list[0][:2000]):
        if len(s) < 4:
            bad += 1
            continue
        l = struct.unpack('>I', s[0:4])[0]
        if l == 0 or l > len(s) - 4:
            bad += 1
            if bad <= 3:
                print('  sample %d: 前缀 %d 不合理 (样本 %d 字节)' % (i, l, len(s)))
    print('  前 2000 个样本中前缀异常: %d' % bad)
    if bad:
        ok = False

    print('RESULT', 'PASS' if ok else 'FAIL')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main(sys.argv[1], sys.argv[2], sys.argv[3]))
