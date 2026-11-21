# Clean Linux 4.9.150 checkpoint

The `checkpoint/4.9.150` branch points to `c8f967d76cfd721df49aa3fcf85522ae15854770`. Its parent is the original integrated checkpoint `0cc00ea8a218531e4069edba432c3408be253718`. The stable release ledger is `stable-4.9.150.tsv`.

The additional Samsung compatibility commit fixes a self-flush introduced by Cadenza's adaptation of stable commit `0967f4de8e46f8e0767855ef5320feeffd3bc2de` in `96c171696ae57e4ea92b8f2265e3f61fc3dd668e`. Exynos's post-Hibern8 callback issues a synchronous UIC command on its own ungate worker. The worker can take the normal clock reference with clocks on without waiting for its own completion. Other callers still synchronize with ungate work or retry asynchronously.

The user reported that the diagnostic build at `9efcad7d3140e1df7a5455ef8c5628568da84203` passed FMP/FIPS and reached Android system_server on the Galaxy Note9. The clean checkpoint has static validation. Its source delta from the original integrated checkpoint is confined to the functional change in `drivers/scsi/ufs/ufshcd.c`. The diagnostic commits remain on their historical branches.
