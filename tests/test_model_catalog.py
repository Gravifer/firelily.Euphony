import json
from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[1]


class ModelCatalogTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lock = json.loads((ROOT / "dependencies.json").read_text(encoding="utf-8"))["model"]

    def test_sources_are_pinned_and_ordered(self):
        sources = self.lock["download_sources"]
        self.assertEqual([source["id"] for source in sources], ["huggingface", "modelscope"])
        self.assertEqual(sources[0]["base_url"], "https://huggingface.co/{repository}/resolve/{revision}")
        self.assertEqual(sources[1]["base_url"], "https://modelscope.cn/models/{repository}/resolve/{revision}")
        for source in sources:
            self.assertNotIn("main", source["base_url"])
            self.assertNotIn("latest", source["base_url"])
            self.assertIn("{repository}", source["base_url"])
            self.assertIn("{revision}", source["base_url"])

    def test_packages_have_complete_integrity_metadata(self):
        self.assertEqual(set(self.lock["packages"]), {"model", "base"})
        for package in self.lock["packages"].values():
            self.assertGreater(package["size"], 0)
            self.assertRegex(package["sha256"], r"^[0-9a-f]{64}$")
            self.assertTrue(package["path"].endswith(".zip"))

    def test_urls_use_the_locked_revision_and_package_paths(self):
        for source in self.lock["download_sources"]:
            base = source["base_url"].format(repository=self.lock["repository"], revision=self.lock["revision"])
            for package in self.lock["packages"].values():
                self.assertIn(self.lock["revision"], f"{base}/{package['path']}")
                self.assertTrue(f"{base}/{package['path']}".startswith("https://"))


if __name__ == "__main__":
    unittest.main()
