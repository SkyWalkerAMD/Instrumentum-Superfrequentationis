"""A source package must not copy local credentials just because Git ignores them."""
import contextlib
import io
from pathlib import Path
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "port/tools"))
import make_source


class SourceArchive(unittest.TestCase):
    def test_local_environment_and_key_containers_are_excluded(self):
        # All data is synthetic. Never inspect a developer's actual secrets.
        private = (".env", ".env.local", ".ENV.production", "cert.p12",
                   "cert.pfx", "cert.PFX", "private.key", "private.KEY",
                   "cert.pem", "cert.der", "nested/.env", "nested/test.p12")
        public = ("README.md", "port/run.sh", "nested/public.crt")
        with tempfile.TemporaryDirectory() as tmp:
            root, output = Path(tmp) / "source", Path(tmp) / "out"
            for name in private + public:
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(b"synthetic marker: " + name.encode())
            with mock.patch.object(make_source, "ROOT", root), contextlib.redirect_stdout(io.StringIO()):
                archive = make_source.create(output)
                first = archive.read_bytes()
                make_source.create(output)
                self.assertEqual(archive.read_bytes(), first)
            with tarfile.open(archive) as source:
                names = {name.split("/", 1)[1] for name in source.getnames()}
                self.assertEqual(names, set(public))
                for member in source.getmembers():
                    relative = member.name.split("/", 1)[1]
                    self.assertEqual(source.extractfile(member).read(),
                                     b"synthetic marker: " + relative.encode())
                    self.assertEqual(member.mode, 0o755 if relative.endswith(".sh") else 0o644)


if __name__ == "__main__":
    unittest.main()
