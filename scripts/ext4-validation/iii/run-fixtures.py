#!/usr/bin/env python3
from pathlib import Path
import subprocess
import os
import shlex
import tempfile

here = Path(__file__).resolve().parent
repo = here.parents[2]
os.chdir(repo)

work = tempfile.TemporaryDirectory(prefix="cadenza-ext4-iii-")
scratch = Path(work.name)

template = (here / "fixtures.c.in").read_text()

def extract(file, signature):
    source = Path(file).read_text()
    start = source.index(signature)
    end = source.index("\n}", start) + 2
    return source[start:end]

def from_ext4(file, signature):
    return extract("fs/ext4/" + file, signature)

trim = [
    ("mballoc.c", "static ext4_grpblk_t ext4_trim_group_clusters("),
    ("mballoc.c", "static inline int ext4_issue_discard("),
    ("mballoc.c", "void ext4_process_freed_data("),
    ("mballoc.c", "static int ext4_trim_extent("),
    ("mballoc.c", "static ext4_grpblk_t\next4_trim_all_free("),
    ("mballoc.c", "int ext4_trim_fs("),
]
meta = [
    ("xattr.c", "static int\next4_xattr_check_names("),
    ("xattr.c", "int ext4_xattr_check_inode("),
    ("inline.c", "static int get_max_inline_xattr_value_size("),
    ("inline.c", "static int ext4_update_inline_data("),
    ("ext4.h", "static inline unsigned int\next4_rec_len_from_disk("),
    ("namei.c", "static struct ext4_dir_entry_tail *get_dirent_tail("),
    ("namei.c", "static struct dx_countlimit *get_dx_countlimit("),
    ("extents.c", "static int ext4_ext_insert_index("),
    ("super.c", "static __le16 ext4_group_desc_csum(struct super_block *sb, __u32 block_group,"),
]
for marker, functions in (("TRIM", trim), ("META", meta)):
    template = template.replace("@" + marker + "@", "\n".join(from_ext4(*f) for f in functions))
remount = from_ext4("super.c", "static int ext4_remount(struct super_block *sb, int *flags, char *data)\n{")
template = template.replace("@RESUME@", from_ext4("super.c", "static int ext4_resume_quotas("))
template = template.replace("@RESTORE@", remount[remount.index("restore_opts:"):remount.rindex("\n}")])
template = template.replace("@SYNC@", from_ext4("super.c", "static int ext4_sync_fs(struct super_block *sb, int wait)\n{"))
retire = from_ext4("mballoc.c", "static void ext4_free_data_in_buddy(")
assert "if (!aborted)\n\t\tmb_free_blocks(" in retire
free = from_ext4("mballoc.c", "static void mb_free_blocks(")
template = template.replace("@INVALIDATE@", free[free.index("\tif (!trim_done)"):free.index("\n\n\tmb_check_buddy")])
immediate = from_ext4("mballoc.c", "void ext4_free_blocks(")
start = immediate.index("err = ext4_issue_discard")
assert "count_clusters" in immediate[start:immediate.index(";", start)]
template = template.replace("@RECOVERY@", from_ext4("super.c", "static int ext4_mark_recovery_complete(struct super_block *sb)\n{"))
template = template.replace("@SETUP_SUPER@", from_ext4("super.c", "static int ext4_setup_super("))
mount = Path("fs/ext4/super.c").read_text()
start = mount.index("\terr = ext4_setup_super(sb, es, sb->s_flags & MS_RDONLY);")
end = mount.index("\n\n", start)
template = template.replace("@MOUNT_ADMIT@", mount[start:end])
start = remount.index("\t\t\terr = ext4_setup_super(sb, es, 0);")
end = remount.index("\n", remount.index("sb->s_flags &= ~MS_RDONLY;", start))
template = template.replace("@REMOUNT_ADMIT@", remount[start:end])
target = scratch / "fixtures.generated.c"
target.write_text(template)
cc = shlex.split(os.environ.get("CC", "clang"))
for bits in (12, 16):
    binary = scratch / f"fixtures-{bits}"
    subprocess.run([*cc, "-std=gnu11", "-O1", "-g", "-fno-omit-frame-pointer",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    f"-DFIXTURE_PAGE_BITS={bits}", str(target), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True, timeout=15)

work.cleanup()
