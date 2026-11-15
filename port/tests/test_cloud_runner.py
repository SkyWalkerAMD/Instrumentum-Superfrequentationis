"""Exercise cloud-runner failure propagation without pretending to run Linux."""
import contextlib
import importlib.util
import io
import os
import stat
import tarfile
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("cloud_runner", ROOT / "port/ci/run-matrix.py")
runner = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(runner)


class CloudMatrix(unittest.TestCase):
    def setUp(self):
        self.targets = runner.load_targets()

    def execute(self, failures=None, scope="all", targets=None):
        failures = failures or {}
        selected = targets or self.targets
        executed, snapshots = [], []

        def fake(job):
            executed.append(job["name"])
            if isinstance(failures.get(job["name"]), Exception):
                raise failures[job["name"]]
            return {"status": failures.get(job["name"], "passed")}

        with contextlib.redirect_stdout(io.StringIO()):
            results = runner.execute_plan(runner.plan(selected, scope), fake,
                                          lambda rows: snapshots.append(dict(rows)))
        return results, executed, snapshots, runner.verdict(results, selected, scope)

    def test_all_required_jobs_and_gate(self):
        results, executed, snapshots, gate = self.execute()
        self.assertEqual(len(executed), 35)
        self.assertTrue(gate["full_matrix_passed"])
        self.assertEqual(gate["hardware_acceptance"], "not_run")
        self.assertEqual(len(snapshots), 35)
        self.assertEqual(len(snapshots[0]), 1)
        self.assertFalse(runner.verdict(snapshots[0], self.targets, "all")["full_matrix_passed"])

    def test_missing_gui_never_blocks_independent_kernel_jobs(self):
        results, executed, _, gate = self.execute({"baseline-el8": "failed"})
        self.assertEqual(len([n for n in executed if n.startswith("kernel-")]), 11)
        self.assertEqual(len(executed), 15)
        self.assertEqual(results["runtime-el7"]["status"], "passed")
        self.assertEqual(results["runtime-debian13"]["status"], "blocked")
        self.assertFalse(gate["requested_scope_passed"])
        self.assertFalse(gate["full_matrix_passed"])

    def test_one_target_failure_does_not_skip_others(self):
        results, executed, _, gate = self.execute({"kernel-debian11": RuntimeError("compiler failed"),
                                                  "desktop-el9": "failed"})
        self.assertEqual(results["kernel-debian11"]["status"], "failed")
        self.assertIn("compiler failed", results["kernel-debian11"]["reason"])
        self.assertNotIn("runtime-el9", executed)
        self.assertIn("runtime-debian13", executed)
        self.assertFalse(gate["full_matrix_passed"])

    def test_runtime_failure_is_a_release_failure(self):
        _, _, _, gate = self.execute({"runtime-el10": "failed"})
        self.assertFalse(gate["full_matrix_passed"])

    def test_partial_success_cannot_claim_complete_matrix(self):
        for scope, targets in (("kernel", self.targets), ("all", self.targets[-3:])):
            _, _, _, gate = self.execute(scope=scope, targets=targets)
            self.assertTrue(gate["requested_scope_passed"])
            self.assertFalse(gate["full_matrix_passed"])

    def test_snapshot_extraction_rejects_escape_and_links(self):
        for name, kind, link in (("../outside", tarfile.REGTYPE, ""),
                                 ("/absolute", tarfile.REGTYPE, ""),
                                 ("octool/link", tarfile.SYMTYPE, "../../outside"),
                                 ("octool/link", tarfile.LNKTYPE, "octool/regular")):
            with tempfile.TemporaryDirectory() as tmp:
                archive = Path(tmp) / "source.tar.gz"
                with tarfile.open(archive, "w:gz") as source:
                    entry = tarfile.TarInfo(name)
                    entry.type, entry.linkname = kind, link
                    source.addfile(entry)
                with self.assertRaises(ValueError):
                    runner.extract_snapshot(archive, Path(tmp) / "snapshot")

    def test_regular_snapshot_is_readable(self):
        with tempfile.TemporaryDirectory() as tmp:
            archive = Path(tmp) / "source.tar.gz"
            with tarfile.open(archive, "w:gz") as source:
                entry = tarfile.TarInfo("octool-2.0.1/README.md")
                entry.size = 6
                source.addfile(entry, io.BytesIO(b"source"))
            root = runner.extract_snapshot(archive, Path(tmp) / "snapshot")
            self.assertEqual((root / "README.md").read_bytes(), b"source")


class SnapshotExtraction(unittest.TestCase):
    def archive(self, directory, rows):
        archive = Path(directory) / "source.tar.gz"
        with tarfile.open(archive, "w:gz") as source:
            for name, kind, data, mode in rows:
                member = tarfile.TarInfo(name)
                member.type, member.mode = kind, mode
                member.size = len(data)
                member.uid, member.gid = 12345, 12345
                if kind in (tarfile.LNKTYPE, tarfile.SYMTYPE):
                    member.linkname = "../../outside"
                source.addfile(member, io.BytesIO(data))
        return archive

    def test_nonportable_names_are_rejected_before_any_file_is_written(self):
        names = ("C:/outside", "C:outside", "//server/share/file",
                 r"octool\..\outside", "octool/file:stream", "octool/NUL.txt",
                 "octool/COM1", "octool/LPT9.log", "octool/trailing.",
                 "octool/trailing ", "octool/a/../outside", "octool/./file",
                 "octool//file", "octool/bad\x01name", "octool/bad?name")
        for name in names:
            with self.subTest(name=name), tempfile.TemporaryDirectory() as tmp:
                archive = self.archive(tmp, [
                    ("octool/good", tarfile.REGTYPE, b"source", 0o644),
                    (name, tarfile.REGTYPE, b"", 0o644)])
                destination = Path(tmp) / "snapshot"
                with self.assertRaises(ValueError):
                    runner.extract_snapshot(archive, destination)
                self.assertFalse(destination.exists())

    def test_namespace_conflicts_and_multiple_roots_are_rejected(self):
        groups = [
            ("octool/file", "octool/file"),
            ("octool/File", "octool/file"),
            ("octool/Dir/a", "octool/dir/b"),
            ("octool/dir", "octool/dir/file"),
            ("octool/dir/file", "octool/dir"),
            ("octool/file", "other/file"),
            ("octool",),
        ]
        for names in groups:
            with self.subTest(names=names), tempfile.TemporaryDirectory() as tmp:
                archive = self.archive(tmp, [(n, tarfile.REGTYPE, b"x", 0o644) for n in names])
                destination = Path(tmp) / "snapshot"
                with self.assertRaises(ValueError):
                    runner.extract_snapshot(archive, destination)
                self.assertFalse(destination.exists())

    def test_links_and_special_files_are_never_materialized(self):
        for kind in (tarfile.LNKTYPE, tarfile.SYMTYPE, tarfile.FIFOTYPE,
                     tarfile.CHRTYPE, tarfile.BLKTYPE):
            with self.subTest(kind=kind), tempfile.TemporaryDirectory() as tmp:
                archive = self.archive(tmp, [("octool/special", kind, b"", 0o777)])
                with self.assertRaises(ValueError):
                    runner.extract_snapshot(archive, Path(tmp) / "snapshot")

    def test_preexisting_destination_is_not_overwritten(self):
        with tempfile.TemporaryDirectory() as tmp:
            archive = self.archive(tmp, [("octool/file", tarfile.REGTYPE, b"new", 0o644)])
            destination = Path(tmp) / "snapshot"
            (destination / "octool").mkdir(parents=True)
            sentinel = destination / "octool/file"
            sentinel.write_bytes(b"keep")
            with self.assertRaises(FileExistsError):
                runner.extract_snapshot(archive, destination)
            self.assertEqual(sentinel.read_bytes(), b"keep")

    def test_contents_and_executable_bit_survive_without_unsafe_metadata(self):
        with tempfile.TemporaryDirectory() as tmp:
            archive = self.archive(tmp, [
                ("octool/", tarfile.DIRTYPE, b"", 0o700),
                ("octool/run.sh", tarfile.REGTYPE, b"#!/bin/sh\nexit 0\n", 0o6777),
                ("octool/data", tarfile.REGTYPE, b"\x00\xffpayload", 0o666),
                ("octool/nested/", tarfile.DIRTYPE, b"", 0o000),
            ])
            destination = Path(tmp) / "snapshot"
            root = runner.extract_snapshot(archive, destination)
            self.assertEqual((root / "data").read_bytes(), b"\x00\xffpayload")
            self.assertEqual((root / "run.sh").read_bytes(), b"#!/bin/sh\nexit 0\n")
            self.assertTrue((root / "nested").is_dir())
            if os.name != "nt":
                self.assertEqual(stat.S_IMODE((root / "run.sh").stat().st_mode), 0o755)
                self.assertEqual(stat.S_IMODE((root / "data").stat().st_mode), 0o644)
                for path in (destination, root, root / "nested"):
                    self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o755)


if __name__ == "__main__":
    unittest.main()
