import contextlib
import io
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.emu import disk  # noqa: E402


def u32(raw, at):
    return int.from_bytes(raw[at : at + 4], "little")


class VolumeGroupTests(unittest.TestCase):
    """The PV headers, at the offsets system/lib/volume reads them from."""

    def make(self, count):
        with tempfile.TemporaryDirectory() as directory:
            paths = [Path(directory) / f"pv{index}.img" for index in range(count)]
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(disk.main(["volume-group", *map(str, paths)]), 0)
            return [path.read_bytes() for path in paths]

    def segments(self, header):
        """Each segment as (first physical extent, extent count)."""
        return [(u32(header, 240 + index * 20 + 12), u32(header, 240 + index * 20 + 16))
                for index in range(u32(header, 76))]

    def test_no_segment_covers_the_header_or_another_segment(self):
        for count in (1, 2):
            for index, image in enumerate(self.make(count)):
                with self.subTest(images=count, pv=index):
                    header = image[: disk.HEADER_BYTES]
                    # Extent 0 holds the header and its copy.
                    used = {0}
                    for first, length in self.segments(header):
                        extents = set(range(first, first + length))
                        self.assertTrue(extents)
                        self.assertFalse(extents & used)
                        used |= extents
                    self.assertEqual(used, set(range(u32(header, 68))))
                    self.assertLessEqual(len(used) * disk.EXTENT_SECTORS * disk.LBA, len(image))

    def test_both_copies_of_the_header_carry_its_crc(self):
        for image in self.make(2):
            header = image[: disk.HEADER_BYTES]
            self.assertEqual(image[disk.HEADER_BYTES : 2 * disk.HEADER_BYTES], header)
            self.assertEqual(u32(header, disk.HEADER_BYTES - 4),
                             zlib.crc32(header[:-4] + bytes(4)))


if __name__ == "__main__":
    unittest.main()
