# Memory and resource lifetime review for 4.9.191

These items are follow-up audit targets from the 4.9.161–4.9.175 replay. The stable fixes below are included. Their wider vendor call paths and runtime behavior remain to be checked.

| Source and patch | Follow-up |
| --- | --- |
| `net/ipv4/inet_connection_sock.c`, `net/ipv4/tcp_input.c`, `net/ipv4/syncookies.c`, `net/mptcp/mptcp_ctrl.c` · stable `40852d58feb5`, `83fe8732906d` | Check request and socket references across both plain TCP and MPTCP when Fast Open or a SYN-cookie child is rejected during listener shutdown. Cover the master subflow lock and ensure subflow teardown releases the Fast Open request once. |
| `drivers/iio/adc/exynos_adc.c` · stable `ffe5a9920394`, local `f1f97dcb7` | The replay corrected the optional input teardown, a managed IRQ manually freed with the wrong API, and the missing IIO unregister after child population failure. Verify partial probe and unbind ordering with the vendor clock and access callbacks. |
| `crypto/ahash.c` · stable `38605cc68bc6` | Check that FIPS failure during an already-mapped hash walk returns the denial after releasing the active mapping, including the atomic mapping path. Check page-boundary progression with an unaligned scatterlist. |
| `mm/cma.c` · stable `dcd85a719b63` | Review reservation ownership through the named Samsung CMA, reserved-memory and RBIN call sites. Only the path acquiring a new memblock reservation should release it on initialization failure. |
| `drivers/scsi/sd.c` · stable `6c6e8cc1b44b` | Review the final device reference, queue drain and completion access to disk private data on both legacy and blk-mq paths, particularly with removable USB storage and SCSI recovery. |
| `mm/page_alloc.c` · stable `484e89a9a783` | Audit page-fragment reference bias across cache drain, fragment reuse and final put. The fix accounts for the upper bound on fragments from a single page. |
| `drivers/usb/core/hub.c`, `drivers/usb/core/config.c` · stable `69697675d318`, `0f8d02d28721` | Verify that reset failure, logical disconnect and re-enumeration agree on the descriptor count that sized the configuration arrays. Retained Samsung loop bounds are a second check. |
| `drivers/usb/gadget/function/f_fs.c` · stable `49145924e804` | Check that Exynos DWC3 dequeue always delivers the documented completion before synchronous FunctionFS I/O releases its stack completion or buffers. |
| `kernel/irq/manage.c` · stable `3df0c56eb9dc` and follow-up `cc24d74e50d2` | The follow-up fixes both unconsumed references. Audit vendor callback lifetime and notifier replacement with pending or running work. |
