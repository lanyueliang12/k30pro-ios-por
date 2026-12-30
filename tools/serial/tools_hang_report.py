#!/usr/bin/env python3
"""Summarise a K30 Pro Metal/Turnip hang from a captured serial log.

Usage:  python3 tools_hang_report.py <log-file>

It prints, for the hung submission:
  * the hung fence and DRAWMARK value,
  * the reconstructed IB2 stream statistics (draws, markers, CP blocks),
  * the matching command buffer (by draw-count sequence) and the label/pipeline
    of the draw the GPU stopped on,
  * the render pass descriptor logged by the metal2vulkan frontend
    (HAKIOS_METAL_LOG_PASS / uidiag lines), if present,
  * the last Turnip "rp <gmem|sysmem> ..." decisions seen in the log.
Everything is best effort: missing sections are reported, not fatal.
"""
import re
import sys
from collections import defaultdict

OP_NAMES = {
    0x12: "CP_WAIT_MEM_WRITES", 0x13: "CP_WAIT_FOR_ME", 0x26: "CP_WAIT_FOR_IDLE",
    0x2c: "CP_BLIT", 0x38: "CP_DRAW_INDX_OFFSET", 0x3d: "CP_MEM_WRITE",
    0x43: "CP_SET_DRAW_STATE", 0x46: "CP_EVENT_WRITE", 0x47: "CP_COND_REG_EXEC",
    0x5c: "CP_CONTEXT_REG_BUNCH", 0x6d: "CP_REG_WRITE", 0x39: "CP_REG_TEST",
}


def read_lines(path):
    with open(path, 'rb') as f:
        return f.read().decode('utf-8', 'replace').splitlines()


def hung_fence(lines):
    for l in lines:
        m = re.search(r'STATES for fence=(\d+)', l)
        if m:
            return int(m.group(1))
    for l in lines:
        m = re.search(r'DIAG\s+fence=(\d+) count=', l)
    return None


def diag_fence_list(lines):
    return sorted({int(m.group(1)) for l in lines
                   for m in [re.search(r'DIAG\s+fence=(\d+) count=', l)] if m})


def ib_list(lines, fence):
    out = []
    for l in lines:
        m = re.search(r'DIAG\s+IB fence=%d seg=(\d+) off=(\S+) -> (0x[0-9a-f]+)\+(\d+) dwords' % fence, l)
        if m:
            out.append((int(m.group(1)), int(m.group(3), 16), int(m.group(4)), int(m.group(2), 16)))
    return out


def stream_for(lines, fence, iova, seg):
    chunks = {}
    pat = re.compile(r'DIAG\s+IBW fence=%d seg=%d iova=0x%x off=(0x[0-9a-f]+|0) w=(.*)$'
                     % (fence, seg, iova))
    for l in lines:
        m = pat.search(l)
        if not m:
            continue
        off = 0 if m.group(1) == '0' else int(m.group(1), 16)
        try:
            words = [int(x, 16) for x in m.group(2).rstrip().rstrip(',').split(',')]
        except ValueError:
            continue
        chunks.setdefault(off, words)
    if not chunks:
        return None
    # A missing serial line is a gap, not a run of zero-valued GPU commands.
    buf = []
    for off, words in sorted(chunks.items()):
        if off > len(buf):
            break
        buf.extend(words[len(buf) - off:])
    return buf


def decode(buf):
    operands_needed = {0x38: 3, 0x3d: 3, 0x47: 2}
    q, draws, marks, conds, ops = 0, [], [], [], defaultdict(int)
    while q < len(buf):
        h = buf[q]
        kind = h & 0xF0000000
        if kind == 0x70000000:
            op = (h >> 16) & 0x7f
            cnt = h & 0x3fff
            # Never read operands past the packet boundary or a cut-off dump.
            if q + cnt >= len(buf) or cnt < operands_needed.get(op, 0):
                break
            ops[op] += 1
            if op == 0x38:
                draws.append((len(draws) + 1, q, buf[q + 3]))
            elif op == 0x3d:
                marks.append((q, buf[q + 3]))
            elif op == 0x47:
                conds.append((q, buf[q + 1], buf[q + 2]))
            q += cnt + 1
        elif kind == 0x40000000:
            q += (h & 0x7f) + 1
        elif kind == 0x00000000:
            q += ((h >> 16) & 0x3fff) + 1
        elif kind == 0xC0000000:
            q += ((h >> 16) & 0x3fff) + 1
        elif h == 2:
            q += 1
        else:
            break
    return draws, marks, conds, ops, q == len(buf)


def draworder(lines):
    orders, pipes = {}, {}
    for l in lines:
        m = re.search(r'draworder cb (\d+)\b', l)
        if m:
            orders.setdefault(int(m.group(1)), []).append(l)
        m = re.search(r'drawpipe cb (\d+) p(\d+) ptr=(0x[0-9a-f]+) (.*)$', l)
        if m:
            pipes.setdefault(int(m.group(1)), {})[int(m.group(2))] = (m.group(3), m.group(4))
    seqs = {}
    for cb, ls in orders.items():
        ents = re.findall(r'(\d+):([^\s]+?)\((\d+)\)', ' '.join(ls))
        seqs[cb] = (ents, [int(c) for _, _, c in ents])
    return seqs, pipes


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    lines = read_lines(sys.argv[1])
    fence = hung_fence(lines)
    print('log lines:', len(lines))
    print('DIAG fences in ring:', len(diag_fence_list(lines)),
          'range', (diag_fence_list(lines) or [None])[0], '-', (diag_fence_list(lines) or [None])[-1])
    if fence is None:
        print('no "STATES for fence=" in the log: did the GPU hang and dump?')
        return 0
    print('hung fence:', fence)

    m = re.search(r'DIAG\s+DRAWMARK=(\d+)', '\n'.join(lines))
    drawmark = int(m.group(1)) if m else None
    print('DRAWMARK:', drawmark)

    ibs = ib_list(lines, fence)
    print('nested IBs:', [(hex(i), d, 'seg%d' % s) for s, i, d, _ in ibs])
    if not ibs:
        return 0
    seg, iova, dwords, _ = sorted(ibs, key=lambda t: t[2])[-1]
    buf = stream_for(lines, fence, iova, seg)
    if buf is None:
        print('no IBW chunks for that IB')
        return 0
    draws, marks, conds, ops, decoded = decode(buf)
    complete = decoded and len(buf) == dwords
    if not complete:
        print('incomplete IB stream: %d of %d dwords captured; skipping CB match' %
              (len(buf), dwords))
    print('stream: %d dwords, %d draws, %d markers, %d CP_MEM_WRITE' % (len(buf), len(draws), len(marks), ops.get(0x3d, 0)))
    print('cond blocks:', [(q, hex(c), d) for q, c, d in conds])
    print('ops:', {hex(k): v for k, v in sorted(ops.items())})
    if marks:
        print('markers at:', marks[:12])

    seqs, pipes = draworder(lines)
    seq = [d[2] for d in draws]
    match = [cb for cb, (_, cs) in seqs.items() if cs == seq] if complete else []
    print('matching CBs by draw counts:', match[-3:])
    if match and drawmark:
        cb = match[-1]
        ents = seqs[cb][0]
        idx = drawmark - 1
        if 0 <= idx < len(ents):
            num, name, cnt = ents[idx]
            vid = int(name.split('#')[1]) if '#' in name else 0
            ptr, info = pipes.get(cb, {}).get(vid, ('?', ''))
            print('draw the GPU stopped on: cb %d #%s %s (%s indices) pipeline %s' %
                  (cb, num, name.split('#')[0], cnt, ptr))
            if info:
                print('  ', info[:220])
        if 1 <= idx < len(ents):
            num, name, cnt = ents[idx - 1]
            vid = int(name.split('#')[1]) if '#' in name else 0
            ptr = pipes.get(cb, {}).get(vid, ('?',))[0]
            print('previous draw: #%s %s (%s) pipeline %s' % (num, name.split('#')[0], cnt, ptr))

    passes = [l for l in lines if 'metal2vulkan:' in l and re.search(r'\bpass cb=', l)]
    if passes:
        print('metal pass descriptors (last 6):')
        for l in passes[-6:]:
            print('  ', l[l.find('pass cb='):][:240])
    else:
        print('no "pass cb=" lines (HAKIOS_METAL_LOG_PASS not set in that image)')

    rps = [l for l in lines if ' rp ' in l and ('gmem' in l or 'sysmem' in l)]
    if rps:
        print('turnip rp decisions (last 6):')
        for l in rps[-6:]:
            i = l.find('rp ')
            print('  ', l[i:][:260])
    else:
        print('no turnip "rp ..." lines (image without the rp diagnostic)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
