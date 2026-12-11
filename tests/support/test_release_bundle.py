import hashlib
import json
import pathlib
import tarfile
import tempfile
import unittest

from tools.release_bundle import write_bundle


class ReleaseBundleTest(unittest.TestCase):
    def test_bundle_is_reproducible_and_manifest_covers_payload(self):
        files = {"web/dist/index.html": (b"<title>FsusBlog</title>", 0o644),
                 "bin/fsusblog-server": (b"binary fixture", 0o755)}
        revision = "0123456789abcdef" * 2 + "01234567"
        with tempfile.TemporaryDirectory() as scratch:
            root = pathlib.Path(scratch)
            one = write_bundle(root / "one", "v1.0.0", "linux-arm64", revision, 1234, files)
            reordered = dict(reversed(list(files.items())))
            two = write_bundle(root / "two", "v1.0.0", "linux-arm64", revision, 1234, reordered)
            self.assertEqual(one.read_bytes(), two.read_bytes())
            digest, filename = one.with_suffix(".gz.sha384").read_text().split()
            self.assertEqual(filename, one.name)
            self.assertEqual(digest, hashlib.sha384(one.read_bytes()).hexdigest())
            with tarfile.open(one, "r:gz") as archive:
                prefix = "fsusblog-v1.0.0-linux-arm64/"
                manifest = json.load(archive.extractfile(prefix + "RELEASE.json"))
                self.assertEqual(manifest["revision"], revision)
                self.assertEqual(manifest["platform"], "linux-arm64")
                self.assertEqual(archive.getnames(), [prefix + path for path in sorted([*files, "RELEASE.json"])])
                for path, (data, mode) in files.items():
                    self.assertEqual(manifest["files"][path], hashlib.sha384(data).hexdigest())
                    self.assertEqual(archive.extractfile(prefix + path).read(), data)
                    entry = archive.getmember(prefix + path)
                    self.assertEqual((entry.uid, entry.gid, entry.mode, entry.mtime), (0, 0, mode, 1234))
