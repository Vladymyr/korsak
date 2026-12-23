import io
import struct
import unittest
from pathlib import Path
from unittest.mock import patch

import hiberfil_verify as hib


def image(boot_pages=1, kernel_pages=1):
    page = hib.PAGE_SIZE
    data = bytearray(2 * page)
    data[:4] = b"HIBR"
    struct.pack_into("<I", data, 0x18, page)
    struct.pack_into("<Q", data, hib.NPFL_OFFSET, boot_pages)
    struct.pack_into("<QQ", data, hib.FBRP_OFFSET, 1, 2)
    struct.pack_into("<Q", data, 0x230, kernel_pages)
    # One two-byte compressed payload per section.
    record = struct.pack("<IQ2s", 0x201, 0, b"ab")
    data[page:page + len(record)] = record
    return data + record


def decode(data, size=hib.PAGE_SIZE):
    def decompress(payload, algorithm, expected):
        return bytes(size)

    with patch.object(Path, "open", return_value=io.BytesIO(data)), \
            patch.object(hib, "_load_decompressor", return_value=("fake", decompress)):
        return hib.decode_hiberfil(Path("synthetic.sys"))


class DecodeTests(unittest.TestCase):
    def test_complete(self):
        self.assertEqual(decode(image())["decoded_pages"], 2)

    def test_short_reads(self):
        data = image()
        for end in (600, -14, -8, -1):
            with self.subTest(end=end), self.assertRaises((OSError, ValueError)):
                decode(data[:end])

    def test_unmatched_layout(self):
        with self.assertRaises(ValueError):
            decode(image(kernel_pages=0))

    def test_bad_output_size(self):
        for size in (hib.PAGE_SIZE - 1, hib.PAGE_SIZE + 1):
            with self.subTest(size=size), self.assertRaises(ValueError):
                decode(image(), size)

    def test_section_totals(self):
        data = image()
        struct.pack_into("<Q", data, hib.PAGE_SIZE + 4, 1)  # Two pages instead of one.
        for invalid in (data, image(boot_pages=2), image(kernel_pages=2)):
            with self.assertRaises(ValueError):
                decode(invalid)


class ResultTests(unittest.TestCase):
    def test_secret_location(self):
        # Secrets in the raw file, in the decoded pages and in the reassembled image.
        cases = {
            (0, 0, 0): (0, "PASS"),
            (20, 0, 0): (0, "INCONCLUSIVE"),  # Unused file tail.
            (20, 20, 0): (20, "FAIL"),  # A later copy replaced the page.
            (0, 0, 1): (1, "FAIL"),  # The marker crosses two pages.
            (0, 20, None): (20, "FAIL"),  # No reassembled image was kept.
        }
        for (raw, pages, image), (secret, result) in cases.items():
            decoded = {"raw_hiberfil_counts": {"secret": raw, "control": 0},
                       "per_page_counts": {"secret": pages, "control": 2099}}
            if image is not None:
                decoded["decompressed_physical_counts"] = {"secret": image, "control": 2112}
            with self.subTest(raw=raw, pages=pages, image=image):
                counts = hib.image_counts(decoded)
                self.assertEqual(counts["secret"], secret)
                self.assertEqual(hib.image_result(counts["secret"] == 0, decoded), result)


if __name__ == "__main__":
    unittest.main()
