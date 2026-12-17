"""Synthetic PS3JREC1 fixtures, including an address reused with different geometry."""
from pathlib import Path
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import edge_segments as edge


def capture(seq=0, *, geometry=b'A'*16, order=1, pose=2, missing=False, stream=0, failed_addr=None):
    desc = struct.pack('>8I', 0x80000, 0x20000, 0x30000 + pose*48, 0, 0x40000, 0, 7, order)
    config = struct.pack('>20I', 1, 0, 3 << 16 | 3, 0, 0x50000, 0, 0, 0, 0x60000, 16 << 16, 0, 0,
                         16 << 16, 0, 0, 0, 0, 0, 0, 0)
    table = struct.pack('>8I', 16, 0x70000, 0, 0, 0, 0, 0, 0)
    reads = [(0x10000, desc), (0x20000, config), (0x40000, table), (0x70000, b'T'*16),
             (0x50000, geometry), (0x30000 + pose*48, bytes([pose])*48)]
    if not missing:
        reads.append((0x60000, b'W'*16))
    events, payload = bytearray(), bytearray()
    for addr, data in reads:
        failure = addr == failed_addr
        events.extend(struct.pack('<BBH6I', 4, stream, 64, 0, addr, len(data), int(failure),
                                  0 if failure else len(data), 0 if failure else len(payload)))
        if not failure:
            payload.extend(data)
    header = struct.pack('<8s12I', b'PS3JREC1', 1, 144, 2432, 28, 223, 0xE2A0, 0x3218,
                         seq, 8194, len(reads), len(payload), 0)
    return (header.ljust(144,b'\0') + bytes(2432+2048+262144) + events + payload +
            bytes(2432+2048) + b'JEND')


class EdgeSegments(unittest.TestCase):
    def examine(self, *files):
        with tempfile.TemporaryDirectory() as name:
            folder = Path(name)
            for i, raw in enumerate(files):
                (folder / f'ovl223_{i}.jrec').write_bytes(raw)
            return edge.measure(folder)

    def test_motion_and_reordering(self):
        r = self.examine(capture(), capture(1, pose=3), capture(2, order=2))
        self.assertEqual((r['jobs'],r['segments'],r['verified']), (3,3,3))
        self.assertEqual((r['old_repeats'],r['new_repeats']), (1,2))
        self.assertEqual(r['changed'], 0)

    def test_address_recycling(self):
        r = self.examine(capture(),capture(1,geometry=b'B'*16),capture(2))
        self.assertEqual((r['new_repeats'],r['changed']), (0,2))

    def test_missing_stream_and_interrupt(self):
        r = self.examine(capture(missing=True),capture(1,stream=1),capture(2,stream=2))
        self.assertEqual((r['segments'],r['verified'],r['new_repeats']), (1,0,0))

    def test_sorted_and_interrupted(self):
        r = self.examine(capture(2),capture(0),capture(1,missing=True))
        self.assertEqual((r['verified'],r['new_repeats']), (2,0))

    def test_failed_transfer_is_incomplete(self):
        for addr in [0x10000, 0x20000, 0x50000]:
            with self.subTest(addr=addr):
                r = self.examine(capture(), capture(1, failed_addr=addr), capture(2))
                self.assertEqual((r['old_repeats'], r['new_repeats']), (0, 0))
                self.assertEqual((r['segments'], r['verified'], r['incomplete_jobs']), (2, 2, 1))

    def test_corrupted_transfer(self):
        geometry = 144+2432+2048+262144+4*28
        for field, value in [(24,144), (16,1)]:
            data = bytearray(capture(1,geometry=b'B'*16))
            struct.pack_into('<I',data,geometry+field,value)
            with self.assertRaises(ValueError):
                self.examine(capture(0,geometry=b'T'*16), data)

    def test_malformed(self):
        raw = capture()
        offset = 144+2432+2048+262144+24
        for bad in (raw[:-1],raw[:24]+bytes(4)+raw[28:],
                    raw[:offset]+b'\xff'*4+raw[offset+4:]):
            with self.assertRaises(ValueError):
                self.examine(bad)
        with self.assertRaises(ValueError):
            self.examine(raw, raw)


if __name__ == '__main__':
    unittest.main()
