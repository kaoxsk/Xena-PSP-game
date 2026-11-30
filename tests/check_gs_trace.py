"""Synthetic GIF and VIF1 packets for the host trace decoder."""
from io import BytesIO
import struct
import unittest

from tools.gs_trace import FRAME_END, GIF_PATH3, MAGIC, PRIVILEGED, QWORD, RECORD, VIF1, Stats, replay


def record(frame, channel, data):
    return RECORD.pack(frame, channel, len(data)) + data


class EventLog(Stats):
    def __init__(self):
        super().__init__()
        self.writes = []
        self.visited_frames = []
        self.payloads = []

    def register(self, frame, path, reg, value):
        super().register(frame, path, reg, value)
        self.writes.append((frame, path, reg, value))

    def payload(self, frame, command, count, immediate, data):
        self.payloads.append((frame, command, count, immediate, bytes(data)))

    def end_frame(self, frame):
        self.visited_frames.append(frame)


class GsTraceTest(unittest.TestCase):
    def test_frame_marker_completes_frame_before_next_draw(self):
        data = MAGIC + record(2, FRAME_END, b"") + record(3, FRAME_END, b"")
        sink = EventLog()
        replay(BytesIO(data), sink)
        self.assertEqual(sink.visited_frames, [2, 3])
        with self.assertRaisesRegex(ValueError, "Invalid record"):
            replay(BytesIO(data + record(3, GIF_PATH3, bytes(16))), EventLog())

    def test_vif_direct_spans_records_and_gif_reglist_discards_padding(self):
        tag = 1 | (1 << 15) | (1 << 58) | (3 << 60)
        gif = QWORD.pack(tag, 0x510) + QWORD.pack(0x14, 0x80302010) + QWORD.pack(0x200010, 0xFFFF)
        data = struct.pack("<I", 0x50000003) + gif
        sink = EventLog()
        replay(BytesIO(MAGIC + record(3, VIF1, data[:8]) + record(3, VIF1, data[8:])), sink)
        self.assertEqual(sink.writes, [(3, 2, 0, 0x14), (3, 2, 1, 0x80302010), (3, 2, 5, 0x200010)])
        self.assertEqual(sink.draws[4, 1], 1)
        self.assertEqual(sink.visited_frames, [3])

    def test_unpack_fill_count_and_payload_alignment(self):
        payload = bytes(range(48))
        # STCYCL CL=1, WL=3, then UNPACK seven V4-32 vectors in fill mode.
        data = struct.pack("<II", 0x01000301, 0x6C070020) + payload + struct.pack("<I", 0x15000000)
        sink = EventLog()
        replay(BytesIO(MAGIC + record(2, VIF1, data[:24]) + record(2, VIF1, data[24:])), sink)
        self.assertEqual(sink.payloads, [(2, 0x6C, 7, 0x20, payload)])
        self.assertEqual(sink.commands[0x15], 1)

    def test_path3_image_can_follow_packed_register_writes(self):
        tag = 2 | (1 << 15) | (1 << 60)
        registers = QWORD.pack(tag, 0xE) + QWORD.pack(0x1000000000000000, 0x50) + QWORD.pack(0, 0x53)
        image = QWORD.pack(1 | (1 << 15) | (2 << 58), 0) + bytes(range(16))
        display = struct.pack("<IIQ", 0x90, 8, 0x100)
        sink = EventLog()
        data = MAGIC + record(2, PRIVILEGED, display)
        data += record(2, GIF_PATH3, registers) + record(2, GIF_PATH3, image)
        data += record(3, PRIVILEGED, struct.pack("<IIQ", 0x90, 8, 0x200))
        replay(BytesIO(data), sink, through_frame=2)
        self.assertEqual(sink.priv, {0x90: 0x100})
        self.assertEqual(sink.img[3], 16)
        self.assertEqual(sink.transfers[0, 0x10], 1)
        self.assertEqual(sink.visited_frames, [2])

    def test_truncated_record_is_rejected(self):
        data = MAGIC + RECORD.pack(0, VIF1, 8) + bytes(4)
        with self.assertRaisesRegex(ValueError, "Truncated record"):
            replay(BytesIO(data), EventLog())


if __name__ == "__main__":
    unittest.main()
