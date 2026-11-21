# Linux 4.9.161–4.9.175 integration

The replay starts at `upstream/4.9.160` (`2f6bb4d43a5d0cd732955e89242ee80c32151b5a`). The user reported a successful build and boot of that checkpoint on the Galaxy Note9. The official stable range is `badcc565e126a82d71489937307bf06c426725a9..bb4f008d1e075986888ad01579c21f79b62f5775`, verified against the stable release tags.

The per-release TSV ledgers cover all 864 stable records in upstream order, including 15 release markers. There were 813 unchanged applications, 36 adaptations, 14 already-present changes and one inapplicable change. The inapplicable patch affects an MSM8996 device-tree file that is absent. No stable entries remain unresolved. The MPTCP request ownership change `83fe8732906d` and the typed file-max lower bound `3141fcc89f66` were included with their earlier dependent changes to avoid unsafe intermediate states. Both follow-ups are accounted for at their official positions.

## Samsung adaptations and correctness follow-ups

- Exynos GIC register access preserves the Samsung barriers, and ARM64 exception handling retains the Samsung crash reporting hooks. The UBSAN ABI change preserves the Samsung report callbacks. UBSAN is disabled in the shipping configuration.
- ION retains Samsung's order-4 allocation policy. CMA rollback releases only newly acquired reservations. The Samsung ADC teardown now balances IIO registration and managed IRQ ownership after failure or removal.
- FIPS hash-walk denial releases active mappings. SELinux retains KDP checks and the tracefs genfs exception while preventing relabeling on context mounts. F2FS validates all checkpoint node/data segment pairs, and the EXT4 norecovery check covers Samsung's secure trim ioctl.
- The UFS self-flush fix `c8f967d76cfd721df49aa3fcf85522ae15854770` remains intact. The only UFS diff is stable `321c5ade5a06`, which selects the UTRD command type. The hold/release logic, ungate worker and UIC submission code match 4.9.160.
- Two targeted correctness follow-ups are recorded separately from the replay totals. `508f718cd83ae099ec7df6e96dcdfdd42190a93e` ports stable `cc24d74e50d21050fa9e8dcee2ef6460dca0d798` to fix the IRQ affinity notifier reference leaks. `27f96764c00ccb504f4850564399d21a58aa648a` adapts stable `95b526e711aef9df03990f0c7afbbbf30f88a1d9` so a SCSI device revalidation clears a previously accepted I/O hint once it is invalid. The release remains 4.9.175.

## Validation status

Source-only validation checked the complete ledger against the official commit order and verified upstream author identity, author date and stable provenance on all applied changes. The final tree passed `git diff --check`. The crownlte defconfig, DT sources, boot template, build script, CFP tooling and FMP/FIPS driver sources match the hardware-working checkpoint. No temporary `CADENZA_DIAG` instrumentation survives.

4.9.175 compilation, packaging and hardware validation remain pending. Early ARM64 boot, FMP/FIPS, F2FS mounting, UFS suspend/resume, and MPTCP listener teardown are the main runtime checks. The [memory and resource review](memory-review-4.9.175.md) records specific items to revisit at 4.9.191.
