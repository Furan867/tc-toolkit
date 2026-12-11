"""Offline fixtures for importing mirror LLVM archives without zstd.exe."""
import io
from pathlib import Path
import tarfile
import tempfile
import unittest
import zipfile

from simplexc.tools import fetch_llvm


class ImportTest(unittest.TestCase):
    def setUp(self):
        self.temp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.root = self.temp / "install"

    def make_zip(self, *, complete=True):
        archive = self.temp / "renamed mirror.zip"
        with zipfile.ZipFile(archive, "w") as bundle:
            bundle.writestr("mirror-23.1.7/include/llvm-c/Core.h", b"header")
            if complete:
                bundle.writestr("mirror-23.1.7/bin/LLVM-C.dll", b"runtime")
            bundle.writestr("mirror-23.1.7/bin/clang.exe", b"tool")
            bundle.writestr("mirror-23.1.7/include/../../escape", b"ignore")
        return archive

    def test_zip_with_nonmatching_filename_and_package_directory(self):
        fetch_llvm.extract(self.make_zip(), self.root, {"bin/clang.exe"})
        self.assertEqual((self.root / fetch_llvm.HEADER).read_bytes(), b"header")
        self.assertEqual((self.root / fetch_llvm.RUNTIME).read_bytes(), b"runtime")
        self.assertTrue((self.root / "bin/clang.exe").exists())
        self.assertFalse((self.temp / "escape").exists())

    def test_incomplete_package_does_not_replace_existing_install(self):
        header = self.root / fetch_llvm.HEADER
        header.parent.mkdir(parents=True)
        header.write_bytes(b"original")
        with self.assertRaisesRegex(ValueError, "LLVM-C.dll"):
            fetch_llvm.extract(self.make_zip(complete=False), self.root, set())
        self.assertEqual(header.read_bytes(), b"original")

    def test_offline_cache_requires_a_choice_only_when_ambiguous(self):
        suffix = fetch_llvm.ASSET_SUFFIX
        first = self.temp / f"clang+llvm-23.1.7-{suffix}"
        first.touch()
        self.assertEqual(fetch_llvm.cached_archive(self.temp, None), first)
        (self.temp / f"clang+llvm-23.1.8-{suffix}").touch()
        with self.assertRaisesRegex(ValueError, "--archive"):
            fetch_llvm.cached_archive(self.temp, None)
        self.assertEqual(fetch_llvm.cached_archive(self.temp, "llvmorg-23.1.7"), first)

    def test_zstd_with_one_gib_window(self):
        try:
            fetch_llvm.zstd_decoder()
        except ValueError as exc:
            self.skipTest(str(exc))
        plain = io.BytesIO()
        with tarfile.open(fileobj=plain, mode="w") as bundle:
            for name, data in ((fetch_llvm.HEADER, b"header"), (fetch_llvm.RUNTIME, b"runtime")):
                info = tarfile.TarInfo("different-wrapper/" + name)
                info.size = len(data)
                bundle.addfile(info, io.BytesIO(data))
        tar_bytes = plain.getvalue()
        # Frame magic, no content size, log2(window) 30, one final raw block.
        frame = bytes.fromhex("28b52ffd00a0") + ((len(tar_bytes) << 3) | 1).to_bytes(3, "little")
        archive = self.temp / "mirror.tar.zst"
        archive.write_bytes(frame + tar_bytes)
        fetch_llvm.extract(archive, self.root, set())
        self.assertEqual((self.root / fetch_llvm.RUNTIME).read_bytes(), b"runtime")
