Cadenza Note9 F2FS validation

Build the Android executables and launcher with

    scripts/f2fs-validation/build.sh /path/to/package

The launcher runs as root on FloydROM. Primary runs correctness, features and
benchmark in that order. Each suite has its own 384 MiB scratch image, created
on storage with at least 1 GiB free. The separate stress profile repeats the
contention tests and can wait until a primary result warrants it. A suite
stops at its first failed prerequisite. The launcher continues independent
suites after verified cleanup. It reports stranded scratch resources rather
than forcibly detaching or lazily unmounting them.

Only verified free loop devices are attached. Nested loop DIO uses a pinned
sparse file inside the scratch F2FS instance. Existing RAM Plus and userdata
mounts are outside the test. The feature suite edits the raw superblock
copies of its own unmounted, checksummed scratch image. Offline fsck uses
the ROM tool in dry-run mode after unmount.

Expected results

- During a pause, both fresh views select the same retained checkpoint
  throughout the workload. A read-only remount recovers the original marker
  and original backing file. A successful re-enable persists later writes
  and their quota charges. Rejected resumes and unusable-block caps preserve
  the previous mode.
- Both user and group quota charges return to baseline after orphan
  recovery. Native and, where executable, AArch32 fsxattr calls agree.
  Project inheritance and quota transfer persist with exact data and
  accounting. An unchanged checkpoint version isolates fsync roll-forward.
  A newer checkpoint still permits persistence validation.
- Concurrent writes and fsyncs persist both independent files. GC and
  range changes preserve the expected bytes and holes. FIEMAP addresses
  sampled after successful pinning stay fixed while pinned. The log
  distinguishes attempted GC from confirmed pinned victims. The discard
  test verifies replacement data and separately reports whether address
  reuse was observed within the concurrent FITRIM workload.
- Sparse direct writes expose exactly the completed size and leave holes
  zero-filled. The disposable RAM Plus analogue allocates on demand,
  survives the expected rollback and reattaches with the original contents.
- Samsung's valid-node ioctl observes new inode nodes. The kernel can
  recover a bad superblock CRC from the other copy. A CRC-valid
  unsupported secondary copy refuses both read-only and read-write mount,
  leaving both raw pages byte-identical.

Benchmark interpretation

Metrics use CLOCK_MONOTONIC nanoseconds and nearest-rank p50, p95, p99 and
maximum. Sample counts, bytes per operation and the total sample window
are printed. Buffered writes measure the syscall plus a separately timed
batch fsync. Buffered reads are cache-eligible. The sequential pass is
secondary. Background writeback and successful foreground GC have
timestamped windows. Only foreground operations that overlap those windows
contribute to the corresponding latency summaries.

The benchmark uses FloydROM's F2FS data options for discard, user/group
quotas, fsync_mode=nobarrier, reserve_root and resgid on the scratch mount.
Correctness additionally enables project quotas and uses a smaller root
reserve for bounded pressure. Effective options and occupancy are logged.
The launcher captures affinity context, governor/frequency and available
thermal readings without changing them. CPU allowance is reported rather
than pinning a task. Debugfs counters are sampled only when already
available. Iostat, dirty segments, writeback, GC, checkpoint and discard
backlog snapshots complement separate synchronous FITRIM results.

Loop writes and the staging mount block device's completed writes and
512-byte sectors are reported separately from requested logical write
bytes and F2FS I/O counters. The staging count includes unrelated work.
Neither count measures physical flash programming or NAND amplification.
The nested backing filesystem and loop introduce overhead, and this is
not a native userdata benchmark or a before/after kernel comparison.
