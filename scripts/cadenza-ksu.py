#!/usr/bin/env python3
"""Stage the pinned CrownTrail adapter without modifying the submodule."""
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
repo = root / 'KernelSU-Next'
patches = root / 'scripts/ksu-patches'
manifest = json.loads((patches / 'legacy-34-manifest.json').read_text())
donor = patches / 'legacy-34-exynos9810.patch'
local = patches / 'cadenza.patch'
uapi5 = patches / 'uapi5-compat.patch'
seccomp_compat = patches / 'legacy-seccomp-compat.patch'
selinux_compat = patches / 'legacy-selinux-compat.patch'


def digest(file):
    return hashlib.sha256(file.read_bytes()).hexdigest()


def check(ok, message):
    if not ok:
        sys.exit('KernelSU: ' + message)


def verify():
    check((repo / '.git').exists(), 'run git submodule update --init --checkout -- KernelSU-Next')
    index = subprocess.check_output(['git', '-C', root, 'ls-files', '--stage', '--',
                                     'KernelSU-Next']).decode().split()
    check(index == ['160000', manifest['revision'], '0', 'KernelSU-Next'],
          'indexed gitlink does not match the adapter')
    check((root / 'drivers/kernelsu').resolve() == repo / 'kernel', 'invalid driver link')
    revision = subprocess.check_output(['git', '-C', repo, 'rev-parse', 'HEAD']).decode().strip()
    check(revision == manifest['revision'], 'wrong submodule revision')
    check(not subprocess.check_output(['git', '-C', repo, 'status', '--porcelain']),
          'expected a clean submodule')
    check(digest(donor) == manifest['patch_sha256'], 'donor patch checksum mismatch')
    check(digest(uapi5) == manifest['uapi5_patch_sha256'], 'UAPI 5 patch checksum mismatch')
    check(digest(seccomp_compat) == manifest['seccomp_compat_patch_sha256'],
          'seccomp compatibility patch checksum mismatch')
    check(digest(selinux_compat) == manifest['selinux_compat_patch_sha256'],
          'SELinux compatibility patch checksum mismatch')


def contents(directory):
    return {f.relative_to(directory): digest(f) for f in directory.rglob('*') if f.is_file()}


def stage(obj):
    check(obj != repo and repo not in obj.parents, 'use a separate output directory')
    obj.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=obj) as temp:
        tree = Path(temp)
        archive = subprocess.check_output(['git', '-C', repo, 'archive', manifest['revision'],
                                           'kernel', 'uapi'])
        subprocess.run(['tar', '-xf', '-'], input=archive, cwd=tree, check=True)
        link = tree / 'kernel/include/uapi'
        link.unlink()
        (tree / 'uapi').rename(link)
        for state, patch in [('base', donor), ('patched', local)]:
            for name, hashes in manifest['files'].items():
                check(digest(tree / name) == hashes[state], state + ' mismatch for ' + name)
            subprocess.run(['patch', '--batch', '--fuzz=0', '-s', '-p1', '-i', patch],
                           cwd=tree, check=True, stdout=sys.stderr)
        # Apply UAPI 5 compatibility patch after existing patches
        subprocess.run(['patch', '--batch', '--fuzz=0', '-s', '-p1', '-i', uapi5],
                       cwd=tree, check=True, stdout=sys.stderr)
        # Verify the UAPI 5 patch was applied correctly
        for name, hashes in manifest['uapi5_files'].items():
            check(digest(tree / name) == hashes['patched'], 'UAPI 5 mismatch for ' + name)
        # Apply legacy seccomp compatibility patch
        subprocess.run(['patch', '--batch', '--fuzz=0', '-s', '-p1', '-i', seccomp_compat],
                       cwd=tree, check=True, stdout=sys.stderr)
        # Apply legacy SELinux compatibility patch
        subprocess.run(['patch', '--batch', '--fuzz=0', '-s', '-p1', '-i', selinux_compat],
                       cwd=tree, check=True, stdout=sys.stderr)
        dest = obj / '.cadenza-src'
        check(not dest.is_symlink(), 'unexpected output symlink')
        if dest.exists() and contents(dest) == contents(tree / 'kernel'):
            return dest
        if dest.exists():
            shutil.rmtree(dest)
        (tree / 'kernel').rename(dest)
        return dest


verify()
if len(sys.argv) == 2:
    print(stage(Path(sys.argv[1]).resolve()))
