#!/usr/bin/env python3
"""Compile selected Cadenza functions and commit control-flow excerpts with I/O stubs.

Run from any working directory. The adjacent fixtures.c.in supplies the test doubles.
"""
import pathlib
import subprocess
import os
import shlex
import tempfile

here = pathlib.Path(__file__).resolve().parent
repo = here.parents[2]
os.chdir(repo)

work = tempfile.TemporaryDirectory(prefix="cadenza-ext4-i-")
scratch = pathlib.Path(work.name)
cc = shlex.split(os.environ.get("CC", "cc"))


def source(path):
    return pathlib.Path(path).read_text()

journal = source('fs/jbd2/journal.c')
checkpoint = source('fs/jbd2/checkpoint.c')
commit = source('fs/jbd2/commit.c')
transaction = source('fs/jbd2/transaction.c')
inode = source('fs/ext4/inode.c')
header = source('include/linux/jbd2.h')

def extract(text, *declarations):
    chunks = []
    for decl in declarations:
        start = text.index('\n' + decl + '(') + 1
        stop = text.index('\n}', start) + 2
        chunks.append(text[start:stop])
    return '\n\n'.join(chunks)

pre = commit[commit.index('\n\tif ((commit_transaction->t_need_data_flush'):
             commit.index('\n\tblk_finish_plug', commit.index('\n\tif ((commit_transaction->t_need_data_flush'))]
post_begin = commit.index('\n\tif (!err && !jbd2_has_feature_async_commit')
post = commit[post_begin:commit.index('\n\t/* End of a transaction!', post_begin)]
metadata_check = commit.index('while (!list_empty(&io_bufs))')
completion_error = commit[commit.index('\n\t\tif (unlikely(!buffer_uptodate(bh))', metadata_check):
                          commit.index('\n\t\tjbd2_unfile_log_bh(bh);', metadata_check)]
parts = {
    '@TID@': extract(header, 'static inline int tid_gt', 'static inline int tid_geq'),
    '@JOURNAL@': extract(journal, 'static void jbd2_end_superblock_write',
                         'static int jbd2_write_superblock', 'static int jbd2_write_superblock_tail',
                         'int jbd2_journal_update_sb_log_tail', 'static int jbd2_mark_journal_empty',
                         'void jbd2_journal_update_sb_errno', 'static void __journal_abort_soft',
                         'void jbd2_journal_abort', 'int __jbd2_update_log_tail',
                         'void jbd2_update_log_tail', 'int jbd2_complete_transaction'),
    '@FEATURES@': extract(journal, 'int jbd2_journal_set_features ', 'void jbd2_journal_clear_features'),
    '@CHECKPOINT@': extract(checkpoint, 'int jbd2_cleanup_journal_tail', 'void __jbd2_log_wait_for_space'),
    '@INODE@': extract(inode, 'static void ext4_wait_for_tail_page_commit'),
    '@METADATA@': extract(journal, 'int jbd2_journal_write_metadata_buffer'),
    '@DIRTY@': extract(transaction, 'int jbd2_journal_dirty_metadata'),
    '@COMMIT_RECORD@': extract(commit, 'static int journal_submit_commit_record',
                               'static int journal_wait_on_commit_record'),
    '@COMMIT_PRE@': pre,
    '@COMMIT_COMPLETION_ERROR@': completion_error,
    '@COMMIT_POST@': post,
}
translation = (here / 'fixtures.c.in').read_text()
for marker, code in parts.items():
    assert translation.count(marker) == 1, marker
    translation = translation.replace(marker, code)
test_c = scratch / 'fixtures.generated.c'
test_c.write_text(translation)
binary = scratch / 'fixtures'
subprocess.run([*cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                '-g', '-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-pie', '-no-pie',
                str(test_c), '-o', str(binary)], check=True)
subprocess.run([str(binary)], check=True, timeout=15)

work.cleanup()
