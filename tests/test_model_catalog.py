import hashlib
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch
from urllib.error import URLError
import zipfile


ROOT = Path(__file__).resolve().parents[1]
with patch.object(sys, "path", [str(ROOT / "tools"), *sys.path]):
    import download_models


class ModelCatalogTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lock = json.loads((ROOT / "dependencies.json").read_text(encoding="utf-8"))["model"]

    def test_sources_are_pinned_and_ordered(self):
        sources = self.lock["download_sources"]
        self.assertEqual([source["id"] for source in sources], ["huggingface", "modelscope"])
        self.assertRegex(self.lock["revision"], r"^[0-9a-f]{40}$")
        self.assertRegex(sources[1]["revision"], r"^[0-9a-f]{40}$")
        self.assertNotEqual(sources[1]["revision"], self.lock["revision"])

    def test_packages_have_complete_integrity_metadata(self):
        self.assertEqual(set(self.lock["packages"]), {"model", "base"})
        for package in self.lock["packages"].values():
            self.assertGreater(package["size"], 0)
            self.assertRegex(package["sha256"], r"^[0-9a-f]{64}$")
            self.assertTrue(package["path"].endswith(".zip"))

    def test_urls_use_each_repository_revision(self):
        repo = self.lock["repository"]
        mirror = self.lock["download_sources"][1]
        for package in self.lock["packages"].values():
            urls = [url for url, _ in download_models.download_sources(self.lock, package)]
            self.assertEqual(urls, [
                f"https://huggingface.co/{repo}/resolve/{self.lock['revision']}/{package['path']}",
                f"https://modelscope.cn/models/{repo}/resolve/{mirror['revision']}/{package['path']}",
            ])

    def test_prepare_falls_back_to_modelscope_after_connection_failure(self):
        manifest = b'{"kind":"model"}'
        archive = io.BytesIO()
        with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_ZSTANDARD) as output:
            output.writestr("manifest.json", manifest)
        data = archive.getvalue()
        package = {"path": "models/test.zip", "size": len(data), "sha256": hashlib.sha256(data).hexdigest()}
        lock = {**self.lock, "packages": {"model": package}}
        responses = [URLError("offline"), io.BytesIO(data)]
        with tempfile.TemporaryDirectory() as root, patch("urllib.request.urlopen", side_effect=responses) as opened:
            download_models.prepare(lock, Path(root))
            self.assertEqual((Path(root) / "model/manifest.json").read_bytes(), manifest)
        urls = [request.args[0] for request in opened.call_args_list]
        self.assertEqual(urls, [url for url, _ in download_models.download_sources(lock, package)])


if __name__ == "__main__":
    unittest.main()
