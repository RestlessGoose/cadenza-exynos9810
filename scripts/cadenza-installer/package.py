#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build and compare recovery archives from this invocation's validated images."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import zipfile

HERE = Path(__file__).resolve().parent
META = "META-INF/com/google/android/"
NAMES = [board + region + ".img"
         for board in ("crownlte", "starlte", "star2lte")
         for region in ("", "-kor")]
REFERENCE = NAMES[0]
LIMIT = 64 << 20


def metadata(path):
    size = path.stat().st_size
    if not 0 < size <= LIMIT or path.is_symlink():
        raise ValueError(f"invalid payload {path}")
    return {"Size": size, "SHA256": hashlib.sha256(path.read_bytes()).hexdigest()}


def archive(path, records, payloads):
    manifest = json.dumps(records, sort_keys=True, indent=2).encode()
    digest = hashlib.sha256(manifest).hexdigest()
    binary = path.parent / "update-binary"
    env = dict(os.environ, CGO_ENABLED="0", GOARCH="arm64", GOOS="linux",
               GOFLAGS="", GOWORK="off", GOTOOLCHAIN="local")
    subprocess.run(["go", "build", "-trimpath", "-buildvcs=false",
                    "-ldflags", f"-s -w -X main.manifestHash={digest}",
                    "-o", binary, "main.go", "patch.go"], cwd=HERE, env=env, check=True)
    if digest.encode() not in binary.read_bytes():
        raise ValueError("manifest digest missing from installer")
    binary.chmod(0o755)
    with zipfile.ZipFile(path, "w", compression=zipfile.ZIP_DEFLATED) as z:
        z.write(binary, META + "update-binary")
        z.writestr(META + "updater-script", "# Cadenza native recovery installer\n")
        z.writestr("manifest.json", manifest)
        z.write(HERE / "NOTICE", "NOTICE")
        for p in payloads:
            method = zipfile.ZIP_STORED if p.suffix == ".patch" else zipfile.ZIP_DEFLATED
            z.write(p, p.name, compress_type=method)
    with zipfile.ZipFile(path) as z:
        if z.testzip() is not None:
            raise ValueError(f"unreadable archive {path}")
    return path.stat().st_size


def package(images, work):
    source = [images / name for name in NAMES]
    records = {p.name: metadata(p) for p in source}
    if len({r["SHA256"] for r in records.values()}) != len(source):
        raise ValueError("duplicate target image")
    full, delta = work / "full.zip", work / "delta.zip"
    full_size = archive(full, records, source)
    print(f"Six DEFLATE images: {full_size} bytes", flush=True)
    patches = []
    for img in source[1:]:
        patch = work / img.with_suffix(".patch").name
        print(f"Generating and checking {patch.name}", flush=True)
        subprocess.run(["bsdiff", source[0], img, patch], check=True)
        check = work / "roundtrip"
        subprocess.run(["bspatch", source[0], check, patch], check=True)
        if metadata(check) != records[img.name]:
            raise ValueError(f"reconstruction mismatch for {img.name}")
        check.unlink()
        if patch.stat().st_size > LIMIT:
            print("Patch exceeds decoder limit, using full images")
            return full
        records[patch.name] = metadata(patch)
        patches.append(patch)
    delta_size = archive(delta, records, source[:1] + patches)
    print(f"Reference and five BSDIFF40 patches: {delta_size} bytes")
    return delta if delta_size < full_size else full


def verify(selected, images):
    with zipfile.ZipFile(selected) as z:
        digest = hashlib.sha256(z.read("manifest.json")).hexdigest()
        if digest.encode() not in z.read(META + "update-binary"):
            raise ValueError("archive manifest mismatch")
    env = dict(os.environ, CGO_ENABLED="0", GOFLAGS="", GOWORK="off",
               GOTOOLCHAIN="local", CADENZA_TEST_ZIP=str(selected.resolve()),
               CADENZA_TEST_IMAGES=str(images.resolve()), CADENZA_TEST_SHA256=digest)
    for key in ("GOARCH", "GOOS"):
        env.pop(key, None)
    subprocess.run(["go", "test", "-count=1", "main.go", "patch.go", "main_test.go"],
                   cwd=HERE, env=env, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("images", type=Path)
    parser.add_argument("destination", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=args.destination.resolve().parent) as tmp:
        selected = package(args.images, Path(tmp))
        print(f"Selected {selected.stem} layout")
        verify(selected, args.images)
        os.replace(selected, args.destination)


if __name__ == "__main__":
    main()
