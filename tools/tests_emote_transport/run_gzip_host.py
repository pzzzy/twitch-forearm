#!/usr/bin/env python3
"""Test the bounded gzip envelope with the repository's real LodePNG inflater."""
from pathlib import Path
import gzip
import json
import os
import struct
import subprocess
import zlib

here = Path(__file__).resolve().parent
project = here.parents[1]
lvgl = project / "firmware/managed_components/lvgl__lvgl"
output = project / ".local/catalog-gzip-host"
output.mkdir(parents=True, exist_ok=True)
plain = json.dumps({"emotes": [{"name": "SYNTHETIC_" + str(i), "id": str(i)} for i in range(800)]}).encode()
valid = gzip.compress(plain, mtime=0)
(output / "plain.json").write_bytes(plain)
(output / "valid.gz").write_bytes(valid)
(output / "empty.gz").write_bytes(gzip.compress(b"", mtime=0))
(output / "limit.gz").write_bytes(gzip.compress(b"x" * (1024 * 1024), mtime=0))
(output / "over-limit.gz").write_bytes(gzip.compress(b"x" * (1024 * 1024 + 1), mtime=0))
header = bytearray(valid[:10])
header[3] = 4 | 8 | 16 | 2
header += struct.pack("<H", 3) + b"abc" + b"fixture.json\0" + b"synthetic catalog\0"
header += struct.pack("<H", zlib.crc32(header) & 0xffff)
(output / "optional.gz").write_bytes(header + valid[10:])
header = bytearray(valid[:10])
header[3] = 8
(output / "max-header.gz").write_bytes(header + b"x" * (4096 - 11) + b"\0" + valid[10:])
(output / "long-header.gz").write_bytes(header + b"x" * 4096 + b"\0" + valid[10:])
(output / "two-different.gz").write_bytes(valid + gzip.compress(b'{"different":true}', mtime=0))
(output / "two-identical.gz").write_bytes(valid + valid)
flags = ["-O1", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
         "-DLV_CONF_INCLUDE_SIMPLE", "-DLV_MEMCPY_MEMSET_STD=1", "-DLODEPNG_NO_COMPILE_DISK",
         "-I" + str(project / "firmware/main"), "-isystem", str(lvgl)]
decoder = output / "lodepng.o"
subprocess.run([os.environ.get("CC", "cc"), "-std=c99", *flags, "-c",
                str(lvgl / "src/extra/libs/png/lodepng.c"), "-o", str(decoder)], check=True)
executable = output / "catalog_gzip_test"
subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
                *flags, str(here / "catalog_gzip_test.cpp"), str(decoder), "-o", str(executable)], check=True)
subprocess.run([str(executable), str(output)], check=True)
