#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Synthetic ZIP and HTTP range tests; no networking or vendor assets."""
import contextlib
import importlib.util
import io
from pathlib import Path
import re
import struct
import sys
import tempfile
import unittest
from unittest import mock
import zipfile

spec = importlib.util.spec_from_file_location("asset_range_fetch", Path(__file__).with_name("apple-asset-range-fetch.py"))
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)


class Response(io.BytesIO):
    def __init__(self, data, status, headers):
        super().__init__(data)
        self.status = status
        self.headers = headers


class RangeTests(unittest.TestCase):
    name = "sample.bin"
    content = bytes(range(256)) * 8

    def run_archive(self, method, failure=None, empty=False):
        out = io.BytesIO()
        content = b"" if empty else self.content
        if failure == "expanded-size":
            content = b"A" * (256 * 1024)
        with zipfile.ZipFile(out, "w", compression=method) as archive:
            archive.writestr(self.name, content)
        data = bytearray(out.getvalue())
        central = data.index(b"PK\x01\x02")
        payload = 30 + len(self.name)
        compressed = struct.unpack_from("<I", data, central + 20)[0]
        if failure == "bad-crc":
            data[payload] ^= 1
        if failure == "expanded-size":
            struct.pack_into("<I", data, central + 24, 4)
        if failure == "bad-size":
            struct.pack_into("<I", data, central + 24, len(content) + 1)
        if failure == "missing-deflate-end":
            struct.pack_into("<I", data, central + 20, compressed - 1)
        if failure == "trailing-deflate":
            struct.pack_into("<I", data, central + 20, compressed + 1)

        def urlopen(request, timeout):
            if request.get_method() == "HEAD":
                return Response(b"", 200, {"Content-Length": str(len(data))})
            low, high = map(int, re.fullmatch(r"bytes=(\d+)-(\d+)", request.get_header("Range")).groups())
            self.assertLessEqual(low, high, "zero-byte members must not request an inverted range")
            blob = bytes(data[low:high + 1])
            header = f"bytes {low}-{high}/{len(data)}"
            if low == payload:
                if failure == "short":
                    blob = blob[:-1]
                if failure == "oversized":
                    blob += b"x"
                if failure == "wrong-range":
                    header = f"bytes {low+1}-{high+1}/{len(data)}"
            return Response(blob, 206, {"Content-Range": header})

        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / self.name
            if failure:
                path.write_bytes(b"previous valid output")
            with mock.patch.object(mod.urllib.request, "urlopen", urlopen), mock.patch.object(
                sys, "argv", ["asset", "https://example.invalid/archive", self.name, td]
            ), contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                if failure:
                    with self.assertRaises(SystemExit):
                        mod.main()
                    self.assertEqual(path.read_bytes(), b"previous valid output")
                else:
                    self.assertEqual(mod.main(), 0)
                    self.assertEqual(path.read_bytes(), content)

    def test_valid_stored(self):
        self.run_archive(zipfile.ZIP_STORED)

    def test_valid_deflate(self):
        self.run_archive(zipfile.ZIP_DEFLATED)

    def test_zero_length_stored(self):
        self.run_archive(zipfile.ZIP_STORED, empty=True)

    def test_short_range(self):
        self.run_archive(zipfile.ZIP_STORED, "short")

    def test_oversized_range(self):
        self.run_archive(zipfile.ZIP_STORED, "oversized")

    def test_wrong_range(self):
        self.run_archive(zipfile.ZIP_STORED, "wrong-range")

    def test_stored_crc_mismatch(self):
        self.run_archive(zipfile.ZIP_STORED, "bad-crc")

    def test_uncompressed_size_mismatch(self):
        self.run_archive(zipfile.ZIP_DEFLATED, "bad-size")

    def test_bounded_deflate_expansion(self):
        actual_decoder = mod.zlib.decompressobj(-mod.zlib.MAX_WBITS)
        class RecordingDecoder:
            decompress = mock.Mock(wraps=actual_decoder.decompress)

            def __getattr__(self, name):
                return getattr(actual_decoder, name)

        decoder = RecordingDecoder()
        with mock.patch.object(mod.zlib, "decompressobj", return_value=decoder):
            self.run_archive(zipfile.ZIP_DEFLATED, "expanded-size")
        self.assertEqual(decoder.decompress.call_args.args[1:], (5,))
        self.assertTrue(actual_decoder.unconsumed_tail)

    def test_unrepresentable_range(self):
        with mock.patch.object(mod.urllib.request, "urlopen") as request:
            with self.assertRaisesRegex(SystemExit, "too large"):
                mod.fetch("https://example.invalid/archive", 0, sys.maxsize)
            request.assert_not_called()

    def test_zip64_unrepresentable_uncompressed_size(self):
        # A real ZIP64 member extra field can exceed the Python bytes limit.
        uncompressed, _, _ = mod.zip64_extra(struct.pack("<HHQ", 1, 8, 2**64 - 1),
                                              0xffffffff, 1, 0)
        self.assertEqual(uncompressed, 2**64 - 1)
        local_header = mod.LOCAL_HEADER + bytes(26)
        with tempfile.TemporaryDirectory() as td, mock.patch.object(
            mod, "fetch", side_effect=[local_header, b"x"]
        ):
            with self.assertRaisesRegex(SystemExit, "too large"):
                mod.write_member("https://example.invalid/archive", self.name,
                                 mod.DEFLATED, 1, uncompressed, 0, 0, td)
            self.assertFalse((Path(td) / self.name).exists())

    def test_missing_deflate_end(self):
        self.run_archive(zipfile.ZIP_DEFLATED, "missing-deflate-end")

    def test_trailing_deflate(self):
        self.run_archive(zipfile.ZIP_DEFLATED, "trailing-deflate")


if __name__ == "__main__":
    unittest.main()
