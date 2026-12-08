# TODO

Open items that need an owner decision or physical access before work can
continue. Evidence and background live in the linked docs.

## Needs physical access

- [x] **Hot-unplug, first pass (2026-10-12).** An idle pull and a
  mid-transfer pull both removed cleanly and re-attached to ACTIVE with no
  reboot. A double ring-stop warning was found and fixed
  (`kernel/verbs/README.md`, "Hot-unplug on hardware").
- [ ] **Hot-unplug, remaining cases.** Repeated pull/replug cycles; a pull
  during bring-up or handshake; powering a peer off instead of pulling; a long
  disconnect (minutes); a pull during staged-only traffic. Each needs someone at
  the machines, and the inactive-peer wedge can still need a power cycle.
- [ ] **Reboot soak.** On 2026-10-12 one reboot in 22 hung in late shutdown
  on max: kernel alive, no user space, Thunderbolt domain not yet torn down. The
  hardware watchdog did not reset it, so it took a power cycle. The cause was
  not captured. `strix_nhi` now quiesces at shutdown, and one simultaneous
  reboot with the capture armed was clean (`docs/ZEROCOPY_VERBS.md`, round
  seventeen). A soak of 20 or more reboots with `arm-shutdown-capture.sh` armed
  would either show the hang is gone or locate it, but every hang needs someone
  to power-cycle the host.

## Needs a design decision

- [x] **Low latency by default (2026-10-17).** Polling the control RX ring
  plus a keepalive, bounded to 50 ms after real traffic, are now the defaults:
  - 256 B round trip ~12-13 µs and 10 KiB exchange ~20-22 µs, even after
    compute gaps (they were 35 and 167 µs)
  - bulk at its best measured: SEND 1.1 GB/s, READ 0.86-0.89 GB/s with 0-4
    fallbacks
  - an idle host sends nothing

  The keepalive also fixed polling's bulk and READ regression; round twelve's
  natural READ stalls were the cold transmit path.
  `tools/scripts/strix-verbs-latency-profile.sh` (pinned FIFO poller) is
  optional, for the scheduler's outliers. `docs/ZEROCOPY_VERBS.md`, round
  nineteen.
- [x] **`gufo` TP2 on this stack (wire version 3, 2026-10-19).** RDMA WRITE
  with immediate, scatter-less receives, queues of 16, 256 MiB MRs, zero-copy
  messages to 64 MiB, retry counts of 7 and PSN 0. Qwen3.8 Flash-Next Q4 + MTP
  against the same binary on one host:
  - decode 54.5 against 44.0 tok/s (+24%)
  - prefill 1,000 against 1,720 tok/s (−42%), because it is bandwidth-bound

  `docs/ZEROCOPY_VERBS.md`, round twenty.
- [x] **perftest (2026-10-23).** Every `ib_{write,send,read}_{lat,bw}` runs
  with default flags plus `-x 0` (and `-I 0` except READ). Three fixes:
  - an RTR hop limit of any value
  - optional MR access bits (relaxed ordering) ignored, as the verbs API
    allows
  - a QP in RTR pairs and responds, with the responder's own recovery timed by
    a 67 ms timeout and 7 retries until RTS sets its own

  Round twenty-one's comparison table.
- [x] **gufo's RoCE v2 GID check (2026-12-08).** For an Ethernet link layer
  gufo required a RoCE v2 GID even when `--tp-gid-index` names one; ours is
  IB-typed, so it ran with a 4-line patch to `SelectGid`
  (`tools/gufo/0001-tp2-accept-an-explicit-non-RoCE-v2-GID.patch`), now opened
  upstream as [neuhaus/gufo#22](https://github.com/neuhaus/gufo/pull/22): an
  explicit index accepts any type but RoCE v1. Rejected alternatives:
  - Report an InfiniBand link layer instead, which also changes gufo's hop
    limit (1, which we would have to accept) and every consumer's view.
  - Claim RoCE v2, which would make the core resolve a MAC through a netdev
    for every QP, as Donnerkeule does. A large change for a false claim.
- [x] **TP2 bulk port (2026-12-08).** Fork builds since December 2026 open a
  bulk weight/checkpoint channel on `control_port + 1` (19477), which is not a
  flag. Both hosts need it open in firewalld; without it the pair loads weights
  and then aborts with `TP bulk accept timed out` / `TP bulk connect: No route
  to host`. Documented in `tools/gufo/README.md` (Ports).
- [x] **gufo TP2 prefill bandwidth (2026-10-19).** Striping across both ring
  pairs raised TP2 prefill from ~1,000 to 1,649–1,697 tok/s, within 1–4% of
  one host (1,718–1,722). Beating one host needs more than two rings: a second
  cable, or fewer bytes per exchange. Round twenty-one.
- [ ] **One verbs device over two cables, with recovery.** Owner requirement:
  pulling either cable never errors the QP; re-plug rejoins automatically.
  Design v4 in `docs/RAIL_GROUP.md`. Done: batching, DMA before flush CQEs,
  `struct sn_link`. Next: stage 3 (wire v4, link quarantine, whole-attempt
  failover, groups); striping stages after, gated on poller CPU. Cable-pull
  tests need someone at the machines.
- [ ] **TP integration choice: resident kernel or launch-and-sync.** A
  resident kernel with host-coherent buffers gives a 10 KiB TP step of
  ~23 µs; launch-and-sync gives ~35 µs with heavier tails. A resident kernel
  cannot share DMA-BUF MRs with the NIC. That is the application's design
  decision.

- [x] **Bulk data on both NHI ring pairs (striping, 2026-10-19).** A
  zero-copy SEND/WRITE above `zc_threshold` bursts half on the data ring and
  sends half framed on the control ring at once (`stripe_percent`, default 50).
  Results:
  - exchanges both ways at once: 2.31–2.49 GB/s each way, against 1.20–1.35
  - one-way SEND: ~1.93 GB/s, against 1.10
  - small messages unchanged

  `stripe_inflight` bounds how long control frames wait. Round twenty-one.

- [ ] **E2E flow control on AMD.** Natural zero-copy timeouts are the NHI
  holding a burst's last frame for more than 67 ms while the peer has a buffer
  posted for it. With bursts in both directions at once, as gufo's TP2 sends
  them, 0.3–0.6% of bursts stall 100–200 ms (round twenty), and at 128–256 KiB
  about 1.5–2%. `zc_threshold` keeps messages up to 1 MiB off the data ring;
  larger ones still stall. Fixing it would let striping serve 256 KiB–1 MiB
  exchanges, up to a third faster at the median (round twenty-one). That points to a withheld E2E credit, consistent with upstream
  reports of E2E credit-return trouble on this class of hardware
  (`docs/ZEROCOPY_VERBS.md`, round twelve). Recovery handles it today, at under
  1% of throughput. Options:
  - (a) Leave it as is (current recommendation).
  - [x] (b) Done 2026-10-12: control-ring E2E off (`ctl_e2e=0`), two boots per
    arm. No difference: 4 of 12 READ runs stalled with it on, 3 of 12 with it
    off, and throughput was the same (round seventeen). So a second E2E pair is
    not the cause. `ctl_e2e` stays on.
  - (c) Replace hardware E2E on the data ring with a software credit scheme,
    as thunderbolt-ibverbs does on AMD. This is a redesign: the zero-copy
    recovery design currently relies on E2E being lossless.
- [x] **`SN_VERSION` = 2 (wire ABI, 2026-10-12).** A mixed pair is now refused
  at the first frame, counted as `version_mismatch` (never as corruption) and
  reported in the log, instead of forming a session that fails mid-operation.
  The same bump carries `SN_READ_PROBE`, which recovers a READ_ACK lost while
  the connection is idle (the ok-24 limitation).
- [x] **GPU-direct registration, v1 (2026-10-12).** DMA-BUF MRs from
  `hipMalloc` (`docs/GPU_DIRECT_VERBS.md`): GPU-to-GPU write/read/send verified
  at volume, forced READ fallbacks through GPU memory, kill -9 releases cleanly.
- [ ] **GPU-direct, hot-unplug with GPU MRs registered (G5).** Needs someone
  at the machines. G3 (small/unaligned) and G4 (stale cache: the producer's
  release is required, the acquire was not observed to matter) passed on
  2026-10-12 (`docs/GPU_DIRECT_VERBS.md`).
