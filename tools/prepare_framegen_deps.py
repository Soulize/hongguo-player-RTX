"""Fetch pinned Intel XeSS and AMD FidelityFX build dependencies."""
from __future__ import annotations

import concurrent.futures
import base64
import json
import os
import urllib.parse
from pathlib import Path
import urllib.request
import zipfile

ROOT = Path(__file__).resolve().parent.parent
DEPS = ROOT / "build/deps"
FFX = DEPS / "fidelityfx-sdk-2.3.0"
XESS = DEPS / "xess-sdk-3.0.2"


def fetch(url: str, accept: str = "application/vnd.github+json") -> bytes:
    headers = {"User-Agent": "Hongguo-video-sdk", "Accept": accept}
    if urllib.parse.urlparse(url).hostname == 'api.github.com' and os.getenv('GITHUB_TOKEN'):
        headers['Authorization'] = 'Bearer ' + os.environ['GITHUB_TOKEN']
    request = urllib.request.Request(url, headers=headers)
    with urllib.request.urlopen(request, timeout=30) as response:
        return response.read()


def prepare() -> None:
    if not (XESS / "inc/xess_fg/xefg_swapchain_d3d12.h").is_file():
        cached = DEPS / "xessfg-study/XeSS_SDK_3.0.2.zip"
        if not cached.is_file():
            release = json.loads(fetch("https://api.github.com/repos/intel/xess/releases/tags/v3.0.2"))
            asset = next(a for a in release["assets"] if a["name"] == "XeSS_SDK_3.0.2.zip")
            cached.parent.mkdir(parents=True, exist_ok=True)
            cached.write_bytes(fetch(asset["url"], "application/octet-stream"))
        with zipfile.ZipFile(cached) as archive:
            archive.extractall(XESS)
    tree_cache = DEPS / "xessfg-study/fidelityfx-2.3.0-tree.json"
    tree = json.loads(tree_cache.read_text()) if tree_cache.is_file() else json.loads(fetch(
        "https://api.github.com/repos/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/git/trees/v2.3.0?recursive=1"))
    tree_cache.parent.mkdir(parents=True, exist_ok=True)
    if not tree_cache.is_file():
        tree_cache.write_text(json.dumps(tree), encoding="utf-8")
    prefixes = ("Kits/FidelityFX/api/include/", "Kits/FidelityFX/api/internal/",
                "Kits/FidelityFX/backend/", "Kits/FidelityFX/framegeneration/fsr3/")
    paths = [e["path"] for e in tree["tree"] if e["type"] == "blob" and
             (e["path"].startswith(prefixes) or e["path"] == "Kits/FidelityFX/docs/license.md")]

    def download(path: str) -> None:
        destination = FFX / path
        if destination.is_file():
            return
        url = "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/v2.3.0/" + path
        try:
            payload = fetch(url, "application/octet-stream")
        except (OSError, TimeoutError):
            entry = next(e for e in tree["tree"] if e["path"] == path)
            blob = json.loads(fetch("https://api.github.com/repos/GPUOpen-LibrariesAndSDKs/"
                "FidelityFX-SDK/git/blobs/" + entry["sha"]))
            payload = base64.b64decode(blob["content"])
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(payload)

    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
        list(pool.map(download, paths))
    print(f"XeSS SDK: {XESS}")
    print(f"FidelityFX SDK: {FFX} ({len(paths)} source files)")


if __name__ == "__main__":
    prepare()
