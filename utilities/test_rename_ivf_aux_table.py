# Copyright (c) 2026, Oracle and/or its affiliates.
# Licensed under GPLv2; see the repository LICENSE file.
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


class RenameTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.script = self.root / "rename.py"
        shutil.copyfile(Path(__file__).with_name("rename_ivf_aux_table.py"), self.script)
        self.git("init", "-q")
        self.git("config", "core.autocrlf", "false")
        self.old = b"IVF_" + b"TAB"
        self.new = b"IVF_AUX_TABLE"

    def git(self, *args):
        return subprocess.check_output(["git", "-C", str(self.root), *args])

    def run_script(self, *args, check=True):
        return subprocess.run([sys.executable, str(self.script), "--root",
                               str(self.root), *args], capture_output=True, check=check)

    def test_preview_apply_and_idempotence_preserve_index_and_edits(self):
        name = self.old.decode().lower() + ".txt"
        source = self.root / name
        source.write_bytes(self.old + b"\r\n")
        self.git("add", name, "rename.py")
        before = self.git("ls-files", "--stage")
        source.write_bytes(source.read_bytes() + b"user edit " + self.old.lower() + b"\r\n")
        script_before = self.script.read_bytes()
        self.run_script()
        self.assertTrue(source.exists())
        self.run_script("--apply")
        target = self.root / "ivf_aux_table.txt"
        self.assertEqual(target.read_bytes(), self.new + b"\r\nuser edit ivf_aux_table\r\n")
        self.assertFalse(source.exists())
        self.assertEqual(before, self.git("ls-files", "--stage"))
        self.assertEqual(script_before, self.script.read_bytes())
        self.assertIn(b"Updated 0 files", self.run_script("--apply").stdout)

    def test_untracked_ignored_binary_and_deleted(self):
        (self.root / ".gitignore").write_text("ignored.txt\n")
        for name in ["tracked.txt", "untracked.txt", "ignored.txt", "deleted.txt"]:
            (self.root / name).write_bytes(self.old)
        (self.root / "binary.bin").write_bytes(b"\0" + self.old)
        self.git("add", ".gitignore", "tracked.txt", "deleted.txt", "binary.bin")
        (self.root / "deleted.txt").unlink()
        self.run_script("--apply")
        self.assertEqual((self.root / "untracked.txt").read_bytes(), self.old)
        self.run_script("--apply", "--include-untracked")
        self.assertEqual((self.root / "untracked.txt").read_bytes(), self.new)
        self.assertEqual((self.root / "ignored.txt").read_bytes(), self.old)
        self.assertEqual((self.root / "binary.bin").read_bytes(), b"\0" + self.old)
        self.assertFalse((self.root / "deleted.txt").exists())

    def test_collision_fails_before_any_write(self):
        (self.root / "a.txt").write_bytes(self.old)
        old_path = self.root / (self.old.decode().lower() + ".txt")
        old_path.write_bytes(self.old)
        (self.root / "ivf_aux_table.txt").write_text("retain")
        self.git("add", "a.txt", old_path.name)
        result = self.run_script("--apply", check=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual((self.root / "a.txt").read_bytes(), self.old)
        self.assertEqual((self.root / "ivf_aux_table.txt").read_text(), "retain")

    def test_configuration_fingerprint(self):
        source = self.root / "fingerprint.txt"
        # Split the fixture so running the migration does not rewrite its test.
        source.write_text("vector-fuzzer-v1:" + "4f36ad5bc4e5e5e55f56a2e3")
        self.git("add", source.name)
        self.run_script("--apply")
        self.assertEqual(source.read_text(), "vector-fuzzer-v1:4ba4e6629feb2a8663559255")

    def test_cpp_identifiers(self):
        source = self.root / "backend.cc"
        old = ["innobase_vector_" + "tab_index",
               "innobase_vector_" + "tab_backend_impl",
               "innobase_vector_" + "tab_backend", "tab_" + "scan"]
        new = ["innobase_vector_ivf_aux_table_index",
               "innobase_vector_ivf_aux_table_backend_impl",
               "innobase_vector_ivf_aux_table_backend", "ivf_aux_table_scan"]
        source.write_text("\n".join(old + ["other_" + old[-1], old[-1] + "_helper"]))
        self.git("add", source.name)
        self.run_script("--apply")
        self.assertEqual(source.read_text().splitlines(),
                         new + ["other_" + old[-1], old[-1] + "_helper"])
        self.assertIn(b"Updated 0 files", self.run_script("--apply").stdout)

    def test_development_dd_checksums(self):
        source = self.root / "schema.test"
        source.write_text("\n".join([
            "47ef3a9d7d9cf997df9fa4dfe461539bf1ecb9ba414938be22a0eb18d" + "21fe531",
            "dc4d22a58068772c62e07343b4b01989fa0d3a5631ed21be766ff51d" + "0051f474",
            "published checksum unchanged"]))
        self.git("add", source.name)
        self.run_script("--apply")
        self.assertEqual(source.read_text().splitlines(), [
            "ca881b6d6e22e3c86939236772e75b11c55939d40dfb941bfa110413a4a3bf61",
            "0d2f7bd96a9225e878ceb06facaada3bcebb6c49279b1ee76472a7022025ddde",
            "published checksum unchanged"])
        self.assertIn(b"Updated 0 files", self.run_script("--apply").stdout)

    def test_sdi_enum_label_and_length(self):
        source = self.root / "sdi.txt"
        source.write_bytes(b'{"name": "algorithm", "char_length": 33, '
                           b'"elements": [{"name": "SVZGX1' +
                           b'RBQg==", "decoded-name": "' + self.old + b'"}]}\r\n')
        self.git("add", source.name)
        self.run_script("--apply")
        data = source.read_bytes()
        self.assertIn(b'"char_length": 39', data)
        self.assertIn(b'"name": "SVZGX0FVWF9UQUJMRQ=="', data)
        self.assertIn(self.new, data)
        self.assertTrue(data.endswith(b'\r\n'))
        self.assertIn(b"Updated 0 files", self.run_script("--apply").stdout)


if __name__ == "__main__":
    unittest.main()
