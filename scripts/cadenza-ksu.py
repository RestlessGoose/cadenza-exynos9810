#!/usr/bin/env python3
"""Stage the pinned downstream KernelSU tree without modifying the checkout."""
import hashlib
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
repo = root / 'KernelSU-Next'
# Refuse accidental re-pins to the source-editing upstream Kbuild.
expected = '3f1f9902ed9d3818a907e6dcf78cbc3f2f6e0bcf'


def digest(file):
    return hashlib.sha256(file.read_bytes()).hexdigest()


def check(ok, message):
    if not ok:
        sys.exit('KernelSU: ' + message)


def verify():
    check((repo / '.git').exists(), 'run git submodule update --init --checkout -- KernelSU-Next')
    index = subprocess.check_output(['git', '-C', root, 'ls-files', '--stage', '--',
                                     'KernelSU-Next']).decode().split()
    check(len(index) == 4 and index[0] == '160000' and index[2:] == ['0', 'KernelSU-Next'],
          'missing or ambiguous gitlink')
    check((root / 'drivers/kernelsu').resolve() == repo / 'kernel', 'invalid driver link')
    revision = subprocess.check_output(['git', '-C', repo, 'rev-parse', 'HEAD']).decode().strip()
    check(revision == index[1] == expected, 'wrong submodule revision')
    check(not subprocess.check_output(['git', '-C', repo, 'status', '--porcelain']),
          'expected a clean submodule')
    return revision


def contents(directory):
    return {f.relative_to(directory): digest(f) for f in directory.rglob('*') if f.is_file()}


def stage(obj, revision):
    check(obj != repo and repo not in obj.parents, 'use a separate output directory')
    obj.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=obj) as temp:
        tree = Path(temp)
        archive = subprocess.check_output(['git', '-C', repo, 'archive', revision,
                                           'kernel', 'uapi'])
        subprocess.run(['tar', '-xf', '-'], input=archive, cwd=tree, check=True)
        link = tree / 'kernel/include/uapi'
        link.unlink()
        (tree / 'uapi').rename(link)
        dest = obj / '.cadenza-src'
        check(not dest.is_symlink(), 'unexpected output symlink')
        if dest.exists() and contents(dest) == contents(tree / 'kernel'):
            return dest
        if dest.exists():
            shutil.rmtree(dest)
        (tree / 'kernel').rename(dest)
        return dest


pin = verify()
if len(sys.argv) == 2:
    print(stage(Path(sys.argv[1]).resolve(), pin))
