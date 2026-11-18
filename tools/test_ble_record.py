"""Decoder test for ble_record.py. No band, no Bluetooth, no bleak needed.

    cd tools && python -m unittest test_ble_record

FIXTURE is the output of `imu_record_test --hex` (test/imu_record_test.cpp),
so this checks the Python decoder against the bytes the firmware packs.
"""

import unittest

import ble_record

FIXTURE = bytes.fromhex(
    "0103efbea086010000000c002bfc96001000d8ff01007f1638ffd002280000000000"
    "d5030000000000000000000000005000ff7f00800000ff7f00800000000000000000"
)


class DecodeTest(unittest.TestCase):
    def test_fixture_matches_firmware(self):
        seq, rows = ble_record.decode_batch(FIXTURE)
        self.assertEqual(seq, 0xBEEF)
        self.assertEqual(len(rows), 3)
        t, ax, ay, az, gx, gy, gz, yaw, roll, pitch = rows[0]
        self.assertEqual(t, 100000)
        self.assertEqual((ax, ay, az), (0.12, -9.81, 1.5))
        self.assertEqual((gx, gy, gz), (1.0, -2.5, 0.0625))
        self.assertEqual((yaw, roll, pitch), (359.9375, -12.5, 45.0))
        self.assertEqual(rows[1][0], 100040)
        self.assertEqual(rows[1][3], 9.81)
        # Out-of-range values were clamped by the band, not wrapped.
        self.assertEqual(rows[2][1:3], (327.67, -327.68))
        self.assertEqual(rows[2][4:6], (2047.9375, -2048.0))

    def test_rejects_malformed_batches(self):
        for bad in (b"", FIXTURE[:7], FIXTURE[:-1], FIXTURE + b"\x00",
                    b"\x02" + FIXTURE[1:], FIXTURE[:1] + b"\x00" + FIXTURE[2:8]):
            with self.assertRaises(ValueError):
                ble_record.decode_batch(bad)

    def test_band_clock_wraps(self):
        header = ble_record.HEADER.pack(1, 1, 7, 0xFFFFFFF0)
        sample = ble_record.SAMPLE.pack(0x20, *([0] * 9))
        _, rows = ble_record.decode_batch(header + sample)
        self.assertEqual(rows[0][0], 0x10)

    def test_missing_batches(self):
        self.assertEqual(ble_record.missing_batches(None, 5), 0)
        self.assertEqual(ble_record.missing_batches(5, 6), 0)
        self.assertEqual(ble_record.missing_batches(5, 9), 3)
        self.assertEqual(ble_record.missing_batches(0xFFFF, 0), 0)
        self.assertEqual(ble_record.missing_batches(0xFFFE, 1), 2)
        self.assertEqual(ble_record.missing_batches(5, 5), 0, "duplicate is not a loss")


class RecorderTest(unittest.TestCase):
    def test_rows_carry_the_current_label(self):
        rows = []

        class Writer:
            def writerow(self, row):
                rows.append(row)

        labels = ble_record.Labels()
        rec = ble_record.Recorder(Writer(), labels)
        rec.on_batch(None, bytearray(FIXTURE))
        labels.set_number, labels.label = 1, "plank"
        rec.on_batch(None, bytearray(FIXTURE))
        self.assertEqual(len(rows), 6)
        self.assertEqual(rows[0][-2:], ["", ""])
        self.assertEqual(rows[3][-2:], ["1", "plank"])
        self.assertEqual(len(rows[0]), len(ble_record.COLUMNS))
        rec.on_batch(None, bytearray(b"\x01"))
        self.assertEqual(rec.bad, 1)
        self.assertEqual(rec.samples, 6)
        self.assertEqual(rec.lost, 0, "the repeated fixture batch is not a loss")


if __name__ == "__main__":
    unittest.main()
