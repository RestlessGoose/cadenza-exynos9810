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
seccomp_compat = patches / 'legacy-seccomp-compat.patch'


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


def patch_uid_policy_compat(kernel_dir: Path):
    """Apply idempotent Linux < 4.16 compat shims to staged policy/uid_policy.c.

    Keep compat/kernel_compat.h out of uid_policy.c so kvmalloc_array()/kvfree()
    resolve to Cadenza's include/linux/mm.h backport.
    """
    uid_policy = kernel_dir / 'policy/uid_policy.c'
    if not uid_policy.exists():
        return

    original = uid_policy.read_text()
    text = original

    missing_includes = []
    if '#include <linux/kernel.h>' not in text:
        missing_includes.append('#include <linux/kernel.h>')
    if '#include <linux/version.h>' not in text:
        missing_includes.append('#include <linux/version.h>')
    if missing_includes:
        anchor = '#include <linux/fs.h>\n'
        check(anchor in text, 'missing fs.h anchor in policy/uid_policy.c')
        text = text.replace(anchor, anchor + ''.join(inc + '\n' for inc in missing_includes), 1)

    has_poll_t = 'typedef unsigned int __poll_t;' in text
    has_epollin = '#define EPOLLIN POLLIN' in text
    has_epollrdnorm = '#define EPOLLRDNORM POLLRDNORM' in text
    if not (has_poll_t and has_epollin and has_epollrdnorm):
        anchor = '#include <linux/uaccess.h>\n'
        check(anchor in text, 'missing uaccess.h anchor in policy/uid_policy.c')
        shim_lines = ['#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 16, 0)']
        if not has_poll_t:
            shim_lines.append('typedef unsigned int __poll_t;')
        if not has_epollin:
            shim_lines.append('#ifndef EPOLLIN')
            shim_lines.append('#define EPOLLIN POLLIN')
            shim_lines.append('#endif')
        if not has_epollrdnorm:
            shim_lines.append('#ifndef EPOLLRDNORM')
            shim_lines.append('#define EPOLLRDNORM POLLRDNORM')
            shim_lines.append('#endif')
        shim_lines.append('#endif')
        text = text.replace(anchor, anchor + '\n' + '\n'.join(shim_lines) + '\n', 1)

    if text != original:
        uid_policy.write_text(text)


def patch_file_wrapper_compat(kernel_dir: Path):
    """Allocate a private anon inode in staged infra/file_wrapper.c on Linux < 4.19.

    Without this, anon_inode_getfile() returns the kernel's global shared
    anon_inode_inode, so ksu_install_file_wrapper() overwrites i_mode, i_fop,
    and SELinux sid globally for every signalfd/epoll/eventfd in the system.
    """
    file_wrapper = kernel_dir / 'infra/file_wrapper.c'
    if not file_wrapper.exists():
        return

    original = file_wrapper.read_text()
    text = original

    old_init_if = (
        '#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 19, 0) &&                          \\\n'
        '\tLINUX_VERSION_CODE < KERNEL_VERSION(5, 16, 0)\n'
    )
    new_init_if = '#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 16, 0)\n'
    if new_init_if not in text:
        check(old_init_if in text, 'missing init guard anchor in infra/file_wrapper.c')
        text = text.replace(old_init_if, new_init_if, 1)

    old_fallback = (
        '#else\n'
        'struct file *ksu_anon_inode_create_getfile_compat(\n'
        '\tconst char *name, const struct file_operations *fops, void *priv,\n'
        '\tint flags, const struct inode *context_inode)\n'
        '{\n'
        '\treturn anon_inode_getfile(name, fops, priv, flags);\n'
        '}\n'
        '#endif\n'
    )
    new_fallback = (
        '#else\n'
        'static struct vfsmount *anon_inode_mnt __read_mostly;\n'
        '\n'
        'static struct file *ksu_anon_inode_create_getfile_compat(\n'
        '\tconst char *name, const struct file_operations *fops, void *priv,\n'
        '\tint flags, const struct inode *context_inode)\n'
        '{\n'
        '\tstruct qstr this = QSTR_INIT(name, strlen(name));\n'
        '\tstruct inode *inode;\n'
        '\tstruct path path;\n'
        '\tstruct file *file;\n'
        '\n'
        '\tif (unlikely(!anon_inode_mnt))\n'
        '\t\treturn ERR_PTR(-ENODEV);\n'
        '\n'
        '\tif (fops->owner && !try_module_get(fops->owner))\n'
        '\t\treturn ERR_PTR(-ENOENT);\n'
        '\n'
        '\tinode = alloc_anon_inode(anon_inode_mnt->mnt_sb);\n'
        '\tif (IS_ERR(inode)) {\n'
        '\t\tfile = ERR_CAST(inode);\n'
        '\t\tgoto err_module;\n'
        '\t}\n'
        '\n'
        '\tpath.dentry = d_alloc_pseudo(anon_inode_mnt->mnt_sb, &this);\n'
        '\tif (!path.dentry) {\n'
        '\t\tiput(inode);\n'
        '\t\tfile = ERR_PTR(-ENOMEM);\n'
        '\t\tgoto err_module;\n'
        '\t}\n'
        '\tpath.mnt = mntget(anon_inode_mnt);\n'
        '\td_instantiate(path.dentry, inode);\n'
        '\n'
        '\tfile = alloc_file(&path, OPEN_FMODE(flags), fops);\n'
        '\tif (IS_ERR(file))\n'
        '\t\tgoto err_dput;\n'
        '\n'
        '\tfile->f_mapping = inode->i_mapping;\n'
        '\tfile->f_flags = flags & (O_ACCMODE | O_NONBLOCK);\n'
        '\tfile->private_data = priv;\n'
        '\treturn file;\n'
        '\n'
        'err_dput:\n'
        '\tpath_put(&path);\n'
        'err_module:\n'
        '\tmodule_put(fops->owner);\n'
        '\treturn file;\n'
        '}\n'
        '#endif\n'
    )
    if 'd_alloc_pseudo(anon_inode_mnt->mnt_sb, &this)' not in text:
        check(old_fallback in text, 'missing <4.19 fallback anchor in infra/file_wrapper.c')
        text = text.replace(old_fallback, new_fallback, 1)

    if text != original:
        file_wrapper.write_text(text)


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
        # Apply legacy seccomp compatibility patch
        subprocess.run(['patch', '--batch', '--fuzz=0', '-s', '-p1', '-i', seccomp_compat],
                       cwd=tree, check=True, stdout=sys.stderr)
        patch_uid_policy_compat(tree / 'kernel')
        patch_file_wrapper_compat(tree / 'kernel')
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
