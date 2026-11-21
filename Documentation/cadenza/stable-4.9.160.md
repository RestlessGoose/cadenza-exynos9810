# Linux 4.9.151–4.9.160 integration

The integration starts at the clean Samsung UFS checkpoint `checkpoint/4.9.150` (`c8f967d76cfd721df49aa3fcf85522ae15854770`). See [the checkpoint record](checkpoint-4.9.150.md) for the hardware result reported for the diagnostic build and the permanent fix retained here.

The official Linux stable range is `df6062688e387419f0e10ee1bef2e9cfd7795399..badcc565e126a82d71489937307bf06c426725a9`. Both endpoints match the peeled tags in Greg Kroah-Hartman's stable repository. The adjacent `stable-4.9.151.tsv` through `stable-4.9.160.tsv` files record all 428 commits in upstream order, including the ten release markers. There are 415 unchanged applications, nine adaptations, four already-present fixes and zero inapplicable or unresolved patches. An already-present row uses `-` in the local commit column because replay added no commit for that patch. Every applied or adapted entry retains the upstream author, author date and stable commit SHA.

## UFS and Samsung boot paths

The stable range has no change to `drivers/scsi/ufs/`. The same-host, synchronous, clocks-on exception in `ufshcd_hold()` is byte-identical to the clean 4.9.150 checkpoint. The SCSI runtime PM patch `1539a7b5651a` updates the request queue's PM status only after a successful resume and does not replace the UFS clock-hold fix. The FMP/FIPS sources, CFP scripts, crownlte defconfig and revision-26 DTS also match the clean checkpoint.

## Static validation and remaining tests

The ledgers were checked against official commit order and authorship, and the final tree passed `git diff --check`. `Makefile` reports 4.9.160 after the last stable patch. The source tree contains none of the temporary FMP, command-line or workqueue diagnostics. The crownlte DTS still gives `/system`, `/vendor` and `/odm` the `wait` flag.

The complete range has static validation only. Kernel compilation and Samsung GCC/CFP processing, FIPS integrity processing, boot packaging and hardware operation have not been tested for 4.9.160. The first hardware validation should cover early ARM64 boot and the FMP/FIPS probe, F2FS mount and normal operation, and storage I/O after suspend/resume.
