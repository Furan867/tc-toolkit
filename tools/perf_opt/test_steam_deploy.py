"""Exercise the Steam deploy CLI in a temporary library with a Win32 fixture."""
from __future__ import annotations

import contextlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
import unittest
from unittest import mock

from libs import tc_common
from tools.perf_opt import steam_deploy


@unittest.skipUnless(os.name == "nt", "Windows process and module enumeration")
class SteamDeployTest(unittest.TestCase):
    OLD_INI = b"; settings\r\n[OPT]\r\nCOMPILER = ours_with_fallback\r\nexclusive_buses = on\r\n"
    EXE_NAME = "tc-toolkit Steam deploy fixture.exe"

    @classmethod
    def setUpClass(cls):
        gcc = shutil.which("gcc")
        if gcc is None:
            raise unittest.SkipTest("GCC is required for the native Win32 fixture")
        temp_root = tc_common.REPO_ROOT / "tmp"
        temp_root.mkdir(exist_ok=True)
        cls.build = Path(cls.enterClassContext(tempfile.TemporaryDirectory(
            prefix="steam-deploy-test-", dir=temp_root,
        )))
        source = Path(__file__).with_name("testdata") / "steam_deploy_fixture.c"
        cls.host = cls.build / cls.EXE_NAME
        cls.dll = cls.build / "fixture.dll"
        subprocess.run([gcc, "-Wall", "-Wextra", "-Werror", "-municode",
                        str(source), "-o", str(cls.host), "-luser32"], check=True)
        subprocess.run([gcc, "-Wall", "-Wextra", "-Werror", "-shared",
                        "-DSTEAM_DEPLOY_FIXTURE_DLL", str(source),
                        "-o", str(cls.dll)], check=True)

    def setUp(self):
        self.case = Path(self.enterContext(tempfile.TemporaryDirectory(dir=self.build)))
        self.toolkit = self.case / "toolkit"
        self.toolkit.mkdir()
        self.library = self.case / "Steam Library"
        self.game = self.library / "steamapps" / "common" / tc_common.GAME_INSTALL_DIR_NAME
        self.game.mkdir(parents=True)
        self.appmanifest = self.game.parent.parent / "appmanifest_1444480.acf"
        self.appmanifest.write_text('"buildid" "25294874"\n', encoding="utf-8")
        self.exe = self.game / self.EXE_NAME
        shutil.copy2(self.host, self.exe)
        self.active = self.game / "compile.dll"
        shutil.copy2(self.dll, self.active)
        self.factory = self.game / "compile_real.dll"
        self.llvm = self.game / "LLVM-C.dll"
        self.ini = self.toolkit / "opt.ini"
        (self.toolkit / "opt.ini.example").write_bytes(b"[opt]\ncompiler = ref\n")
        self.backup = self.case / "before"
        self.receipt = self.backup / "deployment.json"
        self.hook = self.case / "hook.dll"
        marker = self.toolkit.as_posix().encode("utf-8") + b"\\opt.ini\0"
        self.hook.write_bytes(self.dll.read_bytes() + marker)
        self.llvm_asset = self.case / "llvm-source.dll"
        self.llvm_asset.write_bytes(self.dll.read_bytes() + b"new LLVM")
        self.private = self.case / "private"
        self.private.mkdir()
        self.private_exe = self.private / self.EXE_NAME
        shutil.copy2(self.host, self.private_exe)
        self.enterContext(mock.patch.dict(os.environ, {"TC_GAME_DIR": str(self.private)}))
        self.enterContext(mock.patch.object(tc_common, "GAME_EXE_NAME", self.EXE_NAME))
        self.enterContext(mock.patch.object(tc_common, "_library_roots", return_value=[self.library]))
        self.enterContext(mock.patch.object(tc_common, "REPO_ROOT", self.toolkit))
        self.enterContext(mock.patch.object(steam_deploy, "_FACTORY_SHA256",
                                            steam_deploy._require_file_sha256(self.active)))

    def cli(self, *args, expected=0):
        with contextlib.redirect_stdout(io.StringIO()) as stdout:
            with contextlib.redirect_stderr(io.StringIO()) as stderr:
                result = steam_deploy.main([str(arg) for arg in args])
        detail = stdout.getvalue() + stderr.getvalue()
        self.assertEqual(result, expected, detail)
        return detail

    def deploy(self, *, expected=0):
        return self.cli("deploy", "--backup", self.backup, "--hook", self.hook,
                        "--llvm", self.llvm_asset, expected=expected)

    def launch_fixture(self, exe, *modules):
        ready = self.case / f"ready-{len(list(self.case.glob('ready-*')))}"
        process = subprocess.Popen([str(exe), str(ready), *map(str, modules)], cwd=exe.parent)
        self.addCleanup(self.stop_fixture, process)
        deadline = time.monotonic() + 5
        while not ready.exists():
            code = process.poll()
            if code is not None or time.monotonic() >= deadline:
                self.fail(f"Fixture failed to open a window: {exe}, exit {code}")
            time.sleep(0.01)
        return process

    @staticmethod
    def stop_fixture(process):
        if process.poll() is None:
            process.kill()
        process.wait(timeout=5)

    def test_first_deploy_and_restore_to_factory(self):
        self.deploy()
        receipt = json.loads(self.receipt.read_text(encoding="utf-8"))
        self.assertEqual(receipt["before_sha256"]["compile.dll"], steam_deploy._FACTORY_SHA256)
        self.assertEqual(receipt["game_directory"], str(self.game))
        self.assertEqual(self.active.read_bytes(), self.hook.read_bytes())
        self.assertEqual(self.factory.read_bytes(), self.dll.read_bytes())
        self.assertEqual(self.llvm.read_bytes(), self.llvm_asset.read_bytes())
        self.assertIn(b"compiler = ref", self.ini.read_bytes())
        self.cli("restore", self.receipt)
        self.assertEqual(self.active.read_bytes(), self.dll.read_bytes())
        self.assertFalse(self.factory.exists())
        self.assertFalse(self.llvm.exists())
        self.assertFalse(self.ini.exists())

    def test_update_keeps_factory_and_restores_previous_forwarder_llvm_and_config(self):
        shutil.copy2(self.active, self.factory)
        self.active.write_bytes(b"previous forwarder")
        self.llvm.write_bytes(b"previous LLVM")
        self.ini.write_bytes(self.OLD_INI)
        self.deploy()
        self.assertEqual(self.factory.read_bytes(), self.dll.read_bytes())
        self.assertFalse((self.backup / self.factory.name).exists())
        ref = self.OLD_INI.replace(b"ours_with_fallback", b"ref")
        self.assertEqual(self.ini.read_bytes(), ref)
        edited = ref.replace(b" = ref", b" = ours_with_fallback").replace(b" = on", b" = off")
        self.ini.write_bytes(edited)
        self.cli("restore", self.receipt)
        self.assertEqual(self.active.read_bytes(), b"previous forwarder")
        self.assertEqual(self.factory.read_bytes(), self.dll.read_bytes())
        self.assertEqual(self.llvm.read_bytes(), b"previous LLVM")
        self.assertEqual(self.ini.read_bytes(), self.OLD_INI)
        self.assertEqual([p.read_bytes() for p in self.backup.glob("opt.edited-*.ini")], [edited])

    def test_restore_refuses_unexpected_dll_or_corrupt_backup(self):
        self.deploy()
        self.active.write_bytes(b"unexpected replacement")
        self.assertIn("都不匹配", self.cli("restore", self.receipt, expected=1))
        shutil.copy2(self.hook, self.active)
        (self.backup / "compile.dll").write_bytes(b"corrupt backup")
        self.assertIn("备份缺失或摘要不符", self.cli("restore", self.receipt, expected=1))
        self.assertEqual(self.active.read_bytes(), self.hook.read_bytes())
        self.assertTrue(self.factory.exists())

    def test_deploy_refuses_unreviewed_build_or_original_fingerprint(self):
        self.appmanifest.write_text('"buildid" "99999"\n', encoding="utf-8")
        self.assertIn("只支持", self.deploy(expected=1))
        self.appmanifest.write_text('"buildid" "25294874"\n', encoding="utf-8")
        self.factory.write_bytes(b"wrong factory DLL")
        self.assertIn("原厂 DLL 摘要不符", self.deploy(expected=1))
        self.assertEqual(self.active.read_bytes(), self.dll.read_bytes())
        self.assertFalse(self.backup.exists())

    def test_deploy_refuses_hook_for_another_checkout(self):
        shutil.copy2(self.dll, self.hook)
        self.assertIn("普通 hook", self.deploy(expected=1))
        self.assertFalse(self.backup.exists())

    def test_deploy_refuses_non_dll_llvm_runtime(self):
        self.llvm_asset.write_bytes(b"invalid LLVM runtime")
        self.assertIn("需要 x64 PE DLL", self.deploy(expected=1))
        self.assertFalse(self.backup.exists())

    def test_failed_final_replacement_rolls_back_partial_writes(self):
        replace = Path.replace

        def fail_active(source, destination):
            if destination == self.active:
                raise PermissionError("fixture denied final replacement")
            return replace(source, destination)

        with mock.patch.object(Path, "replace", autospec=True, side_effect=fail_active):
            self.assertIn("已恢复部署前文件", self.deploy(expected=1))
        self.assertTrue(self.receipt.is_file())
        self.assertEqual(self.active.read_bytes(), self.dll.read_bytes())
        self.assertFalse(self.factory.exists())
        self.assertFalse(self.llvm.exists())
        self.assertFalse(self.ini.exists())

    def test_process_identity_loaded_dlls_and_graceful_close(self):
        for name in (self.factory.name, self.llvm.name):
            shutil.copy2(self.dll, self.private / name)
        other = self.launch_fixture(self.private_exe)
        self.deploy()
        official = self.launch_fixture(self.exe, self.active)
        observed = self.cli("verify", self.receipt)
        for path in (self.active, self.factory, self.llvm):
            self.assertIn(f"{path}  SHA-256={steam_deploy._digest(path)}", observed)
        self.assertIn(f"PID {official.pid}", observed)
        self.assertNotIn(f"PID {other.pid} ", observed)
        self.assertIn("仍在运行", self.deploy(expected=1))
        self.assertIn("仍在运行", self.cli("restore", self.receipt, expected=1))
        self.cli("close")
        self.assertEqual(official.wait(timeout=5), 0)
        self.assertIsNone(other.poll())
        self.cli("restore", self.receipt)

    def test_verify_rejects_missing_or_wrongly_loaded_dll(self):
        self.deploy()
        missing = self.launch_fixture(self.exe)
        self.assertIn("未加载 compile.dll", self.cli("verify", self.receipt, expected=1))
        self.cli("close")
        self.assertEqual(missing.wait(timeout=5), 0)
        other_dll = self.private / self.active.name
        shutil.copy2(self.active, other_dll)
        wrong = self.launch_fixture(self.exe, other_dll)
        self.assertIn(str(other_dll), self.cli("verify", self.receipt, expected=1))
        self.cli("close")
        self.assertEqual(wrong.wait(timeout=5), 0)

    def test_start_uses_steam_uri(self):
        with mock.patch.object(os, "startfile") as startfile:
            self.cli("start")
            startfile.assert_called_once_with("steam://rungameid/1444480")

    def test_reference_ini_preserves_utf16_bom_and_inserts_missing_key(self):
        before = "[opt]\r\nstdlib=on\r\n[other]\r\ncompiler=ours\r\n"
        after = before.replace("[opt]\r\n", "[opt]\r\ncompiler = ref\r\n")
        for encoding, bom in (("utf-16-le", b"\xff\xfe"), ("utf-16-be", b"\xfe\xff")):
            with self.subTest(encoding=encoding):
                self.assertEqual(steam_deploy._reference_ini(bom + before.encode(encoding)),
                                 bom + after.encode(encoding))


if __name__ == "__main__":
    unittest.main()
