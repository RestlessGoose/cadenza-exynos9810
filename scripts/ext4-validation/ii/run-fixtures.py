#!/usr/bin/env python3
"""Build source excerpts from this Cadenza checkout against host-side stubs."""
from pathlib import Path
import subprocess
import os
import shlex
import tempfile

here = Path(__file__).resolve().parent
repo = here.parents[2]
os.chdir(repo)

work = tempfile.TemporaryDirectory(prefix="cadenza-ext4-ii-")
scratch = Path(work.name)
cc = shlex.split(os.environ.get("CC", "cc"))


def source(per_file):
    return Path(f'fs/ext4/{per_file}.c').read_text()

def span(s, start, stop):
    a = s.index(start)
    return s[a:s.index(stop, a)]

def definition(s, name):
    marker = f'{name}('
    for i in range(len(s)):
        if not s.startswith(marker, i):
            continue
        a = s.rfind('\n', 0, i) + 1
        if s[a:i].lstrip().startswith(('ext4_', 'get_ext', 'static ', 'int ', 'void ')) or a == i:
            bound = s.index('{', i)
            if ';' in s[i:bound]:
                continue
            start = s[a:i]
            if not start:
                a = s.rfind('\n', 0, a - 1) + 1
            return s[a:s.index('\n}', bound) + 2]
    raise ValueError(name)

inode, indirect, mb, ext, move = map(source, ('inode', 'indirect', 'mballoc', 'extents', 'move_extent'))
split_alloc = span(span(ext, '/* allocate all needed blocks */', '/* initialize new leaf */'),
                   'for (a = 0;', '\n\n')
alloc_tail = span(mb, '/* Return the temporary claim once', 'trace_ext4_allocate_blocks')
alloc_publish = span(mb, '*errp = ext4_mb_mark_diskspace_used(ac, handle, &bitmap_updated);',
                     '} else {\n\t\t\tblock =')
split_cleanup = span(ext[ext.index('static int ext4_ext_split('):],
                     'cleanup:\n\tif (bh_locked)', '\n}')
prep = span(ext[ext.index('int ext4_insert_range('):],
            'path = ext4_find_extent(inode, offset_lblk, NULL, 0);', '\n\tdepth =')
movement = span(move, '/* Swap original branches with new branches */', '\n\t\to_start += cur_len;')
move_unwind = span(move[move.index('\next4_move_extents('):], 'if (*moved_len) {', '\n\n\text4_ext_drop_refs')
parts = {
    'RESERVE': definition(inode, 'ext4_da_update_reserve_space'),
    'IND_MAP': definition(indirect, 'ext4_ind_map_blocks'),
    'IND_FREE': definition(indirect, 'ext4_free_allocated_branch'),
    'NORMALIZE': definition(mb, 'ext4_mb_normalize_request'),
    'STRIPE': definition(mb, 'ext4_mb_stripe_clusters'),
    'GOAL': definition(mb, 'ext4_mb_find_by_goal'),
    'BEST': definition(mb, 'ext4_mb_try_best_found'),
    'PA_RANGE': span(mb[mb.index('\next4_mb_new_inode_pa('):],
                     'if (ac->ac_b_ex.fe_len < ac->ac_g_ex.fe_len)', '\n\n\t/* preallocation can change'),
    'ALLOC_PUBLISH': alloc_publish,
    'ALLOC_TAIL': alloc_tail,
    'PATH_DROP': definition(ext, 'ext4_ext_drop_refs'),
    'PATH_FIND': definition(ext, 'ext4_find_extent'),
    'SPLIT': definition(ext, 'ext4_split_extent_at'),
    'SPLIT_ALLOC': split_alloc,
    'SPLIT_CLEANUP': split_cleanup,
    'INSERT_LOOKUP': prep,
    'MOVE': movement,
    'MOVE_UNWIND': move_unwind,
}
assert ext.index('ret = PTR_ERR(path);', ext.index('int ext4_insert_range(')) < ext.index('i_size_write(inode, old_size + len);')
text = (here / 'fixtures.c.in').read_text()
for marker, part in parts.items():
    marker = '@' + marker + '@'
    assert text.count(marker) == 1, marker
    text = text.replace(marker, part)
c = scratch / 'fixtures.generated.c'
c.write_text(text)
app = scratch / 'fixtures'
subprocess.run([*cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                '-Wno-sign-compare', '-Wno-unused-label', '-Wno-unused-variable',
                '-g', '-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-pie', '-no-pie',
                str(c), '-o', str(app)], check=True)
subprocess.run([str(app)], check=True, timeout=15)

work.cleanup()
