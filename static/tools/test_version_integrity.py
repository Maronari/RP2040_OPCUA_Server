"""Release flag, version and payload negative controls without a board."""
import contextlib
import io
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import verify_version_integrity as check


class BuildEvidence(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.version, packed = check.parse_authoritative_version(Path(__file__).resolve().parents[2])
        self.tag = "v" + self.version
        (self.root / "CMakeCache.txt").write_text(
            "CMAKE_BUILD_TYPE:STRING=Release\nOTA_BUILD_BOOTLOADER:BOOL=ON\n"
            f"CMAKE_PROJECT_VERSION:STATIC={self.version}\nRP2_FIRMWARE_VERSION:INTERNAL={self.version}\n"
            f"RP2_FIRMWARE_VERSION_NUMBER:INTERNAL={packed}\n")
        self.commands = [
            {"file": "app/basic_profile/main.c", "output": f"CMakeFiles/{target}.dir/main.c.obj",
             "command": rf'gcc -DDEVICE_PROFILE_FW_REVISION=\"{self.version}\" -Os -c main.c'}
            for target in ("device_profile_basic", "device_profile_basic_bank_a")]
        self.commands.append({"file": "ota/src/ota_verifier.c",
                              "arguments": ["gcc", "-Os", "-O2", "-o", "CMakeFiles/OTA_VERIFIER_BOOT.dir/v.obj"]})
        self.write("config_export.json", {"device": {"fwRevision": self.version}})
        self.write("generated/ota_layout/ota_layout.json",
                   {"firmware": {"version": self.version, "version_number": packed},
                    "constraints": {"bank_payload_size_bytes": 4}})
        app = self.root / "app/basic_profile"
        app.mkdir(parents=True)
        for ext in (".elf", ".bin", ".uf2"):
            (app / ("device_profile_basic" + ext)).write_bytes(b"test")
        self.bank = app / "device_profile_basic_bank_a.bin"
        self.payload = self.root / "ota_artifacts/ota_payload.bin"
        self.payload.parent.mkdir()
        self.bank.write_bytes(b"abcd")
        self.payload.write_bytes(b"abcd")

    def write(self, name, data):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(data), encoding="utf-8")

    def verify(self, mode="Release"):
        self.write("compile_commands.json", self.commands)
        with patch("sys.argv", ["verify", "--build-dir", str(self.root), "--expected-tag", self.tag,
                                "--expected-build-type", mode, "--require-ota-payload"]), \
                contextlib.redirect_stdout(io.StringIO()):
            return check.main()

    def test_release(self):
        self.assertEqual(self.verify(), 0)
        with self.assertRaisesRegex(SystemExit, "build type"):
            self.verify("Debug")
        self.tag = "v99.99.99"
        with self.assertRaisesRegex(SystemExit, "Git tag"):
            self.verify()

    def test_optimization(self):
        for suffix in (" -O3", " -Og", " -O2"):
            with self.subTest(suffix=suffix), self.assertRaisesRegex(SystemExit, "optimization"):
                self.commands[1]["command"] = self.commands[0]["command"] + suffix
                self.verify()
        self.commands[1]["command"] = self.commands[0]["command"]
        self.commands[2]["arguments"].remove("-O2")
        with self.assertRaisesRegex(SystemExit, "optimization"):
            self.verify()

    def test_bank_revision_and_presence(self):
        self.commands[1]["command"] = self.commands[1]["command"].replace(self.version, "1.0.0")
        with self.assertRaisesRegex(SystemExit, "firmware definitions"):
            self.verify()
        self.commands.pop(1)
        with self.assertRaisesRegex(SystemExit, "missing application"):
            self.verify()

    def test_payload(self):
        self.payload.unlink()
        with self.assertRaisesRegex(SystemExit, "OTA payload"):
            self.verify()
        self.payload.write_bytes(b"abce")
        with self.assertRaisesRegex(SystemExit, "OTA payload"):
            self.verify()
        self.bank.write_bytes(b"abcde")
        with self.assertRaisesRegex(SystemExit, "oversized"):
            self.verify()

    def test_debug(self):
        cache = self.root / "CMakeCache.txt"
        cache.write_text(cache.read_text().replace("Release", "Debug"))
        for entry in self.commands[:2]:
            entry["command"] = entry["command"].replace("-Os", "-Og")
        self.assertEqual(self.verify("Debug"), 0)


if __name__ == "__main__":
    unittest.main()
