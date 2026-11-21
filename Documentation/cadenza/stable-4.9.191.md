# Cadenza Linux 4.9.176–4.9.191 integration

The replay starts from Cadenza 4.9.175 (`21e533f179d083dfe3aefc5734090977514aa606`). Commit `db93f7dab952595cc39ddcd18bac026d50b0c0ce` carries the Exynos UFC sysfs build fix from the user's working tree onto the integration branch. The official stable replay runs from `bb4f008d1e075986888ad01579c21f79b62f5775` (exclusive) to `bf489db05ebf7106dd77f79e6edabc45fc318416` (inclusive). The local 4.9.191 release marker is `b326fdfefa9545b32a7de137e83f9cbfe762b070`.

The per-release `stable-4.9.*.tsv` ledgers map all 1,216 commits in stable order. There are 1,163 applied unchanged, 31 adapted, 20 already present (11 verified by reverse application and 9 by source inspection), and 2 inapplicable. The two inapplicable commits only update absent Tegra210 device-tree nodes. All 16 release markers were applied. Validation was source-only.

## Platform adaptations

- ARM64 suspend saves `OSDLR_EL1` in an unused slot without changing Samsung's `TPIDR_EL1` and `SP_EL0` slots. The vDSO keeps its symbol-to-PFN conversion and full-width pointer check. Exynos MCT uses stable timer priority and hotplug ordering with the existing Samsung resume callback and DT timer roles.
- `faccessat()` uses the stable short-lived credential optimization with non-KDP configurations. The shipping RKP/KDP configuration keeps the original credential layout, protected refcounts and deferred release.
- Binder follows ACK `3042d20c3a8b` for coredump exclusion on page allocation. The userfaultfd release fix clears closing contexts even during a coredump and keeps Android anonymous VMA names when merging is allowed.
- The Exynos DesignWare MMC port leaves its timeout abort, FIFO reset and watchdog in place when allowing data transfer after non-timeout response errors. USB gadget Ethernet retains Samsung RX sizing while holding the port lock through the size calculation.
- TCP includes the 4.9.191 empty retransmit queue guard `669a50559acf` when introducing the helper in 4.9.189. zsmalloc includes the 4.9.191 no-compaction build fix `9ae4611431af` and the targeted missed-wakeup fix from upstream `afe8605ca45424629fdddfd85984b442c763dc47` (4.9.y `fdcd8b63eaf4`) with the destroy-pool change. The ledgers record the two in-range follow-ups when reached in official order.

## UFS compatibility fixes

Stable `e6c2b0a5bb7e` moves runtime PM enablement after successful initialization while retaining the Samsung policy and capability parsing. The earlier same-host ungate-worker self-flush guard from `c8f967d76cfd721df49aa3fcf85522ae15854770` remains intact. External clock-hold waiters, request accounting, UIC serialization and Hibern8 callbacks retain their existing paths.

Three follow-up commits from reviewing UFS probe and query changes sit outside the 1,216-commit replay count.

| Local commit | Reason |
| --- | --- |
| `696d2ed80de8c2c561c9133f23985b56e473ae13` | Bind the host before clock-gating sysfs and devfreq can look it up. Remove the Samsung monitor before dropping the host reference. Based on upstream `21ad0e49085deb22c094f91f9da57319a97188e4`. |
| `a751a0ceb3afeb93fd2c9ad43b4bafc3882f66e1` | Clear borrowed descriptor buffers on every command exit under `dev_cmd.lock` so the guard added by stable `48c44d371983` cannot mistake a stale pointer for an active destination. |
| `1dd2ab5bb2fe97e0d61d9b093347710eb1a5c389` | Unlink the Exynos PM QoS request when common probe fails before devres frees the allocation holding the request node. |
