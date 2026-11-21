# Memory and resource lifetime follow-ups for 4.9.191

These are audit targets from the replay. The listed source changes are integrated. The remaining questions concern lifetimes across subsystem boundaries.

| Source and stable commit | Follow-up |
| --- | --- |
| `mm/zsmalloc.c` · `0e7e2730da7c` | Check that every last-subpage migration or putback accounts for its isolated zspage once. Review teardown with delayed freeing and verify page-chain stability between removal from the empty list and acquisition of all page locks. |
| `drivers/android/binder_alloc.c`, `fs/userfaultfd.c` · `16903f1a5ba7`, `88bc983a6191` | Follow Binder's mapping and shrinker-held page references during coredump and VMA close. Check that concurrent userfaultfd release drops VMA context references before waking waiters and freeing the context. |
| `mm/cma.c`, `drivers/staging/android/ion/ion_cma_heap.c`, `drivers/staging/android/ion/ion_rbin_heap.c` · `8f759452ba7c`, `ad2041109001` | Check the Exynos fixed reserved region and ION heap failure path when no CMA bitmap or usable fixed region is available. Check that rounded protected allocations use the same page count on release. |
| `drivers/usb/gadget/function/u_ether.c` · `f1052d05ec5a` | The port lock now covers RX size reads. Check ownership after the lock is dropped, particularly endpoint disable, queued requests and Samsung multipacket disconnect paths. |
| `drivers/scsi/ufs/ufshcd.c` · `e6c2b0a5bb7e`, `48c44d371983` | Review async scan and devfreq teardown around runtime PM changes. Verify that timeout and late completion cannot retain an old query destination or touch host data after the final reference is dropped. |
