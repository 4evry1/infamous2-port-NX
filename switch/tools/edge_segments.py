"""Estimate Edge segment reuse in one directory of job 223 recordings.

Compare the descriptor fields used before and after the mesh-store change in
SamiEnazi/infamous2-port 5d5757e (edge223_lists_native.c, seg_key and seg_crc).
Use the recorded GET payloads on every observation. These are repeat candidates
in sequence order, not validated draws, cache hits at runtime, or a timing model.
No addresses, filenames, guest data or content hashes are printed.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct

# engine/runtime/spu/spu_jobrec.c, v1 little-endian standalone jobs.
HEADER = struct.Struct('<8s12I2Q6I2Q8I')
EVENT = struct.Struct('<BBH6I')
STATE = 2432
REGISTERS = 128 * 16
LOCAL_STORE = 256 * 1024
EVENT_START = HEADER.size + STATE + REGISTERS + LOCAL_STORE
MAX_FILE = 16 * 1024 * 1024
MAX_EVENTS = 65536
MAX_JOBS = 65536
MAX_SEGMENTS = 500000
DMA, GET = 4, 0x40


def job_header(path):
    if path.is_symlink() or not path.is_file():
        raise ValueError('expected a regular recording')
    with path.open('rb') as f:
        header = f.read(HEADER.size)
    if len(header) != HEADER.size:
        raise ValueError('truncated recording')
    h = HEADER.unpack(header)
    if h[:7] != (b'PS3JREC1', 1, HEADER.size, STATE, EVENT.size, 223, 0xe2a0) or h[-8]:
        raise ValueError('expected standalone v1 Edge job')
    return h


def recorded_reads(path, header):
    if path.is_symlink() or not path.is_file():
        raise ValueError('recording replaced')
    with path.open('rb') as f:
        data = f.read(MAX_FILE+1)
    if not HEADER.size <= len(data) <= MAX_FILE:
        raise ValueError('invalid recording size')
    if HEADER.unpack_from(data) != header:
        raise ValueError('recording header changed')
    count, size, lines = header[10:13]
    if count > MAX_EVENTS:
        raise ValueError('too many events')
    start = EVENT_START + EVENT.size * count
    if (start + size + STATE + REGISTERS + 20*lines + 4 != len(data)
            or data[-4:] != b'JEND' or lines > LOCAL_STORE//16):
        raise ValueError('invalid recording boundaries')
    reads = []
    cursor = 0
    for offset in range(EVENT_START, start, EVENT.size):
        kind, stream, op, lsa, addr, n, rc, length, pos = EVENT.unpack_from(data, offset)
        # jr_push appends bytes for every event type, including interrupt traffic.
        if pos != (cursor if length else 0) or length > size-cursor:
            raise ValueError('inconsistent event payload position')
        cursor += length
        if stream > 2:  # 1 is interrupt work and 2 informational.
            raise ValueError('invalid event stream')
        if kind != DMA or stream != 0:
            continue
        if addr+n > 1 << 32:
            raise ValueError('invalid DMA bounds')
        if op == GET:
            available = LOCAL_STORE - (lsa & (LOCAL_STORE-1))
            if length and (rc or length != min(n, available)):
                raise ValueError('invalid GET payload')
            # An unsuccessful or truncated read is never evidence for a hit.
            block = None if rc or length != n else memoryview(data)[start+pos:start+pos+length]
            reads.append((addr, block))
    if cursor != size:
        raise ValueError('unclaimed event payload')
    return reads


def segments(reads):
    # The job fetches each 32-byte descriptor then the referenced 80-byte info.
    starts = []
    for i, ((_, desc), (ea, info)) in enumerate(zip(reads, reads[1:])):
        if (len(desc) == 32 and len(info) == 80 and ea and not (ea & 15)
                and ea == struct.unpack_from('>I', desc, 4)[0]):
            starts.append(i)
    for first, last in zip(starts, starts[1:]+[len(reads)]):
        desc = struct.unpack('>8I', reads[first][1])
        info = bytes(reads[first+1][1])
        yield desc, info, reads[first+2:last]


def fingerprint(desc, info, reads):
    cfg = struct.unpack('>20I', info)
    spans = [(cfg[4],cfg[9] >> 16), (cfg[5],cfg[9] & 0xffff),
             (cfg[6],cfg[10] >> 16), (cfg[8],cfg[12] >> 16)]
    blocks = {}
    for ea, block in reads:
        if not block:
            return None
        key = ea,len(block)
        if key in blocks and blocks[key] != block:
            return None
        blocks[key] = block
    table = blocks.get((desc[4],32))
    if not desc[4] or not table or not any(addr and n for addr,n in spans):
        return None
    layout = struct.unpack('>8I',table)
    spans.extend((layout[i+1],layout[i]) for i in (0,2,4))
    digest = hashlib.sha256(table)
    for addr,n in spans:
        if n == 0:
            continue
        block = blocks.get((addr,n))
        if not addr or block is None:
            return None
        digest.update(block)
    return digest.digest()


def measure(directory):
    seen = set()
    jobs = []
    for path in directory.glob('ovl223_*.jrec'):
        if len(jobs) >= MAX_JOBS:
            raise ValueError('too many recordings')
        header = job_header(path)
        seq = header[8]
        if seq in seen:
            raise ValueError('duplicate sequence, use one capture per directory')
        seen.add(seq)
        jobs.append((seq, path, header))
    if not jobs:
        raise ValueError('no job 223 recordings')
    previous, current = {}, {}
    counts = dict(jobs=len(jobs), incomplete_jobs=0, segments=0, verified=0,
                  old_repeats=0, new_repeats=0, changed=0)
    for _, path, header in sorted(jobs):
        reads = recorded_reads(path, header)
        # A failed descriptor or info read can hide a segment boundary entirely.
        if any(block is None for _, block in reads):
            previous.clear()
            current.clear()
            counts['incomplete_jobs'] += 1
            continue
        for d,info,blocks in segments(reads):
            counts['segments'] += 1
            if counts['segments'] > MAX_SEGMENTS:
                raise ValueError('too many segments')
            old = (d[1],d[4],d[6],d[7],info)
            new = (d[1],d[4],d[6] & 0xffff,bool(d[3]),info)
            content = fingerprint(d,info,blocks)
            if content is None:
                previous.pop(old,None)
                current.pop(new,None)
                continue
            counts['verified'] += 1
            counts['old_repeats'] += previous.get(old) == content
            counts['new_repeats'] += current.get(new) == content
            counts['changed'] += new in current and current[new] != content
            previous[old] = current[new] = content
    return counts


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture',type=Path)
    try:
        print(json.dumps(measure(parser.parse_args().capture),indent=2))
    except (ValueError,OSError) as exc:
        parser.error(str(exc) if isinstance(exc,ValueError) else 'cannot read recording')
