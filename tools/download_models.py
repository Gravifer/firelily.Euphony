#!/usr/bin/env python3
"""Fetch the pinned model and dictionary for release tests (Python 3.14+)."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import tempfile
import urllib.request
import zipfile

ROOT = Path(__file__).resolve().parents[1]


def download_sources(lock, package):
    sources = lock.get("download_sources") or [{
        "id": "huggingface",
        "label": "Hugging Face",
        "base_url": "https://huggingface.co/{repository}/resolve/{revision}",
    }]
    for source in sources:
        revision = source.get("revision", lock["revision"])
        base = source["base_url"].format(repository=lock["repository"], revision=revision)
        url = f"{base.rstrip('/')}/{package['path']}"
        yield url, source.get("label", source["id"])


def prepare(lock, target):
    if not hasattr(zipfile, "ZIP_ZSTANDARD"):
        raise SystemExit("ZIP/Zstd extraction requires Python 3.14+")
    target.mkdir(parents=True, exist_ok=True)
    for directory, package in lock["packages"].items():
        failures = []
        for url, source_label in download_sources(lock, package):
            try:
                with tempfile.TemporaryFile(dir=target.parent) as archive:
                    with urllib.request.urlopen(url, timeout=120) as source:
                        while block := source.read(1 << 20):
                            if archive.tell() + len(block) > package["size"]:
                                raise ValueError("Oversized release fixture")
                            archive.write(block)
                    archive.seek(0)
                    if hashlib.file_digest(archive, "sha256").hexdigest() != package["sha256"]:
                        raise ValueError("Release fixture checksum mismatch")
                    with tempfile.TemporaryDirectory(dir=target, prefix=f".{directory}-") as staging:
                        with zipfile.ZipFile(archive) as z:
                            z.extractall(staging)
                        destination = target / directory
                        if destination.exists():
                            shutil.rmtree(destination)
                        Path(staging).replace(destination)
                break
            except Exception as error:
                failures.append(f"{source_label}: {error}")
        else:
            raise RuntimeError("Unable to download the pinned model package from any source\n" + "\n".join(failures))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    lock = json.loads((ROOT / "dependencies.json").read_text(encoding="utf-8"))["model"]
    parser.add_argument("--output", type=Path, default=ROOT / ".cache/models")
    output = parser.parse_args().output.resolve()
    prepare(lock, output)
    print(output)
