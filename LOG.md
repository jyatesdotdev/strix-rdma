# LOG
Running log of noteworthy work; newest first.

## 2026-12-08 — gufo TP2 redeployed on current fork code; the bulk port
- **What:** Rebuilt the `tp2-rdma` configuration (`cmake --preset release`,
  `GUFO_ENABLE_TP2_RDMA=ON`, `/opt/rocm-therock`) from fork `rdma` at
  `4541e060` plus the GID patch, and rolled it out to both hosts
  (`afaad92c…`). The pair aborted after loading weights with
  `TP bulk accept timed out` on rank 0 and `TP bulk connect: No route to host`
  on rank 1. Cause: fork builds since December open a **bulk channel on
  `control_port + 1` = 19477**, which firewalld did not allow. Opening
  19477/tcp on both hosts fixed it; the pair loaded (split 24/48) and served
  (`finish=stop`, content `ready`).
- **Why:** The service had been on an October build; the newer fork work (BF16
  RDMA, split MTP attention, cooperative column splits) was undeployable until
  the transport came up.
- **Impact:** Ports 19475/19476/19477 must be open both ways — documented in
  `tools/gufo/README.md` and the wrapper header. The GID patch is opened
  upstream as [neuhaus/gufo#22](https://github.com/neuhaus/gufo/pull/22).
  Building now needs XRT, a Rust 1.88 toolchain, `opus-devel`,
  `libuuid-devel` and `ffmpeg-free-devel` on the build host.

## 2026-10-26 — gufo TP2 with 4 sessions
- `--sessions 4` at the full 262,144 context (`GUFO_TP2_SESSIONS`, default now
  4): 85.1 GiB GPU memory per rank (77.4 with 2), ~39 GiB still free per host,
  in-memory snapshot cache 19.4 GiB. Sessions are preallocated at load.
- Decode, 256 tokens, distinct prompts, two runs each: 1 request 36–42 tok/s;
  2 concurrent 57–59 aggregate (31–33 each); 4 concurrent 79.7–79.9 aggregate
  (22–23 each). All 14 requests status 200, no ERROR/WARN lines.
- Each conversation's disk snapshot is ~61 MB per rank even when tiny (the
  fixed recurrent state dominates), so the 128 GiB disk budget holds ~2,000
  before LRU eviction.

## 2026-10-25 — gufo TP2 at the model's full 262,144-token context
- **Why it is cheap:** Qwen3.8 Flash-Next is hybrid. Of 48 layers only 12 are
  full attention (`full_attention_interval` 4), with 2 KV heads of 256; the rest
  carry a fixed-size recurrent state. KV is f16, ~24 KiB per token, plus a small
  sparse-attention indexer (4 heads × 128, top-2048). gufo caps `--context` at
  the model's `context_length`, 262,144.
- **Measured** (the service, `--context 262144 --sessions 2`): GPU memory per
  rank 77.4 GiB (71.9 at 65,536); in-memory snapshot cache 23.8 GiB; ~39 GiB
  free per host after a full window. A 256,314-token prompt with a passphrase
  near the start: prefill 1,509 tok/s (1,559 at 26k), 170.8 s cold, decode
  57.4 tok/s, both the passphrase and the record count recalled correctly; no
  kernel messages.
- `run-gufo-tp2.sh` defaults to 262,144 (`GUFO_TP2_CONTEXT`); pi's
  `strix-max` model now advertises it. pi's dead `strix-max2` provider (the
  single-host max2 service) is removed; `strix-max` already pointed at rank 0.

## 2026-10-25 — gufo TP2's disk continuation cache on
- **What it holds:** continuation snapshots (KV and recurrent state plus the
  n-gram hash window, `NgramHistory`, so a restored prefix hashes the next
  tokens exactly). It does not cache the 54 GB n-gram embedding table, which
  gufo reads with direct I/O through its own bounded row cache, out of the
  page cache.
- **Under TP2:** rank 0's store decides what is saved, restored and evicted
  and writes its half; rank 1 keeps its half under rank 0's key, LRU-bounded.
  Each host has `/var/lib/gufo-qwen-cache-tp2` (128 GiB + 4 GiB staging, the
  single-host budgets); the Q4 cache is untouched. With it on, the in-memory
  snapshot cache sizes itself to 26.6 GiB (was 32).
- **Tested:** a fixed 26,480-token prompt, 17.17 s cold (1,559 tok/s), 0.11 s
  from memory; each host wrote a 441 MB half. After restarting both ranks:
  26,473 tokens restored from disk, 0.93 s, the same answer and output hash.

## 2026-10-25 — gufo TP2 Q8_0 is the persistent serving setup
- **Units (`tools/systemd/strix-verbs-bringup.service`, `tools/gufo/`).** The
  bring-up runs once per boot (oneshot, manual starts refused, not ordered
  before multi-user.target) and now waits for the peer's XDomain without limit
  (`WAIT_XDOMAIN_SECONDS=0`; the script's default stays 30 s). `gufo-tp2`
  (rank 0 on max serving `0.0.0.0:8080` with the single-host service's sampling
  defaults, rank 1 on max2) runs a wrapper that waits for `strix_nhi0` ACTIVE
  and then execs a pinned copy of the fork `3eb33a5` binary; `Restart=always`,
  no start limit. Rail groups on (`rail_group=1`). The single-host Q4
  `gufo.service` is disabled, not removed. Binaries in `bin_t` paths: SELinux
  is enforcing and `/usr/local/libexec` is `usr_t`.
- **On hardware:** a plain reboot of both hosts brought everything up with no
  manual step: max2 booted ~27 s first and its rank waited for the device;
  both ranks loaded Q8_0 in ~15 s; `:8080` answered from the LAN. Restarting
  either rank alone: the other logged `tp_pair_lost action=exit`, systemd
  restarted it, the pair served again in 33–34 s. Decode 46.8–51.8 tok/s on
  short replies.
- **Lab scripts** now wait for the boot unit instead of running the bring-up
  after a reboot (a second bring-up could re-probe a live stack while the
  peer is still booting), and stop `gufo-tp2` before tests: it holds the
  device. gufo's disk continuation cache is not enabled yet (TP-aware, untested
  here).

## 2026-10-25 — gufo TP2 on rail groups; Qwen3.8 Flash-Next Q8_0 over two nodes
- **Quant choice, from the GGUF headers alone** (range-fetched, unsloth repo
  the local Q4 came from): TP2 splits the routed experts across ranks and gufo
  reads the 54 GB per-layer token-embedding table from disk on demand
  (`ple_table`, "read from disk only"), so a rank needs about half the experts
  plus ~5.5 GB of other tensors. Q8_0 (188 GB) is the largest that fits (~70
  GB per rank; BF16 would need ~120) and adds no tensor type the Q4 does not
  already run (the Q4 carries 4.5 GB of Q8_0 experts); UD-Q6_K_XL would be
  gufo's first Q6_K experts. Downloaded on both hosts (max has no SSH key to
  max2; a Mac relay ran at 8 MB/s), every shard checked against the published
  SHA-256 on both. Loaded: 71.8 GiB GPU memory per rank (Q4: 48.0).
- **TP2 runs unchanged on the grouped device** (`--tp-rdma-device
  strix_nhi0`, RoCE v2 GID index 0; GIDs from the instance tokens).
- **Measured on the slim core, gufo fork `3eb33a5`, MTP on,** `gufo-bench`
  ×2 and `gufo-long` (tok/s; decode 256 tokens n=6, two concurrent decodes n=4,
  prefill 15.4k n=6 and 26.5k n=3):

  | | decode | 2 concurrent | prefill 15.4k | prefill 26.5k |
  |---|---|---|---|---|
  | Q4 default (one cable) | 54.6–54.9 | 70.8–75.7 | 1,656–1,677 | 1,688–1,710 |
  | Q4 grouped | 54.2–54.9 | 70.3–74.7 | 1,662–1,699 | 1,730–1,732 |
  | Q8 default (warm) | 45.4–47.0 | 64.1–67.5 | 1,390–1,398 | 1,540–1,541 |
  | Q8 grouped | 46.6–47.2 | 60.4–65.3 | 1,396–1,400 | 1,553–1,567 |

  The first default-mode Q8 pass, minutes after a reboot with a cold page
  cache, decoded 43.3–47.1; one burst stall per host on the single cable
  during the runs fits the isolated short-reply outliers in default mode.
- **Grouped against default:** decode the same, prefill 1–2% faster, Q8
  decode slightly tighter. TP2 is not bandwidth-bound at gufo's message
  sizes, so for gufo rail groups buy robustness (cable failover), not speed.
- **Q8 against Q4:** decode −14%, prefill −16% at 15.4k and −10% at 26.5k,
  two concurrent decodes −11%; Q8 TP2 decode (47) still beats single-host Q4
  (44.0–44.1, 2026-10-19). Both answer the prefill count correctly (700, six
  of six); greedy outputs are deterministic and differ slightly between the
  quants.

## 2026-10-25 — slim core: the patched thunderbolt.ko is stock 7.2.8 plus four patches
- **What changed.** The deployed core was v7.2.8 plus 22 patches (the twenty
  zero-copy patches, a 7.2 adaptation, native paths). It is now v7.2.8 plus
  four: `kernel/core/0001` MSI-X interrupt-clear flush (zero-copy patch 11),
  `0002` ring progress statistics (the core part of patch 10;
  `tb_ring_kick()` dropped), `0003` batched doorbells (the core part of patch
  16), and `kernel/verbs/0001` native path ownership, unchanged. It exports
  stock's 45 symbols plus exactly the seven `strix_nhi` imports; against the
  full core only `tb_ring_kick` is gone. `thunderbolt_net` and
  `thunderbolt_stream` are stock sources rebuilt against it. The zero-copy
  series is retired (no `/dev/tbstream` user on either host); it stays in
  `kernel/zerocopy/` for reference and its upstream-worthy fixes.
- **Build.** `kernel/scripts/host-build.sh` is rewritten for 7.2.x (core +
  verbs series, `CONFIG_INFINIBAND_STRIX_NHI=m`, all four modules); run in a
  fresh v7.2.8 clone on max2 it reproduced the deployed modules (identical
  `.text` and symbol CRCs; `.rodata` differs only in embedded build paths).
  `host-install.sh` installs `strix_nhi` and no longer loads thunderbolt-net
  (the bring-up loads the stack); `host-sign.sh` signs `strix_nhi`. The
  previous full set is kept in `rollback-full/` on each host.
- **Default mode, full arm (`S-slim-arm`), strix_nhi0 on cable 0-2:** SEND 2000
  ×5 1,921–1,941 MiB/s (mean 1,936), WRITE 2000 ×5 1,900–1,908 (mean 1,905),
  against the full core's same-boot A/B on that cable (SEND ×3 1,935–1,939,
  WRITE ×3 1,902–1,908). 256 B ping RTT p50/p99 13.54/15.06 µs (gap 0), 10 KB
  TP exchange p50 20.0–20.8 µs, as on the full core (13.40/14.89, 20.2). GPU
  paths and perftest pass; one burst stall per host (one 165 ms sample in the
  5 MB TP run, p99 2.31 ms). strix_nhi1 (cable 1-2): smoke, `write 200`, `read
  200` byte-exact. No kernel warnings.
- **Grouped mode:** one device per host, both links up, smoke/write/read
  byte-exact, no kernel warnings. Full arm (`S-slim-grouped-arm`, started
  about a minute after boot): SEND ×5 1,856–1,876, WRITE ×5 1,806–1,852 MiB/s,
  6 burst stalls on max; a bulk-only rerun 13 minutes after boot: SEND ×5
  1,874–1,904, WRITE ×5 1,826–1,878, 7 more stalls on max. That is about 3%
  under the full core's best grouped arm (`K-arm`, 1,940–1,944 / 1,907–1,915,
  no stalls) and well above its dip arms (`J-arm` 1,502–1,592, `G-stage3c1`
  1,773–1,835, 19 and 31 stalls). Latency was better: 256 B p50/p99
  12.21/13.93 µs, 10 KB exchange p50 19.63 µs. For `strix_nhi`'s rings the slim
  core is behaviour-identical to the full core: of the dropped patches only
  zero-copy patch 1 (per-frame interrupt suppression, inert unless a frame
  sets `RING_FRAME_NO_INTERRUPT`, which `strix_nhi` never does) and
  `tb_ring_kick()` (unused) touched the ring code, and default mode on cable
  0-2 measured at baseline. The grouped shortfall carries the burst-stall
  signature of the boot-to-boot variance (out of scope here); a cross-boot
  A/B against `rollback-full/` would settle it.
- **Incidents on the way.** A bisect arm (full core plus our thunderbolt_net,
  no strix_nhi) hung max2 as its interfaces came up; hard reset, nothing
  recorded (journald lost the last ~40 s). Disks checked after the resets on
  both hosts: SMART clean, `xfs_scrub -n` on root, `xfs_repair -n` on /boot
  and `fsck.vfat -n` on the ESP all clean. After the reset max2 showed new
  virtual media (sda, sr0) and GRUB named its disk hd2, failing the deploy's
  exact `/proc/cmdline` check; the check now ignores GRUB's disk index.
- **Next:** the mid-transfer-pull wedge on the slim core. If it still wedges,
  the eighteen dropped patches are cleared.

## 2026-10-25 — the mid-burst-pull wedge: router side localized; stock thunderbolt-net recovers
- **Trial 1** (grouped, fresh HopIDs and ring rotation, `a98999d`): landed 70 s
  after `perftest` had ended, an idle pull; rejoined. The ring rotation was
  dead code: this NHI has three rings (control channel plus 1 and 2, NHI adapter
  `max_in_hop_id` 2), and each link already uses both usable ones.
- **Trial 2** (fresh HopIDs, `ib_write_bw` 600 s): the operation in flight
  restarted on 0-2 (`attempts_restarted` 1, peer superseded 1), `perftest`
  162,099 × 4 MiB at 2,161 MiB/s average, rc 0. **The re-plug wedged anyway**,
  on fresh HopIDs: stale HopID state is not the cause.
- **The wedged state, read-only through debugfs:** every path entry correct and
  identical to the healthy domain (old entries disabled, flow control
  cleared, new ones programmed). On the stuck domain the NHI adapter's entry
  for ring 1 (`1-0/port1 in_hop 1`) is PENDING on both hosts while the far
  lane adapter's entry (`in_hop 10`) never saw a packet: frames enter the
  host router and never reach the cable. XDomain control traffic over the
  same NHI and cable works. The cable-side lane adapter had HEC Error latched
  (`ADP_CS_3` bit 29, read-to-clear; clearing it changed nothing); no Flow
  Control Error.
- **A warm reboot clears it** (about 3 minutes, nobody at the machines); cable
  1-2 then passed smoke/write/read byte-exact. No power-off is needed.
- **Trial 3** (core experiment, never committed: a USB4 Downstream Port Reset
  of the host router lane adapter when an XDomain that had native DMA paths
  is unplugged, `Y-pulls/dpr-experiment.diff`): the reset ran on both hosts
  (HEC latched on max, clear on max2), `perftest` 163,944 × 4 MiB at 2,186
  MiB/s, rc 0, and **the re-plug wedged with the same signature**. Probe-time
  host reset (`tb_switch_reset_host`) is that same lane-adapter reset and does
  not touch the NHI adapter, so whatever a reboot resets is likely firmware's.
  Reverted to the previous `thunderbolt.ko`.
- **Stock comparison** (stock `thunderbolt.ko` from the initramfs, stock
  `thunderbolt-net` loaded by path, none of our code; `iperf3 -P 4 --bidir`,
  10.2 Gbit/s each way over cable 1-2): pulled at full load. The stock core
  logged what ours never has: config-space read timeouts to the host router
  for about 11 s and `hop deactivation failed for hop 0, index 1` (the NHI
  adapter's ring 1 entry, where our wedge sits). **The re-plug recovered**:
  ping, then 10.2/10.3 Gbit/s bidirectional, nothing pending. thunderbolt-net
  uses one path pair (ring 1, HopID 8).
- **So the wedge is ours, not the platform's.** What differs from stock: our
  `thunderbolt.ko` patches (batched doorbells, per-frame interrupt
  suppression, MSI-X flush, native path ownership), a second ring pair (ring
  2, the zero-copy data plane, mid-burst at the pull), and the teardown order
  of `strix_nhi`. Next: bisect, starting with our `thunderbolt.ko` plus its
  `thunderbolt_net` under the same pull.
- **Custom core and upstream:** the OS update removed the USB4STREAM
  backport, not our patches; `strix_nhi` imports 7 symbols stock 7.2.8 lacks
  (native paths ×3, ring batching ×3, `tb_ring_get_stats`). USB4STREAM is not
  loaded on either host; if it is retired, the custom core shrinks from 22
  patches to about 4.

## 2026-10-25 — rail groups: cable pulls on hardware; a mid-burst pull wedges that cable's path
- Grouped boot (`1802cf2`, `rail_group=1`), someone at the machines. **Pull 1**,
  idle, cable 0-2: both hosts detached it in the same second ("left
  strix_nhi0"), the device stayed ACTIVE on 1-2, smoke/write/read byte-exact.
  **Re-plug 1:** rejoined the same device as link 1 about 1 s after the XDomain
  reappeared (requirement 2). **Pull 2**, cable 1-2 during a verified `write
  10000`: all 83.9 GB placed and verified on both ends, no QP error; traffic
  moved to the re-plugged 0-2 (it landed between operations,
  `attempts_restarted` 0). **Re-plug 2:** rejoined in about 1 s. **Pull 3**,
  cable 1-2 under `ib_write_bw` (4 MiB, writes always in flight): the
  operation in flight restarted on 0-2 (`attempts_restarted` 1, peer
  `attempts_superseded` 1; max2 saw the link fail before the removal,
  `link_faults` 1), `perftest` ran its 90 s to rc 0 at 2,151 MiB/s average.
  No kernel messages through all of this.
- **Re-plug 3 did not rejoin.** Cable 1-2 attached as link 0 on both hosts but
  stayed "associating": neither side heard the other's LINK_HELLO. The
  domain-1 NHI's ring vectors (70–73) stopped counting at the moment of pull 3
  on both hosts, TX completions included, while its hot-plug vectors counted
  the plug events; no kernel error. A second re-plug: the same. That is the
  router/NHI DMA-path wedge class (`tools/scripts/strix-verbs-bringup.sh`),
  here after a pull in the middle of heavy bursts, surviving XDomain
  re-creation. An idle-time and a between-operations pull re-plugged cleanly.
- **Pull 0-2, the last usable cable:** both ports went DOWN, the session ended
  (requirement 4); the device stayed, holding the stuck link. **Re-plug:**
  0-2 rejoined, the session came back (ACTIVE about 20 s after the plug),
  smoke/write/read byte-exact.
- **Recovery:** a clean power-off (grouped shutdown captured on netconsole:
  every link "poller and rings stopped, path release 0") and power-on, no AC
  pull needed: both cables linked at boot, default mode came up with both
  ports ACTIVE (named in domain order by the fixed bring-up, `9e15c44`), and
  both cables passed smoke/write/read byte-exact. Both gufo servers ready.
- **Open:** a pull mid-burst can leave that cable's DMA path dead until a
  power cycle, so requirement 2 holds only for pulls that do not cut a heavy
  burst. The QP itself survived every pull. Next: find what the wedge leaves
  behind (router path config vs NHI ring state), and whether the abandoned
  data ring's in-flight DMA at removal is the trigger.

## 2026-10-25 — rail groups 3c: link-aware kernel on hardware; grouping written and reviewed
- **3c step 1 (`3c39e1d`) on hardware**, fresh reboot (shutdown capture armed,
  both hosts came back): per-NHI MR mappings, per-link data planes, link
  faults, all inert without `rail_group`. Every gate on both cables, GPU
  paths, perftest, the recovery gates; no kernel messages. The full arm's
  bulk numbers were low (SEND ×5 1,773–1,835, WRITE ×5 1,729–1,803 MiB/s;
  31 burst stalls on max), with `strix_nhi0` on cable 1-2.0 this boot. **A
  same-boot A/B cleared the code:** SEND/WRITE 2000 ×3 per cable in
  alternating blocks, 15 minutes later: cable 0-2.0 SEND 1,935–1,939, WRITE
  1,902–1,908; cable 1-2.0 SEND 1,887–1,940, WRITE 1,893–1,914 MiB/s; one
  burst stall per host in 24 runs. The dip was transient, in the arm's first
  minutes after boot; earlier arms on 1-2.0 (A-baseline, B2-control) were at
  baseline too. The arm's poller profile follows `strix_nhi/1-2.0`, so it
  only measures the busy poller when that cable probes first.
- **3c step 2 (`d79d31e`), offline:** `rail_group=1` groups both cables to a
  peer into one device (instance-token rendezvous, faux parent, poller
  parking around detach, group lifecycle, provider update). Reviewed by two
  fresh-context Opus reviewers: lifecycle SOUND (four minor findings, all
  fixed), data path NEEDS CHANGES with no `rail_group=0` regression. The
  blocking finding: a zero-copy descriptor held behind our own READ was
  re-driven with no link after a failover, failing the QP. The new test for it
  found a second, deadlock: a READ response orphaned by the failover still
  owned the data TX ring. Both fixed; the TX-stall rule now needs another
  link to have moved (a stalled peer stalls every link), and a faulted link no
  longer counts as up. The engine harness delivers by cable, so the hosts'
  slot orders can differ, as rendezvous order makes them on hardware. 104
  offline checks, engine tests 57–64 (960 + 800 failover runs), 15 engine
  mutations caught.
- **Grouped boot 1 (`d79d31e`, `rail_group=1`):** one faux-parented device
  per host, both links up, provider binding it; the whole grouped arm passed
  (every gate, GPU, perftest). Unbinding max's carrying link mid `write 2000`
  stayed byte-exact; max detached it, max2 quarantined its end on
  SN_LINK_DOWN, and the remaining link carried SEND 1,935–1,939 and WRITE
  1,898–1,906 MiB/s. The arm's own bulk numbers were low again (SEND
  1,601–1,926, WRITE 1,297–1,483; 20 MiB exchange p99 40 ms), in the same
  early-boot window as arm G. **Both hosts logged a core WARNING** in that
  failover: `tb_ring_stop()` found the control RX ring's interrupt masked by
  the core's polling mode. Fixed in `0a0e180` (unmask with the vector held
  off).
- **Grouped boot 2, first try:** a healthy link was quarantined seconds after
  bring-up for a TX stall: the NHI's withheld lone frame (round twelve) on the
  idle link's LINK_HELLO, against a 100 ms rule. The rule is now a counter
  (`bfec4d1`).
- **Grouped boot 2 (`bfec4d1`):** no link quarantined at bring-up; the reboot
  into it (grouped shutdown with a detached and a quarantined link) came back
  cleanly. `link_fault` on max2, the receiver, mid `write 2000`: byte-exact,
  both ends quarantined that cable; then unbinding max2's quarantined link
  under traffic: byte-exact. No kernel messages on either host, so the
  polling-ring stop fix holds. **With both links up, bulk ran ~7–8% low and
  stayed low** (SEND 1,766–1,802 four minutes after boot, 1,781–1,896 after
  fifteen; WRITE 1,734–1,773), against SEND 1,935–1,939 / WRITE 1,900–1,906 on
  the one link left: grouping overhead, not the early-boot dip. The group
  poller's profile put it on the idle link (`tb_ring_poll`, spinlocks, MR map
  lookups); `1802cf2` returns an idle link to its interrupt and trims the
  per-pass work. Neither failover so far caught an operation in flight
  (`attempts_restarted` 0): the smoke tool's write spends ~70% of its wall
  time generating and checking patterns.
- **Grouped boot 3 (`1802cf2`):** the grouped arm with both links up ran at
  baseline: SEND ×5 1,940–1,944, WRITE ×5 1,907–1,915 MiB/s; ping 256 B p50
  13.5 µs, 10 KiB exchange p50 21.2 µs; 5/20 MiB exchange p99 2.2/8.9 ms; no
  burst stalls. **The first in-flight failover on hardware:** a script on max
  waited for a burst in flight (`qp_zc_state 2`) and failed its link with
  `link_fault`; the `write 2000` stayed byte-exact, max restarted the
  operation (`attempts_restarted` 1) and max2 discarded the superseded
  attempt (`attempts_superseded` 1). No kernel messages. The remaining link,
  cable 1-2.0, then ran SEND 1,814–1,835 / WRITE 1,740–1,807 with burst
  stalls (1 and 6): cable 1-2.0 intermittently runs 5–8% slow with stalls (arm
  G too), and at other times at baseline (G's A/B, boot 1's remaining link),
  on every build. Open.
- **Default boot (`1802cf2`, `rail_group` off): the first gate failed for a
  harness reason.** The hosts probed their cables in different orders, so
  `strix_nhi0` was cable 1-2.0 on max and 0-2.0 on max2, and a smoke over
  `strix_nhi0` on both could never pair (CQ deadline, `EBUSY`). Renaming
  max2's devices (`rdma dev set`) fixed the run; `9ba618f` makes the bring-up
  name single-cable devices in their cables' domain order, so a name is the
  same cable on both hosts whatever the probe order (a rail group has one
  device and needs none of this).
  The resumed run passed every gate (both cables, GPU, perftest) and the
  recovery gates (4 READ fallbacks across the pair); no kernel messages; both
  gufo servers restored and ready. Bulk split by cable again: 0-2.0 at
  baseline in both A/B blocks (SEND 1,920–1,938, WRITE 1,899–1,908); 1-2.0 low
  in the arm (SEND 1,502–1,592, WRITE 1,515–1,562, ~20 burst stalls a host)
  and the first block (1,600–1,691), near baseline in the second
  (1,886–1,928). **Cable 1-2.0 (domain 1) has run intermittently slow with
  burst stalls since this morning's re-plug and AC reset, on every build;
  0-2.0 never has.** Reseating that cable is the next thing to try.

## 2026-10-25 — wire v4, link engine and failover code on hardware
- After the AC power reset both cables linked at boot. `f26f6db` (wire v4
  attempts, link-aware engine, LINK_HELLO association, whole-attempt
  failover; one link per device in the kernel) was validated as the first
  load of that boot, no reboot: every gate on both cables, GPU paths, all six
  perftest tools, forced READ fallback / lost-late READY / lost ACK. SEND ×5
  1,922–1,939 and WRITE ×5 1,904–1,907 MiB/s per direction; ping 256 B p50
  13.7 µs, 10 KiB exchange p50 21.0 µs (200 µs gaps), within earlier boots'
  range; 5/20 MiB exchanges max 2.4/12.2 ms; no burst stalls; no kernel
  messages. Both gufo servers restored.
- **A gate bug, found and fixed:** the recovery gate's counter check was a
  bare `[[ ... ]]` under `set -e`, which macOS bash 3.2 never fails on, so a
  counter that did not rise would still have passed. One did:
  `zc_read_fallback` rose on only one host in runs C and F (it depends on
  timing: a forced READ timeout falls back only if the reply has not landed
  first). The gate now fails explicitly, requires every injection and drop
  counter to rise on each host and fallbacks across the pair; runs B, C and F
  all meet that. Every Mac-side check of the same form was made explicit too;
  none of the values they guarded in reported results would have failed.

## 2026-10-25 — stage 3a reboot: max2 hung in shutdown; 3b step 1 offline
- **max2 did not come back** from the reboot that installed the wire-v4
  attempts build (`2825c3e`): it answered ping, refused SSH and port 8080
  for over 4 minutes, consistent with a hang in late shutdown with the
  network still up (round seventeen's symptom). The module running at
  shutdown was stage 2 (`f6fa9df`), with both cables up and gufo running.
  Earlier reboots today with the same pair (A, B, A2, B2, C) all came back.
  No shutdown capture was armed, so the cause is unknown. **Stopped; needs a
  physical power cycle.** max rebooted onto the v4 build and serves gufo.
- **Recovering max2:** max was powered off to identify it, max2 was power
  cycled by hand. Its journal ends at `systemd-shutdown: Sending SIGTERM to
  remaining processes`, so the hang was in late shutdown (device shutdown),
  with the kernel alive enough to answer ping. **After the hard power-off
  neither USB4 cable linked on either host** (`usb4_port*/link=none`, no
  USB-C partner, no hotplug event even on re-plug) until both machines were
  powered off and AC power was pulled. Then both links came up at boot.
  Future reboots arm `tools/scripts/arm-shutdown-capture.sh` (netconsole and
  `initcall_debug` to the Mac), so a repeat hang names its device.
- Rail groups 3b step 1, offline: the engine is link-aware, with per-link
  control queues, routing (attempt link, reply on arrival link) and the
  SN_LINK_HELLO association with quarantine. Engine tests 53–56; six link
  mutations caught; 93 offline checks; clean kernel build.

## 2026-10-25 — rail groups: recovery required; design v4; stage 2 on hardware
- **Owner requirement:** pulling either cable must not error the QP; re-plug
  rejoins automatically. Design v2's deferred recovery was rejected.
- **DMA before CQEs** (`b51fc2f`): a flush stopped data-ring DMA only after
  publishing error CQEs, so an application could reuse a buffer a posted RX
  descriptor still pointed into. Not seen on hardware; found in review.
- **`struct sn_link`** (`f6fa9df`): per-cable rings, slots, HopIDs and path
  state moved out of `sn_device`; one link per device for now. Both, on
  hardware (fresh boots, loaded build IDs checked): every gate on both cables,
  GPU, perftest, forced READ/READY/ACK recovery; SEND ×5 1,936–1,940, WRITE ×5
  1,871–1,907 MiB/s per direction; no kernel messages. The core-contract test
  (needs a prepared kernel tree) had two patterns stale since 7.2; fixed.
- **Design v3 reviewed by three fresh Opus reviewers** (`7e409141`): protocol
  and lifecycle UNSOUND, simplicity NEEDS CHANGES. A link could stay
  half-open forever after a one-sided restart; the automatic in-place restart
  was the operation that once wedged a router; silence detection (1 s) was
  slower than the QP's retry budget (~0.54 s); concurrent detach and
  rendezvous had use-after-free paths. **Design v4** (`docs/RAIL_GROUP.md`)
  adopts every fix: no in-place restart (a failed link is quarantined until
  its cable is re-plugged), whole-attempt failover first and striping later,
  nonce changes quarantine, retransmits alternate across links, per-group
  lifecycle mutex. Three design-review rounds is the default cap; v4's proof
  is executable tests and per-stage code review.

## 2026-10-24 — rail-group design challenged; data-ring batching prerequisite
- Committed the tested wire-v3 work in four commits through `4b61382`; not
  pushed. Two cables still appear as independent verbs devices.
- Three independent static design reviews rejected the first rail-group
  proposal: split session-link election, a REPLAN/READY race, secondary-ring
  restart without peer credit recovery, and unsafe lifecycle/DMA ownership
  contracts. The Codex cross-model lane failed authentication and supplied no
  review. `docs/RAIL_GROUP.md` records the findings and revised scope: no
  automatic promotion/rotation/rejoin initially, explicit quiescence and
  incarnation ownership, and an early one-poller feasibility gate. Follow-up
  reviews accept those original repairs at contract level, not as proofs.
  Additional fixes specify bounded initial RX windows, STAGED/REPLAN
  transitions and DMA quiescence before CQE publication. Grouping remains gated
  on executable models and complete wire/lifetime contracts.
- A read-only hardware check found another prerequisite: the two routers on
  each host have different UUIDs, while the low-64-bit-derived native GIDs are
  identical on both hosts (`fe80::ffff:ffff:ffff:ffff`). Neither is usable as
  peer-host identity for grouping/election. The design now requires explicit
  shared host-instance discovery, whose wire layout is still pending.
- Started the independent prerequisite: at most 16 data-ring frames per core
  enqueue/repost batch, with DMA lookup/preparation outside the core lock and
  ownership cursors advanced only after submission. Control traffic and wire
  v3 are unchanged.
- Existing offline suite plus six production-function adapter tests pass
  (88 passing checks total); the new tests also pass ASan/UBSan. Nine mutants
  compiled and then failed assertions (batch bound, commit, missing frame,
  TX/RX failed-begin cursors, reserved slot, RX page sequence, short TX tail
  and CPU synchronization). A first synchronization mutant was rejected by
  the compiler and was not counted; the compilable variant fails the intended
  assertion. The code reviewers found no production batching defect; a test
  completion-helper bug was fixed and repeated 1/15/16-slot refill cycles,
  unsigned rollover, larger DMA extents and CPU-sync assertions added. These
  are deterministic API/accounting tests, not kernel lockdep or hardware proof.
- Module builds pass on max and max2, in separate scratch build directories.
  With explicit permission to interrupt both servers, gufo was stopped on
  both hosts and a quiet baseline A completed. Both cables pass SEND smoke
  and `write 200`; CPU READ, GPU SEND/WRITE/READ, latency and all six perftest
  gates pass. SEND 2000 n=5: 1,921–1,929 MiB/s/direction; WRITE n=5:
  1,866–1,912. Baseline boot has no new kernel log entries. Raw evidence is
  outside the repo in `~/.cache/strix-rdma-lab/rail-batch-a1847691ba7b/`.
- Both concurrent batching B installs/reboots passed: fresh boot IDs, loaded
  build IDs, identical module parameters and kernel command lines, both links
  ACTIVE and zero-copy live. Verbs loaded once after each reboot. No live
  verbs reload, IOMMU change or push. The identical quiet B suite passes all
  correctness/GPU/perftest gates: SEND n=5 1,924–1,937 MiB/s/direction;
  WRITE n=5 1,903–1,906. The 5 MiB exchange retains a 111 ms maximum despite
  an unchanged ~2.08 ms median; no tail claim is based on the median alone.
  Forced READ fallback, lost/late READY and lost ACK checks also pass, with
  injection counters increasing on both peers, fault parameters cleared and
  final SEND smoke/WRITE passing.
- The first B CPU profile is **invalid**: device numbering swapped on reboot
  (strix_nhi0 moved from 1-2.0 to 0-2.0) while the profiler stayed on 1-2.0,
  so it measured an idle controller. No CPU-saving claim uses those samples.
  The controlled fresh-boot A2/B2 comparison used physical
  1-2.0, resolving each host's device dynamically and proving active frame
  movement during perf-stat. It pins the selected poller CFS on CPU2 and
  applications on CPU6 in both arms; it is separate from the default-path
  regression checks. A2's monitor initially rejected macOS's ordinary
  `Host is down` reboot status; both machines had actually rebooted and no
  verbs module was loaded. Guarded fresh-boot first-load bring-up resumed
  successfully without another reboot or live verbs reload. The controlled
  A2 suite passed, with no new kernel entries; each profiling window placed
  10.46 GB and moved >2.67M frames in each direction. Controlled A2 SEND n=5:
  1,886–1,985 MiB/s/direction; WRITE n=5: 1,726–1,986. Its 5 MiB and 20 MiB
  maxima also show the known long tails (166/131 ms). Both B2 fresh-boot
  transitions passed identity/parameter/link checks. Controlled B2 also passes:
  SEND n=5 1,937–1,942 MiB/s/direction; WRITE n=5 1,898–1,907. No material bulk
  gain is established, and small-operation latency remains comparable.
- On the correct active pollers, `ring_write_descriptors` cycle-sample share
  falls from 8.5–10.1% to 2.3–2.6%. Cycles/frame fall 7–14% in the two sampled
  windows, but instructions/frame increase, frequency is automatic, and
  poller CPU accounting includes busy spinning (~a core). Do not call this
  measured application CPU savings or proof of one-poller/four-ring capacity.
  The known withheld-frame stall is not claimed fixed. Round twenty-two in
  `docs/ZEROCOPY_VERBS.md` records the full means/percentiles/spreads and limits.
- Both concurrent standalone gufo restores passed: active/running, ready API,
  expected model, zero restarts; pollers back to default CFS/affinity. Both
  verbs links are ACTIVE and accel0 remains enumerated on both machines. The
  batching modules remain installed/loaded; rollback images are retained.
  No push and no IOMMU change. Second-cable single-QP aggregation is still
  unimplemented, with discovery/lifetime/one-poller gates recorded explicitly.

## 2026-10-23 — perftest runs in full
- **`ib_{write,send,read}_{lat,bw}` all pass** with default flags plus `-x 0`.
  Latency at 64 B: write 5.5–6.9 µs, send 6.3, read 10.7 (Donnerkeule 7.41 /
  8.34 / 15.37). `ib_write_bw` 4 MiB: 2,230 MB/s one way, 4,794 combined both
  ways.
- **Optional MR access bits ignored:** perftest's relaxed ordering made
  `ib_send_lat` and every bandwidth test fail to register. The `ENOSPC`
  strace showed was a red herring.
- **A QP in RTR pairs and responds.** One-way bandwidth tests leave the
  passive QP in RTR. Pairing checks only the PSNs that are known (BIND carries
  `SN_BIND_RTR`; still wire v3).
- **A bug the first hardware run found:** a responder in RTR timed its own
  recovery with unset RTS attributes (timeout 0, retries 0), failed at once and
  cancelled its READ burst. It now uses timeout 14 and 7 retries until RTS.
  The offline test missed it because the harness set those attributes for
  every state; it now uses the zeros a real RTR QP has, and lands the reply
  slowly.
- 82 offline tests; gates pass.

## 2026-10-19 — against Donnerkeule: decode ahead, prefill 3–5% behind on half the cables
- **Same-workload gufo TP2** (Q4, ~26k-token prompt, tg128, greedy):
  - decode without MTP 37.9–38.0 tok/s, against Donnerkeule's published 32.6
    and FDR InfiniBand's 34.5
  - prefill 1,733–1,774 tok/s, against 1,824 (theirs is two cables, four
    rings, IOMMU off)
- **perftest on this stack:**
  - `ib_write_lat` 64 B 6.30–7.33 µs (theirs 7.41) and 16 KiB 22.5 µs
    (theirs 28)
  - bidirectional `ib_write_bw` 4 MiB: 36.8 Gbit/s on one cable (theirs 85 on
    two)
- **Fixes and gaps found:** RTR now accepts any hop limit (perftest sends 255).
  Two gaps remain for one-way `ib_write_bw`: the relaxed-ordering access bit,
  and a responder that stays in RTR (TODO).

## 2026-10-19 — bulk on both ring pairs: TP2 prefill +66%, one-way bulk ~1.9 GB/s
- **Striping:** a zero-copy SEND/WRITE above `zc_threshold` sends half its
  bytes framed (`SN_STRIPE`) on the control ring while the other half bursts
  on the data ring. The split point rides in the descriptor's `offset`; the
  receiver completes when both parts land. `stripe_percent` (default 50) and
  `stripe_inflight` (16) are runtime parameters. Offline 81 tests (5 new), 6
  mutations caught. The mutations also found a bug: an ACK probe during the
  framed part would have failed the QP.
- **Measured on one boot** (share framed 0–65%), 50% best:
  - exchanges both ways: 2.31–2.49 GB/s each way (was 1.20–1.35)
  - SEND 2000: 1,857–1,942 MiB/s (was ~1,100)
  - WRITE: ~1,900; GPU SEND/WRITE: 1,878/1,822; `write 200`: 2,141
  - small messages unchanged (10 KiB exchange 21.1 µs)

  All gates pass.
- **gufo TP2 prefill: 1,649–1,697 tok/s** (was ~1,000; one host 1,718–1,722).
  Decode unchanged at 54.7 tok/s; output identical.
- **The withheld-frame stall** still keeps zero-copy off 256 KiB–1 MiB: there
  striping wins the median by up to a third, but 1.5–2% of bursts stall
  ~190 ms.

## 2026-10-19 — gufo TP2 runs on strix-rdma (wire version 3): decode +24%
- **Wire version 3:** RDMA WRITE with immediate (`SN_WRITE_IMM`,
  `SN_ZC_WRITE_IMM`, imm at header bytes 100..103), receives with no scatter
  entry (kernel and provider), queues of 16, 256 MiB MRs (512 MiB pinned),
  zero-copy messages to 64 MiB with staged frames held to 2 MiB, retry counts
  of 7 (`rnr_retry` 7 unlimited), and sequence 0 on zero-copy descriptors.
  Offline: 76 tests (8 new), 8 mutations caught; provider v62 check passes.
- **Staged copies were O(offset):** `sg_pcopy` skipped page by page, ~1.1 µs
  per MiB, ~105 µs at gufo's third window. CPU MRs are `vmap`ped at
  registration; the copy is now flat (21.0 µs at offset 0 and 6 MiB).
- **`strix-verbs-tp2`:** gufo's exchange value for value, every byte checked.
  10 KiB: 21.2 µs p50. 80 KiB: 85.5. 20 MiB: 15.6 ms.
- **Bidirectional zero-copy stalls:** 0.3–0.6% of bursts held 100–200 ms with
  the final frame unsent (round twelve's withheld frame). The new
  `zc_burst_stalls` and the `burst` snapshot show it.
- **`zc_threshold` (default 1 MiB):** exchanging both ways, staged beat
  zero-copy at every size to 1 MiB (80 KiB: 76–84 against 162–167 µs p50,
  without the stalls). Above that, and for one-way bulk, zero-copy stays;
  READ keeps 64 KiB. 2 MiB bulk is unchanged.
- **gufo TP2, Qwen3.8 Flash-Next Q4 + MTP** (fork `3eb33a5`, native build),
  against the same binary on one host:
  - decode 54.5–54.8 against 44.0–44.1 tok/s
  - 2 concurrent decodes 70.8–75.3 against 59.3–62.7 tok/s
  - prefill 996–1,003 against 1,718–1,722 tok/s, bandwidth-bound at 5 MiB per
    exchange

  gufo needed a 4-line GID-type patch (our GID is IB-typed on an Ethernet
  port).
- **No latency regression**, A/B on consecutive boots: ping 11.65–11.81
  against 11.71–11.88 µs. All gates pass; SEND 2000 ×5 1,099.9–1,102.7 MiB/s.

## 2026-10-17 — low latency by default; end-to-end TP step from GPU memory ~23 µs
- **End-to-end TP step** (`exchange --tp persist|sync`): a kernel produces, the
  CPU sends over verbs, a kernel on the peer consumes and checks every word.
  10 KiB after 200 µs gaps, on the defaults:
  - resident kernel: 22.9 µs p50 / 25.1 p99 (produce 1.45, consume 3.67)
  - launch-and-sync: ~35 µs with heavier tails
- **A resident kernel needs host-coherent buffers.** With `hipMalloc` DMA-BUF
  MRs, coarse- or fine-grained, the staged send never saw a running kernel's
  writes (all zeros). `hipHostMalloc` memory registered as an ordinary MR works.
- **The keepalive fixes polling.** One factor at a time: with polling, bulk
  dropped and READ fell back 40-87 times per run; adding the keepalive alone
  restored SEND 1,091 and READ 870 with 1 fallback. Round twelve's natural READ
  stalls were the cold transmit path.
- **New defaults:** `ctl_rx_poll=1`, `keepalive_us=20`,
  `keepalive_window_us=50000`. The window counts real traffic (not
  `SN_CREDIT`, test 40) or work in flight, and an idle host sends nothing.
  - A 10 ms window was too short (READ fallbacks returned); 30 ms was enough.
  - Measured: ping 11.9-12.6 µs, 10 KiB exchange 20.2-21.6 µs, SEND
    1,093-1,104, READ 859-887 (0-4 fallbacks), GPU WRITE/SEND 1,314-1,317. All
    gates passed.
- **The "54 µs exchange p99 after a gap" was host skew.** `nanosleep` timer
  slack let one host start up to ~50 µs late; busy-wait gaps give a p99 of
  23 µs. The tool now asks for 1 ns of slack.
- **The latency profile is now scheduling only** (pinned FIFO poller, steered
  IRQs). An unpinned FIFO poller halves SEND.

## 2026-10-17 — GPU-direct keeps the TP latency; the GPU's own hand-off costs 1.4-15 µs per exchange
- **GPU MRs were faster than CPU memory at every TP size.** 10 KiB exchange:
  22.0 µs p50 by default, 15.8 with the profile; after a 200 µs gap, 16.2 with
  a p99 of 18.5. GPU zero-copy WRITE/SEND reached 1.31-1.34 GB/s.
- **`strix-gpu-sync-bench`** times the GPU side of an exchange, with a 10 KiB
  write and system-scope release:
  - launch + stream sync: 7.65 µs
  - in-kernel flag: 3.98 µs
  - kernel pre-queued behind `hipStreamWaitValue32`: 3.05 µs
  - persistent kernel polling host memory: **1.37 µs** round trip
  - host staging by `hipMemcpy`: 7.4-7.5 µs each way
- **Per decode step at ~96 exchanges:** launch-and-sync costs ~1.1-1.4 ms of
  GPU hand-off; a resident kernel ~0.13 ms.
- **gfx1151 pitfall:** a `__syncthreads()` after a loop that only thread 0 runs
  deadlocks.

## 2026-10-16 — latency for TP: 256 B round trip 35 -> 16 us by default, ~12 us in the low-latency profile
- **Measure what TP does.** `strix-verbs-smoke` gained an `exchange` mode (both
  sides send at once, sequence-tagged), `--len` for ping, idle gaps
  (`--gap-us`, `--gap-spin`) and p50 through p99.9.
  `bench/scripts/verbs-latency.sh` sweeps sizes × gaps.
- **Frame CRC:** bit-serial CRC-32C cost ~25 µs per 4 KiB frame on both send
  and receive. It now uses the kernel's accelerated `crc32c()` (same value, wire
  unchanged, checked against the reference at load). A 10 KiB exchange went
  from 167 to 26 µs.
- **Control RX polling (`ctl_rx_poll`, opt-in):** the poller reaps descriptors
  itself, with no interrupt → workqueue → callback. Round trip ~17 → ~12 µs.
  Off by default: under the default scheduler it costs 15-35% of bulk
  throughput and raises zero-copy READ fallbacks.
- **The transmit path goes cold within ~50 µs of idle:** the first frame after
  a gap took ~20 µs longer, which is not CLx, not E2E, not a sleeping poller and
  not the app's CPU. `keepalive_us=20` (one ignored `SN_CREDIT` while idle)
  removes it: ping after a 200 µs gap went from 39 to 13 µs.
- **CQ** got its own lock and a lock-free empty poll. **`SN_CREDIT`** is sent
  once per binding (receivers ignore it). Neither moved the median measurably.
- **Low-latency profile:**
  - `tools/scripts/strix-verbs-latency-profile.sh`: pinned FIFO poller, steered
    IRQs, 2 ms spin, 20 µs keepalive
  - plus `ctl_rx_poll=1` and `clx=0`

  Ping 11.4-13.3 µs p50 at gaps of 0, 200 µs and 1 ms. 10 KiB exchange 17.8-18.6
  µs. SEND/WRITE ~1.1 GB/s. READ degrades.
- **Defaults** (callback mode): ping 15.7 µs, 10 KiB exchange 24.2 µs, SEND
  median 1,076 MiB/s, WRITE 1,040, READ 874 with zero fallbacks. All gates
  pass in both configurations.

## 2026-10-15 — BIOS 3.06 on both hosts; throughput ceiling is per DMA ring
- **Firmware.** Both hosts were on mismatched firmware for every measurement so
  far: max on BIOS 3.05 / EC 3.0.5, max2 on 3.04 / 3.0.4. Both now run BIOS
  3.06 / EC 3.0.6, installed from LVFS (`fwupdmgr`, capsule-on-disk).
- **EC update needs a power cut.** After max's flash, neither USB-C controller
  detected the cable: zero connector status, 0 mV VBUS, and no event even on a
  replug. Cutting AC power to both hosts for 30 s fixed it.
- **3.06 checks pass** with throughput unchanged. 4 of 6 `read 2000` runs
  stalled (at most 2 of 6 per boot before) and the worst RTT was 3.3 ms; that
  is one boot.
- **The ~10 Gbit/s ceiling is one NHI DMA ring's, not the link's.** The link
  is two bonded 20 Gb/s lanes (40 Gb/s per direction); the docs' "20 Gb/s
  nominal" counted one lane, and is corrected.
  - The NHI has two usable ring pairs (`hop_count` 3), and verbs holds both.
  - USB4STREAM with verbs unloaded: one ring 1.33–1.44 GB/s, two rings in
    parallel 2.38–2.42 GB/s, one ring each way 1.25–1.32 GB/s each way.
  - Carrying bulk data on both ring pairs is now a TODO design decision.

## 2026-10-14 — control-ring E2E A/B: no effect; reboot hang; shutdown hook
- **E2E A/B (round seventeen).** `ctl_e2e=0` runs the control rings without
  E2E, leaving one E2E pair per host. Two boots per arm (A, B, A, B), 11 runs
  each, all passed. READ runs with a natural stall: 4 of 12 with control-ring
  E2E on, 3 of 12 off. Throughput was the same, with no bad frames or QP
  errors. So a second E2E pair is not why the NHI withholds a burst's last
  frame. `ctl_e2e` stays on.
- **The A/B runner never read the arm back** (a quoting bug). The arm is
  supported by the journal, the modprobe route and the throttle readback.
  `bench/scripts/verbs-e2e-ab.sh` now reads it back and stops on a mismatch.
- **A reboot hung on max** (1 in 22 that day): kernel alive, no user space,
  Thunderbolt domain still answering 6.8 minutes in. The watchdog did not fire,
  so it needed a power cycle. The cause was not captured.
- **`sn_shutdown()`:** stops the poller, then the rings, before the NHI's
  shutdown tears the domain down. The wait is bounded. It is one candidate
  removed, not a demonstrated fix. Source contract added (67 green, three
  mutations caught).
- **Capture:** `tools/scripts/arm-shutdown-capture.sh` (netconsole plus
  `initcall_debug`) and `netconsole-listen.py`. One simultaneous reboot with
  sessions up was clean. The record shows the hook (0.5 ms) and the NHI's
  domain teardown (about 1 ms). Gates before and after it passed: `write 200`,
  `read 500`, the SEND smoke, `send 2000` ×5 at 411.8–418.6 MiB/s.

## 2026-10-12 — wire version 2: mixed pairs refused at the first frame; READ_ACK probe
- **`SN_VERSION` is 2.** Correlation is that version 2 adds the `SN_STAGED`
  status and the `SN_READ_PROBE` frame. A frame from another version is refused
  at the first frame, counted as `version_mismatch` (never as corruption) and
  reported: "peer speaks wire version N, this build speaks 2". Previously a
  mixed pair formed a session and failed mid-operation with a bad_frames trail.
- **`SN_READ_PROBE` (opcode 16)** closes ok 24: a zero-copy READ response is
  never re-burst, so a READ_ACK lost while the connection was idle failed the
  responder's QP and could strand a crossing operation. The responder now asks
  and the requester answers from its recorded completions.
- Zero-copy READ completions now record `last_read`/`have_last_read` like the
  staged path always did; without that a probe had nothing to answer from.
- Offline: 39/39 isolated, 66 green, and three mutations each caught by the
  intended test. Wire tests cover the new opcode and the version check.

## 2026-10-12 — zero-copy SEND into an unaligned receive buffer no longer fails both QPs
- **Bug:** a zero-copy SEND (aligned source, more than 64 KiB) matched to a
  receive buffer that is not frame aligned failed both QPs. That is legal in
  verbs and common, because `malloc` returns +16. Reproduced with the new
  `--recv-off`: the first iteration failed with "remote invalid request".
- **Fix:** the receiver answers with the new ACK status `STAGED` (5),
  consuming nothing. The sender resends the same operation staged. `SEND` and
  `ZC_SEND` replay as one class, so a late duplicate is harmless.
- **Tests:** ok 37 failed first (37/37 isolated), and the identity mutation
  is caught.
- **Hardware:** +16 and +4097, on CPU and GPU memory, all byte-for-byte, with
  400 refusals and 400 staged resends per side per run. Regressions pass and
  throughput is unchanged.
- **Tool:** the overrun check now scans only the bytes outside the range. It
  had been costing default-geometry runs about 15% of their wall rate.
- `docs/ZEROCOPY_VERBS.md`, round fifteen.

## 2026-10-12 — GPU-direct G3 and G4: staged paths through GPU memory; the release is required
- **G3:** `strix-verbs-smoke --len/--off` sets per-slot transfer geometry.
  WRITE, READ and SEND on CPU and GPU memory, at 3,000 B (staged), 1 MiB at
  offset 100 (staged) and 2,093,055 B (zero-copy with a partial last frame):
  all 18 combinations pass byte-for-byte with no overrun. This was also the
  first hardware run of the staged paths at volume.
- **G4:** `--gpu-kernels` runs GPU kernels that produce and check the data,
  with a positive control and a "hot" mode that keeps the probed lines
  resident in L2.
  - Release and acquire on: 0 mismatches.
  - Acquire off: 0 mismatches.
  - **Release off: 5–97% of iterations stale**, so the producer's
    system-scope release is required.
  - The first, non-hot G4 run had passed every arm because its clears evicted
    the lines under test.
- `docs/GPU_DIRECT_VERBS.md`, "Results". Remaining: hot-unplug with GPU MRs.

## 2026-10-12 — GPU-direct v1: GPU memory as verbs MRs, GPU-to-GPU byte-for-byte
- **What:** `ibv_reg_dmabuf_mr` on `hipMalloc` memory now works.
  - **Kernel:** `reg_user_mr_dmabuf` imports through
    `ib_umem_dmabuf_get_pinned_with_dma_device`, attached to the NHI (this IB
    device has no DMA device of its own). The data path uses the exporter's
    mapping as is, with no re-map and no sync. A `dma_buf_vmap` gives the
    staged paths CPU access.
  - **Provider:** `reg_dmabuf_mr` forwards to `ibv_cmd_reg_dmabuf_mr`.
  - **Smoke tool:** `--gpu` mode, with HIP `dlopen`ed.
  - Design in `docs/GPU_DIRECT_VERBS.md`.
- **Validated:**
  - GPU-to-GPU `write`/`read`/`send 2000` byte-for-byte.
  - Forced READ fallbacks through GPU memory: 18 fallbacks, all byte-for-byte.
  - Three NHI attachments per host while live, zero after about 30 runs (no
    leaks).
  - `kill -9` mid-transfer releases cleanly.
  - Offline: object tests ok 5/6 with mutation checks, and the provider test
    on the hosts' rdma-core 58.
- **Throughput:** transfer-only is now printed by every verified mode. GPU
  memory WRITE median is 1,289 MiB/s per direction against 1,008 for CPU
  memory (5 runs each, non-overlapping ranges); SEND is 1,183 against 1,052
  (overlapping).
- **Finding:** earlier verified-mode wall rates (410–490 MiB/s) were bound by
  the test tool's own pattern work. The link moves about 1.0–1.3 GB/s per
  direction.
- **Open:** G4 (GPU-kernel stale-cache gate), hot-unplug with GPU MRs, and
  small/unaligned operations on GPU MRs. All are in `TODO.md`.

## 2026-10-12 — first hot-unplug test: two pulls, both recovered automatically
- **Idle pull:** both hosts removed the verbs device cleanly. Replugging,
  the XDomain was found again and the driver re-probed and reached ACTIVE about
  1.5 s later, with every mode then passing at full rate.
- **Mid-transfer pull** (bidirectional zero-copy `read 20000`, about 420 MiB/s
  each way): both applications got `EIO` and exited within about a second. Both
  kernels stayed clean. After replugging the link was ACTIVE about 1 s later,
  and full `read`/`write`/`send 2000` runs passed byte-for-byte. No wedge.
- **Driver bug:** `sn_rings_stop()` re-stopped already-stopped data rings when
  retried on EAGAIN (hot unplug makes that routine), so the core warned "TX ring
  2 already stopped". Fixed with a `data_rings_started` guard and a
  source-contract test; the mid-transfer pull was then warning-free.
- **Cosmetic:** the idle poller slept uninterruptibly, showing as D state and
  adding 1 to the load average. It now uses `wait_event_idle_timeout`.
- **Process error:** a remote `pkill -f hp-monitor` matched its own shell and
  aborted a build-and-reboot step. The step-1 monitor logs were then deleted;
  the kernel log was recovered from the persistent journal.
- Remaining unplug cases are in `TODO.md`.

## 2026-10-12 — 90-minute endurance: 120/120
- 40 rounds of verified `write 2000`, `send 2000` and `read 2000` on one boot,
  all fault injection off. All 120 runs passed byte-for-byte in 5,445 s, about
  1.83 TiB per direction, with `bad_frames 0` and no QP error.
- Medians: write 438.70, send 452.78 and read 412.23 MiB/s.
- Natural timeouts, all recovered: 18 READ runs (25 fallbacks, all served) and
  4 WRITE runs (5 ACK probes).
- `docs/ZEROCOPY_VERBS.md`, round fourteen.

## 2026-10-12 — ACK loss injected at volume
- `ack_drop=N` drops every Nth ACK or READ_ACK. With `ack_drop=100`, 3 runs
  each of `write 2000`, `send 2000` and `read 2000` passed byte-for-byte, about
  80 drops per side per run. SEND/WRITE recover through exactly one ACK probe
  each, and READ through the next request's implicit acknowledgement. No QP
  error. Known limit kept: a lost READ_ACK followed by an idle connection fails
  the responder (ok 24). `docs/ZEROCOPY_VERBS.md`, round thirteen.

## 2026-10-12 — natural timeouts traced to a withheld last frame at the NHI
- **What:** a new `stall_snap` `tmo_*` snapshot, taken at every zero-copy
  timeout, plus `since_land_us` and `max_pass_gap_us`. On a fresh boot, 6 of
  10 `read 2000` runs each had one natural fallback.
- **Finding:** the requester is always missing exactly the burst's last 4 KiB
  frame and has a buffer posted for it. The responder's NHI holds that frame
  posted but untransmitted for more than 67 ms, and then sends it. Both pollers
  are current, and core and hardware ring indices agree. This is consistent with
  a withheld E2E credit grant, and matches upstream reports of E2E credit-return
  trouble on ASMedia and on Strix Halo with multiple E2E rings.
- **Impact:** about one 100–200 ms stall per 8,000 operations on a bad boot,
  handled correctly by recovery, under 1% of throughput. Poller gaps of up to
  30 ms were also measured; they are not the cause.
- **Open (a design decision):** running the control rings without E2E, or a
  software credit scheme on the data ring. Recorded in
  `docs/ZEROCOPY_VERBS.md`, round twelve.

## 2026-10-12 — zero-copy SEND/WRITE: the same E2E starvation, reproduced and removed
- **What:** zero-copy SEND and WRITE (both on by default) still restarted the
  receiver's data RX ring on a duplicate burst descriptor, the one-sided restart
  that round nine showed starves the peer's data TX. A lost or late ZC_READY
  reaches it.
- **Reproduced:** `zc_send_fault=100` (new diagnostic parameter) failed a
  `write 2000` with RETRY_EXC at iteration 52 on both hosts. `stall_snap` showed
  posted TX frames against matching posted RX buffers in both directions, with
  nothing moving. The same boot passed with no injection.
- **Fix:** a sender bursts each operation once and after a drained timeout
  only probes for the ACK. A receiver answers a duplicate with ZC_READY when
  nothing has landed and otherwise ignores it. `sn_data_recv_restart()` is
  deleted.
- **Validated:** fresh boot with `zc_send_fault=100`: `write 2000` 20/20 and a
  new verified `send 2000` mode 20/20 byte-for-byte, 1,600 injected faults per
  side per mode, no QP error. READ with its fault injection and every mode with
  faults off passed on the same boot.
- **Also:** ok 10 and ok 14 ("lost burst") had never lost a burst. They were
  rewritten to really drop it. `bench/scripts/` gained the smoke and streak
  runners, and `strix-verbs-smoke` gained `send N`, a SEND/RECV mode with
  byte-for-byte verification.
- **Evidence:** `docs/ZEROCOPY_VERBS.md`, round eleven.

## 2026-10-12 — zero-copy RDMA READ on by default
- **What:** `SN_ZC_READ = 15` (added 2026-10-11) is now the default for eligible
  READs. It runs at 408–418 MiB/s against 62.6 MiB/s staged, ~6.6×.
  `zc_read=0` is the kill-switch. The bar it cleared on a fresh boot of both
  hosts: 20 consecutive `read 2000` runs (16,777,216,000 B per direction each)
  passing byte-for-byte with the timeout recovery forced and firing in every
  run. In those 20 runs, 92 fallbacks fired and all 92 were served, with no
  QP error. A 3-run stress addendum at 10× the fault rate also passed.
- **The path there:** the first hardware runs failed once retries started. The
  original recovery re-burst on a duplicate request and restarted the
  requester's data RX ring under a live burst, and both turned out to be
  unsound. Recovery was rebuilt as a requester-driven staged-`SN_READ` fallback
  for the same operation. That fallback worked, but a residual remained: the
  zero-copy READ *after* a served fallback sometimes stalled. The best streak
  was 5 runs.
- **Root cause, found by instrumentation:** `native_stats` now exports ring
  and QP state, and a new `stall_snap` attribute freezes the driver's ring
  indices, the QP state and `tb_ring_get_stats()` for both data rings at the
  moment a stall is detected. 15 natural runs produced no timeout, so a
  `zc_read_fault=N` parameter forces one. Two induced stalls out of two showed
  the same thing: the requester's NHI held 63 posted RX descriptors, the
  responder's held 63 posted TX descriptors it never sent, and TX completed
  equalled RX completed exactly. This was E2E credit starvation, beginning at
  the fallback completion's one-sided `tb_ring_stop`/`tb_ring_start` of the
  requester's data RX ring. Restarting both ends cleared it.
- **Fix (in this driver; the thunderbolt core is untouched):** a data RX ring
  is never restarted one-sided on this path. The responder always posts and
  drains its zero-copy reply in full before serving the staged one, reverting
  7977ae2's truncation. The requester completes only after both the staged
  reply and the abandoned burst have landed, so every posted buffer is consumed
  and nothing needs reclaiming. A reply that never lands, which lossless E2E
  cannot produce, now fails loudly instead.
- **Tests:** the harness models E2E starvation (`e2e_model`). ok 31
  (`zc_read_fault`) and ok 32 (round nine replayed) failed first. ok 19, 28,
  29 and 30 were rewritten to the new contract. In isolation the engine suite
  passes 32/32 with the fix; with the fix reverted, exactly those five fail.
  `make check-native-verbs` is 54/54.
- **After the flip:** both hosts rebooted on the default-on build with no
  override and report `zc_read=Y`. The SEND smoke, `write 200` (374.80 MiB/s)
  and `read 2000` (411.12 MiB/s) all passed byte-for-byte. The `read 2000`
  rode out one natural timeout per side through the fallback, uninjected.
- **Open:** a retried zero-copy SEND/WRITE descriptor still restarts the
  receiver's data RX ring (`sn_receive_zc`). It has not misbehaved in
  validation, but it is the same pattern.
- **Evidence:** `docs/ZEROCOPY_VERBS.md`, rounds one to ten and "Outcome";
  commits 2ea27f0, ebec8f0, 1ab0a0b, 65bab6b and this one.

## 2026-10-10 — repository generalised; RDMA READ/WRITE hardware-validated
- **What:** The repository stopped being a single-workload tensor transport and
  became general RDMA support between two Strix Halo hosts. Every artifact of
  the original workload-specific framing was deleted rather than renamed — 620
  files, including all of `bench/results/`, the workload-shaped traffic tool,
  the managed-lifecycle reconcile subsystem with its systemd units, udev rule,
  modules-load and sysconfig files, the patch-swap helper, the profile-analysis
  scripts and the workload integration contract doc. Docs were reframed, and figures whose
  only provenance was a deleted result file are now quoted inline with their
  measurement dates. `git grep -i` for the old workload names is empty;
  `make`, `make check` and CI are green.
- **Kept deliberately:** `tools/tests/` and `tools/systemd/tbstream-lifecycle.md`
  in reduced form. What remains is workload-free general infra — one
  least-privilege assertion that `99-tbstream.rules` keeps `MODE=0660` and
  `GROUP=tbstream` on a DMA-mappable character device, and a doc that now states
  plainly that no systemd units are involved and that the native verbs path does
  not use this interface at all.
- **Zero-copy RDMA WRITE:** `SN_ZC_WRITE = 14` added. An eligible WRITE now
  places payload straight from MR pages into the peer's remote MR instead of
  staging through `sn_mr_copy()`. On by default; `zc_write=0` is the
  kill-switch. Unlike `SN_ZC_SEND`, which clears address/rkey because payload
  lands in a receive WQE the peer posted, `SN_ZC_WRITE` carries both so the
  responder can resolve the landing zone.
- **The bug hardware found:** `write 200` failed 3/3 on payload verification —
  retry-correlated, with both the failing iteration (22, then 32) and the
  failing host moving between runs. Cause: restarting a burst re-sends the
  descriptor, the peer zeroes `zc_received` for it, and frames from the
  superseded attempt that were still queued in the data TX ring then get counted
  into the new one. `sn_data_recv_restart()` flushes frames already received but
  cannot recall frames still in flight, and a 2 MiB burst is 512 frames against
  a 64-slot ring, so partial posting is the normal case. The byte count
  overshot, the for-CPU sync that keyed on exact equality was skipped, and a
  buffer assembled from two attempts completed as `IBV_WC_SUCCESS`.
- **Fix:** the retry path defers the restart until `sn_data_tx_drained()`,
  bounded by the retry budget so a ring that never drains fails the QP with
  `IB_WC_RETRY_EXC_ERR`; plus an overshoot guard that fails the QP with
  `IB_WC_GENERAL_ERR` instead of completing. The offline suites could not catch
  this because their `sn_data_send_burst` is atomic — one `memcpy` plus an
  immediate byte count — so a partial burst, a stale in-flight frame and an
  overshooting count were all unrepresentable. `ok 17` now models it by losing
  the completion ACK and refusing to drain. Reaching the transient `SN_ZC_SENT`
  state needs hand-driven stepping: `sn_ack()` only queues into the control ring,
  so the responder must be progressed before its `ZC_READY` can be delivered.
- **Validated:** after a clean reboot and bring-up, `write 200` three times and
  `write 2000` once all passed — 15.6 GiB (16,000 MiB) per direction verified byte-for-byte
  at 356–456 MiB/s, `bad_frames` 0, 10,400 zero-copy bursts, exact
  `placed_write_bytes` accounting. `read 200` passed over 1,677,721,600 bytes
  byte-for-byte. Zero-copy WRITE is ~7× the staged path (449.78 vs 58.81 MiB/s).
  `check-native-verbs` went 31 → 38 assertions over the day.
- **Baseline correction:** bulk SEND after the clean reboot measured 1127–1191
  MiB/s (mean 1158 over 5 runs), at or above the 1070–1156 MiB/s previously
  recorded for script-brought-up post-reboot runs. The 1182–1238 MiB/s headline
  band was measured pre-reboot and is not the like-for-like comparison — worth
  remembering before calling a post-reboot number a regression.
- **Operational notes:** `strix_nhi` must still be loaded once per boot; two
  re-probes survived this session but re-probing after heavy bursts can wedge the
  router's DMA path config space, clearable only by power cycle, so it is a
  gamble and not a tuning loop. Set module parameters via `modprobe.d` and take
  one boot per value. The smoke tool's TCP rendezvous port must be open in
  firewalld — a blocked port surfaces as `errno=113` on the RDMA connect and
  reads exactly like a link failure.

## 2026-10-06 — native verbs: full two-host bring-up over the provider (hardware-validated)
- **What:** The experimental native NHI verbs backend (`kernel/verbs/`,
  `providers/strix_nhi/`) passed its full bring-up on the lab nodes (max/max2,
  Fedora 43 / 7.2.8). Two-host SEND/RECV exchange PASS (0/1/3984-byte and 2 MiB
  windows, 18.9 MB, ERR flush), repeated module reload cycles, and an
  unmodified ROCm tensor-parallel inference workload over the provider
  (`--transport rdma --rdma-device strix_nhi0 --rdma-gid-index 0`): both ranks
  bound, 377 MB placed through SEND/RECV, ~140k frames per direction, zero bad
  frames, working 128-token inference, no kernel warnings.
- **The three hardware bugs found in bring-up** (documented in
  `kernel/verbs/README.md`): (1) `sof=0` broke multi-packet frame reassembly —
  >252-byte frames arrived as CRC-flagged pieces with intact content; the fix
  is tbnet's framing `sof=FRAME_START(1), eof=FRAME_END(2)`. (2)
  `RING_FLAG_E2E` is required on both rings (unlike tbnet's RX-only) or large
  transfers wedge on E2E credit accounting. (3) The XDomain in-HopID must stay
  clear of thunderbolt-net's login (HopID 8) — allocate from 10 up — or TB-IP
  re-login breaks and its carrier (which our rings gate on) never rises.
- **Also in this effort:** kernel migration to 7.2.8 (the 20-patch zero-copy
  series rebased; the 7.1 backport series is upstream in 7.2), and a redesign
  of the session handshake to a wire-carried dual HELLO/HELLO_ACK +
  BIND/BIND_ACK exchange (the property channel now carries only static prtc* +
  a write-once `rxhop` rendezvous), which eliminated the stale-snapshot class.
- **Next:** throughput/latency A/B against the stream path (the keep-native-vs
  -stream decision data); hardware RDMA READ/WRITE (the validated consumer
  path is SEND-only); hot-unplug and malformed-peer injection.

## 2026-08-25 — TP exchange probe: 3.2 ms/token — tensor parallelism clears the bar
- **What:** Built `tbstream-tp-exchange` (full-duplex simultaneous 28 KiB
  partial-sum exchanges through imported pools both directions, TCP start
  barrier honoring the never-transmit-toward-inactive-peer rule, in-wave
  float reduce with exact analytic verification) and ran the {spin, reap}
  × {transport-only, +reduce} matrix at sustained cadence on the node
  pair: spin 29.0 µs/exchange (2.61 ms/90-exchange token), spin+reduce
  35.2 µs (3.17 ms), reap 52.3 µs (4.71 ms), reap+reduce 75.6 µs
  (6.80 ms). Zero drops, dmesg spotless, reduce sums bit-exact, and the
  production TCP-served workload untouched throughout. Follow-up
  `hip-event-before-spin`
  verified on both gfx1151 hosts that a service-thread event sync returns
  while a later same-default-stream one-CU spin remains active — the
  exact deadlock-sensitive record-event-then-spin enqueue shape.
- **Why:** The consumer workload's go/no-go criterion for building TP mode was
  sustained sync ≤ 5 ms/token at the real exchange shape.
- **Impact:** **TP clears the bar with 1.8 ms of margin** in the realistic
  spin+reduce arm → projected ~27 t/s vs today's 14.3 (≈1.9×). Full
  duplex costs ~2 µs over half-RTT (rings don't contend); reap loses to
  per-exchange dispatch+sync, not interrupts; the single-workgroup
  UC-payload reduce is conservative. Fidelity notes recorded: in-band
  stamps force whole-pool UC in spin mode (one MTYPE per imported pool)
  at no cost for streaming payloads; RX repost requires both the driver
  event and completion of the final GPU slot reader; and a consumer must
  event-sync, never stream-sync, before host submission. The remaining work is
  the consumer's (ROCm gate ops + NHI TP backend). Measured 2026-08-25 on the
  lab host pair.

## 2026-08-24 — Patch 15 validated; the TB link wedge is reproducible
- **What:** Wrote and validated patch 15 (`0015-...Skip-CLOSE-toward-an-
  already-closed-peer.patch`, host tree a48b0ee1f): release skips sending
  CLOSE when the peer's CLOSE already arrived (its RX path is gone; our
  frame could never complete), and the TX flush-timeout warning is
  ratelimited. En route, root-caused the Window-B link wedge to a reliable
  repro: stream TX toward a peer with no active device stalls on zero E2E
  credits and wedges the whole XDomain connection on teardown (TB-IP
  included; config-space timeouts; survives tbnet reload, service rebind,
  and NHI PCI rebind; only reboot heals). New ops rules adopted on both
  sides: never transmit toward an unopened peer, never leave both devices
  closed with the timer stopped, worker-first stop order for future NHI
  prod.
- **Why:** The 78-warning dmesg flood in Window B and the two link wedges
  were the week's only kernel-side blemishes.
- **Impact:** All close-ordering scenarios now exit with zero warnings
  (normal, SIGKILL mid-stream with CLOSE still delivered from the killed
  side, imported-TX dedicated CLOSE frame), dmesg spotless, and the production
  TCP-served workload untouched throughout. The flood/ratelimit arm was skipped
  deliberately — generating uncompletable CLOSEs IS the wedge trigger.
  Follow-ups: TX-credit watchdog + firmware-vs-driver wedge
  investigation. Validated 2026-08-24 on the lab host pair.

## 2026-08-23 — Pass gate 6; measure sub-5 µs GPU-polled exchange for TP
- **What:** Completed gate 6 on the transient patch-14 module set: 17-case
  import rollback coverage (`tbstream-import-test`), GPU-written imported-TX
  → imported-RX transfer (`tbstream-gpu-tx`, release event/none arms, 64
  wraps word-exact), 5/5 close/reopen cycles, a mid-stream SIGKILL with
  clean CLOSE and recovery after 85,526 verified messages, and zero IOMMU
  faults across ~460 MiB of imported-pool DMA. Physical cable-pull/reboot
  and deliberate IOMMU/GPU-reset faults deferred as unsafe on the
  production pair. Then built `tbstream-tp-pingpong` (both directions
  imported on both hosts) and measured kernel-notified vs persistent-GPU-
  wave detection.
- **Why:** Close the remaining pre-integration correctness/fault gates and convert
  the hybrid tensor-parallel proposal from projection to a measured
  transport budget.
- **Impact:** Exchange RTT p50: 4 KiB 20.3 µs reap vs **9.8 µs spin**
  (~4.9 µs one-way); 32 KiB 57.7 vs **45.3 µs** with jitter collapsed (max
  88→47 µs); implied burst bandwidth ~1.6 GB/s/direction. Two findings:
  small `hipMalloc`s share slab BOs (the driver's same-BO rejection caught
  it; tools now pad to dedicated 16 MiB BOs — consumers must verify
  dedicated allocations), and gate-5 coherence is dispatch-scoped — a
  spinning wave never sees NHI writes through GPU L2, so persistent-kernel
  signaling needs uncached flag words (payload stays coarse). At these
  numbers ~120 TP exchanges/token cost ≈2 ms, supporting a ~1.8× hybrid-TP
  decode estimate whose kernel half is now the open question. One polish
  candidate: skip the final CLOSE toward an already-closed peer to silence
  benign flush-timeout warnings. Hosts restored to production and
  smoke-verified. Measured 2026-08-23 on the lab host pair.

## 2026-08-23 — Pass gate 5: imported native GPU pools carry real NHI traffic
- **What:** Implemented zero-copy patch 14 (`TBSTREAM_ZC_IMPORT`): lazy ring/
  path activation so imports always precede activation, an atomic
  transactional DMA-BUF pool import for either or both directions with
  reverse rollback, guarded (never-synced) imported frames with mmap holes
  and rejected legacy read/write, and a dedicated page-backed CLOSE control
  frame for imported-TX sessions. Strict checkpatch/W=1 clean against the
  exact 7.1.5 tree. Built the `tools/stale-cache` two-host harness (CPU
  sender with generation-stamped patterns; HIP receiver importing a poisoned
  native pool as the live RX ring and verifying every message with GPU
  digest kernels), live-swapped the patch-14 module transiently on both
  hosts (max2's Secure Boot is now disabled — byte-identical module reuse,
  no signing), and ran the full matrix at ring 256 (L2-resident pool) and
  ring 4096 (production geometry).
- **Why:** Gate 5 of the native HIP DMA-BUF experiment: prove NHI DMA into
  reused hot native-GPU RX slots is correct under alternating generations
  before any workload integration, and characterize which acquire mechanism is
  actually required.
- **Impact:** First-ever real stream traffic into native `hipMalloc` memory
  with zero CPU copies: 6,656 messages / 448 MiB / 448 pool wraps across
  seven arms (coarse/uncached × event-acquire/none, adversarial prewarm,
  production geometry) — all word-exact with zero event drops or failures.
  No stale-cache failure was producible even with slots deliberately
  cache-resident during DMA writes and no acquire — strong evidence of
  I/O-coherent NHI writes on Strix Halo — but the explicit timing-enabled
  `hipEventReleaseToSystem` acquire remains the production contract. Both
  hosts were restored to the production module set and smoke-verified.
  Gate 6 (imported TX→RX plus fault/rollback coverage) is unblocked;
  gate 7 touches a live inference workload and awaits explicit operator
  go-ahead. Measured 2026-08-23 on the lab host pair.

## 2026-08-23 — Pass gate 4: live DMA-BUF import probe on the real NHI
- **What:** Wrote the `tbstream-hip-export` companion (dedicated coarse/
  uncached/fine-grain HIP allocation, base/full-range check, GPU fill,
  device quiesce, DMA-BUF export, fork/exec of the probe with an inherited
  fd), fixed the probe's udmabuf fallback (`_IOW` ioctl, `F_SEAL_SHRINK`
  seal), and ran the gate-4 matrix on `max` via a transient live swap of the
  gate-3 13-patch `thunderbolt_stream.ko` with `zc_diagnostic_dmabuf=1`.
  Nothing was installed; the production module was restored, the 9/9 endpoint
  republished, and a live chat completion verified the untouched TCP-v3
  production path. `max2` was never touched.
- **Why:** Gate 4 of the native HIP DMA-BUF experiment: measure real import/
  map geometry against the NHI DMA device before writing any imported-pool
  mode.
- **Impact:** Coarse and uncached native HIP pools map through the enabled
  IOMMU as a **single fully-covering, frame-aligned DMA segment** at 16 MiB
  and 256 MiB in both directions (udmabuf control: uniform 64 KiB segments,
  full coverage) — ideal geometry for the slot flattener. The fine-grain arm
  is unavailable on this platform: the allocation reports coarse-grain
  coherency and XNACK is hard-disabled (`HSA_XNACK=1` has no effect), so
  gate 5 must use coarse+explicit-acquire vs. uncached as its arms. Gate 5
  (stale-cache ownership with real traffic and a GPU payload digest) is now
  unblocked; it needs a MOK-signed two-host deployment, which also covers the
  deferred `max2` replication. Measured 2026-08-23 on the lab host pair.

## 2026-08-17 — Implement the gate-3 no-traffic DMA-BUF import probe
- **What:** Added zero-copy patch 13 (`TBSTREAM_ZC_DMABUF_PROBE`) with the
  shared `stream-sg.h` segment-validation/frame-flattening helper, the
  `tools/dmabuf-probe` userspace runner (inherited fd or CPU-only udmabuf),
  54 SG geometry unit checks, and series-test coverage for the ABI, privilege
  gate, transactional rollback, and no-descriptor invariants. Verified the
  hosts are reachable and unchanged (production TCP v3, tbstream published,
  IOMMU translated), then compiled the patched module set against the exact
  7.1.5-101.fc43 tree on `max` without installing anything. Two findings were
  caught by that exact-tree gate: 7.1.5 wants the quoted
  `MODULE_IMPORT_NS("DMA_BUF")` form, and the host's `~/src/linux-stable` was
  a stale mid-series working tree (snapshotted, reset, now tracks the patch
  series by `git am`). Strict checkpatch is clean apart from the series-wide
  new-file MAINTAINERS note.
- **Why:** Gate 3 of the native HIP DMA-BUF experiment: build and validate the
  probe against the exact kernel tree without deploying it, so a later
  authorized host run only has to measure, not debug, the import path.
- **Impact:** Nothing was installed or reconfigured on either host; the loaded
  modules and production services are untouched. Gate 4 is now unblocked: set
  `thunderbolt_stream.zc_diagnostic_dmabuf=1`, run `tbstream-dmabuf-probe`
  for udmabuf first and then coarse/uncached/fine-grain HIP exports in both
  directions, and compare covered bytes, entry counts, alignment, and largest
  segment against the flatten rules before any imported-pool mode is written.
  The macOS case-collision phantom files in `linux/` bit once during patch
  authoring; the regenerated patch carries only stream.c, stream-sg.h, and
  the UAPI header.

## 2026-08-14 — Identify and bound a native HIP DMA-BUF path to the USB4 NHI
- **What:** Re-audited the NHI, AMDGPU, ROCm, and consumer data paths and ran initial read-only topology/memory checks on both Strix hosts. The GPUs have only 512 MiB of BIOS VRAM and about 124 GiB of GTT, so a workload's large native HIP allocations are system/GTT pages. The installed HIP 7.13 runtime exposes DMA-BUF export; a temporary 4 MiB `hipMalloc` gate on `max` exported successfully, and a diagnostic CPU mmap saw the exact GPU-written pattern. A subsequent importer/synchronization audit used only local Linux, ROCm, and consumer source and did not access either host. The public gfx1151 wheel manifest resolves the exact HIP build to TheRock `6d2136cd12be` and `rocm-systems` `79e85e1468f9`; the apparent `3309c6114a` suffix is a generated package hash, not the public source commit.
- **Why:** Distinguish physically impossible one-sided RDMA from achievable GPU-addressable DMA message passing, find a way around the measured penalty of NHI-owned `hipHostRegister()` pages, and identify the exact ownership contract before writing a live driver.
- **Impact:** True rkey/remote-VA/atomic/GPU-initiated RDMA remains impossible, but fixed native HIP pools should be addressable by the NHI through a bounded DMA-BUF importer. The source follow-up found two critical constraints: current stream `open()` activates paths before an import ioctl can run, and an idle HIP synchronize is not an RX cache acquire. The design now requires lazy path activation, exact SG/offset validation, reverse rollback, direction-correct DMA-BUF mapping, explicit TX system release, and a source-pinned or newly supported RX system acquire. No-traffic mapping and stale-cache gates must pass before workload integration. Full evidence: `docs/GPU_TO_GPU_FEASIBILITY.md`.

## 2026-08-05 — Repair NHI lost interrupts and fresh-open path activation
- **What:** Added zero-copy patch 10 progress diagnostics, then used live descriptor/IRQ snapshots to separate two failures. Patch 11 flushes posted non-auto-clear MSI-X acknowledgments through a safe NHI readback; patch 12 starts and fully primes RX before enabling XDomain DMA paths and completes partial ring-buffer cleanup. The full twelve-patch series passes 38/38, strict checkpatch, independent review, byte-identical two-host builds, installed/initramfs hash verification, and a clean reboot.
- **Why:** At the original asymmetric stall, hardware and the tail descriptor had completed while software and the interrupt count were one event behind; a diagnostic-only worker kick harvested it. The separate immediate-reopen stall showed posted TX but zero hardware completion on both peers and did not respond to a kick, matching the stream driver's path-before-ring/E2E-credit ordering rather than the interrupt race.
- **Impact:** With kicks disabled, the pair passed 2,880 exact workload-shaped exchanges across 27 sessions, 26 close/reopen transitions, and 921,600 descriptor completions without kernel transport errors. Required-NHI CPU-copy completed 22 full-model requests and confirmed-mapped NHI completed 12 with zero mismatches or restarts. Five controlled 800-token cohorts measured 10.9421 tok/s CPU-copy NHI, 10.9438 mapped NHI, and 10.9540 TCP v3: no speedup (-0.1081%/-0.0930%). Temporary NHI service overrides were removed and the production TCP-v3 units restored; NHI is now a qualified experimental candidate pending longer soak and active peer-reboot tests. Measured 2026-08-05 on the lab host pair.

## 2026-08-04 — Deploy five-patch stream stack; pass one-way and ROCm gates
- **What:** Built and deployed the eight-patch USB4STREAM backport plus all five zero-copy patches on `max` and `max2`, installed the exact-vermagic module set, reloaded it live, restored the stream and Thunderbolt IP link, and rebuilt both initramfs images. Added patch 5 after a verified 64 KiB run exposed that last-frame-only RX interrupts could suppress a following CLOSE; patch 5 interrupts both message-boundary descriptors. Ran one-way verified/throughput tests, exclusivity regression, a targeted interrupt check, and full-pool ROCm mapping on both GPUs.
- **Why:** This closes the hardware decision gates before consumers adopt persistent NHI mappings and records the boundary condition found only under a receive-ring wrap.
- **Impact:** Verified one-way sender rates were 100.5 MB/s at 4 KiB, 512.3 MB/s at 64 KiB, and 1052.1 MB/s at 1 MiB. A final 512 x 1 MiB run reached 955.9 MB/s with only 24 aggregate Thunderbolt interrupts per host. Both Radeon 8060S GPUs read and wrote all 16 MiB of the mapped TX pool correctly. Module paths, vermagic, initramfs contents, stream devices, and IP connectivity all pass; the CPU-copy backend is cleared to proceed. Measured 2026-08-04 on the lab host pair.

## 2026-08-04 — Prepare reproducible RX/ROCm gates
- **What:** Reconciled the missing RX interrupt-suppression work as backward-compatible zero-copy patch 4 (`POST_RX_FLAGS` with final-frame interrupt mode), with automatic userspace fallback to legacy `POST_RX`. Added `tools/rocm-map/tbstream-hip-map`, which safely tests GPU read/write access to TX pool pages without touching NHI-owned RX pages. Fixed `host-build.sh` to incrementally apply all eight backport and four zero-copy patches.
- **Why:** The logged deployed behavior was not reproducible from the repository, the build script stopped after the base backport, and the consumer's stack-temporary bindings cannot own persistent NHI mappings or safely demultiplex mixed completions.
- **Impact:** All offline-applicable userspace, patch, script, and documentation gates pass. The ROCm binary cannot be compiled on the macOS development host because `hipcc` is unavailable; patches 3/4, `ztx`/`zrx`, and the ROCm mapping gate require an explicitly authorized rollout to the two Linux hosts before backend implementation should cross the hardware decision gate.

## 2026-08-04 — Add one-way zero-copy benchmark modes and harden slot ownership
- **What:** Added `ztx`/`zrx` to `tools/pingpong` for one-way zero-copy throughput, with full TX-completion draining, message-geometry checks, and optional bit-pattern verification. Fixed batched `REAP` handling that could discard trailing RX events, hardened numeric parsing and sub-8-byte verification, added strict macOS/Linux builds, and documented the implemented zero-copy series. Added patch 3 requiring exclusive zero-copy device ownership so separate opens cannot share and corrupt device-wide slot cursors.
- **Why:** This is the next recorded step after the RTT benchmark. One-way measurement separates NHI transfer time from `zpong`'s intentional whole-message store-and-forward echo, while exclusive ownership makes the proof-of-concept UAPI's cursor model enforceable.
- **Impact:** Offline build and read/write socketpair tests pass. The new zero-copy modes and exclusivity patch still need deployment on the two Linux hosts for hardware measurement. The historical RX-interrupt-suppression note is now represented by backward-compatible patch 4; its exact compatibility with any host-only prototype must be checked during rollout.

## 2026-08-02 19:18 — Ship zero-copy slot mode; CPU and interrupts halve, RTT is an echo artifact
- **What:** Implemented, deployed, and measured the zero-copy UAPI (`kernel/zerocopy/` 2-patch series): `RING_FRAME_NO_INTERRUPT` in nhi.c, mmap'd frame pools + `SUBMIT_TX`/`POST_RX`/`REAP` ioctls + `TBSTREAM_DATA_MORE` message delimiting in stream.c, `zping`/`zpong` in pingpong. Verified bit-exact end-to-end.
- **Why:** Plan step 3. At 1 MiB the echo side spends **-48% CPU** (0.473→0.245 s/1000 msgs) and **-48% interrupts** (~269→~139/msg) at wire-parity throughput. RTT is parity-to-13%-worse — NOT a transport regression: rw `pong` pipelines within a message via per-frame wakeups while zc REAP is per-message store-and-forward, which matches a real consume-whole-buffer pattern.
- **Impact:** Gotchas: configfs stream groups pin `thunderbolt_stream` — rmdir before module reload (host-install.sh handles it now); stream configfs settings reset on reconfigure (a "tuned" comparison silently ran at default throttling once). v2: `POST_RX` flag to suppress all-but-every-k-th RX interrupt (~139→~2/msg). Next: `ztx`/`zrx` one-way modes, an NHI backend on the new UAPI, and the `hipHostRegister()` gate (plan step 4).
## 2026-08-02 18:54 — First USB4STREAM data between hosts; decision gate 1 passed
- **What:** Backported stack live on both maxes; a stream on service 1-2.1 → `/dev/tbstream0`. Verified pingpong: 4 KiB QD1 RTT **22.9 µs p50** (TCP ICMP floor: 64 µs, ~2.8×), bulk ~1.15 GB/s = TCP parity. Ring 4096 / throttling 0 tuning was near-noise → cost is per-4KiB-frame copy/processing (~4.4 µs/frame at 64 KiB), exactly what the zero-copy UAPI targets. Measured 2026-08-02 on the lab host pair.
- **Why:** Plan step 2 (stock baseline) and decision gate 1: stock materially beats TCP on latency → zero-copy kernel work is justified.
- **Impact:** Gotchas: max2's post-install boot loaded stock `thunderbolt.ko` (initramfs-era load; broke dependent modules, TB net down) — fixed by live reload + `dracut -f`, but watch both hosts' next reboots. Concurrent readers on one tbstream fd steal frames (incl. CLOSE) — `pkill -f pingpong` before reconfiguring; `ring_size`/`throttling` EBUSY while any fd is open. Next: `RING_FRAME_NO_INTERRUPT` nhi.c change + mmap slot-pool UAPI + `pingpong zc`.
## 2026-08-02 18:21 — Backport compiles on hosts; fix cross-module MODPOST
- **What:** First host build of the resolved series: `thunderbolt.ko` + `thunderbolt_stream.ko` compiled and linked clean on both maxes — the hand-resolved conflicts are compile-proven. `thunderbolt-net.ko` failed MODPOST (`tb_ring_throttling` undefined): it's built as a separate `M=` invocation and can't see symbols the freshly built thunderbolt.ko exports. Fixed in `host-build.sh` with `KBUILD_EXTRA_SYMBOLS=$SRC/drivers/thunderbolt/Module.symvers`.
- **Why:** Stock Module.symvers (kernel-devel) predates the backport's new exports; any two-stage external build with cross-module deps needs the first stage's symvers passed explicitly.
- **Impact:** Gotcha to remember: the `ssh ... | tail` pattern masked the build's exit code (background task reported success) — check artifacts, not exit codes, for piped remote builds. Rebuilds running; next is install+reload on max, sign+stage on max2.
## 2026-08-02 18:19 — Identify test hosts, hit max2 Secure Boot blocker, record TCP latency floor
- **What:** Test hosts are `jryates@max` (192.168.1.84) and `jryates@max2`, Fedora 43 (not Ubuntu as STRIXHALO.md suggests), kernel 7.1.5-101.fc43, TB link up as `thunderbolt0` 10.99.0.1/2 MTU 65520. Wrote `kernel/scripts/host-{build,install,sign}.sh`, synced repo to `~/strix-rdma` on both, started module builds. Baseline ICMP RTT over the link: min 37 / avg 64 / max 197 µs.
- **Why:** MODVERSIONS is off on Fedora → only exact vermagic match needed (LOCALVERSION=-101.fc43.x86_64 against vanilla v7.1.5). Gotcha: **max2 has Secure Boot + lockdown=integrity** (max does not) — unsigned modules won't load; needs MOK enrollment (host-sign.sh prepares it) or SB disabled in BIOS, either way a physical-console step.
- **Impact:** max can go end-to-end today; max2 blocks the two-sided stream smoke test until the user does the console step. The 64 µs avg RTT is the small-packet floor the NHI stream must beat at QD1.
## 2026-08-02 16:54 — Confirm NHI core change is required; map Mac-buildable work
- **What:** Verified in source that `ring_write_descriptors()` (`drivers/thunderbolt/nhi.c:245`) hardcodes `RING_DESC_POSTED | RING_DESC_INTERRUPT` on every descriptor — no client control. Also confirmed Docker/Colima/Lima are available for Linux kernel compile-checks.
- **Why:** Settles the plan's open question: per-message TX completion interrupts for the zero-copy transport need a small nhi.c core change (a `no_interrupt` flag on `struct ring_frame`); RX side must instead use the existing `throttling` knob/busy-poll since RX descriptors are pre-posted before message boundaries are known.
- **Impact:** Work order while hosts are busy: container compile-verify of the hand-resolved backport series, then the consumer transport abstraction (Mac-native, TCP loopback testable). Gotcha: the kernel tree is subtly broken on macOS's case-insensitive FS (`xt_CONNMARK.h`/`xt_connmark.h` collide → phantom diffs in `linux/`); kernel container builds must clone inside the container FS, never bind-mount the Mac checkout.

## 2026-08-02 16:23 — Scaffold repo and produce verified USB4STREAM backport series
- **What:** Scaffolded the repo (plan doc, kernel/, tools/, bench/), sparse-cloned mainline, and extracted the USB4STREAM work as a 9-commit series ending at `6db21d81`. Test-applied it on v7.1 with `git am -3`, resolved 3 conflicts (property.c `depth` param; xdomain.c hunks from unrelated refactors `4d5fc3f4`/`8b406099` not in the series), dropped the KUnit-only patch, and saved a clean-applying 8-patch series to `kernel/backport/v7.1/`. Wrote and loopback-tested `tools/pingpong` plus ConfigFS setup/bench scripts.
- **Why:** Hosts run 7.1.5; USB4STREAM lands in 7.2. Key finding: `stream.c` needs core APIs absent from 7.1.5 (`tb_ring_flush`, `tb_ring_throttling`, `tb_service_properties_changed`, ConfigFS, `tb_property_merge_dir`, new `tb_service`/`tb_ring` fields), so an out-of-tree module against stock headers is impossible — but the delta is confined to the thunderbolt stack, so rebuilding only `thunderbolt.ko` + `thunderbolt-net.ko` + `thunderbolt_stream.ko` as a set suffices (procedure in `kernel/README.md`).
- **Impact:** Unblocks step 2 of the plan (stock `/dev/tbstreamX` baseline) without a full kernel rebuild. Next: TCP baseline on hosts, then build/install the backported module set and run `bench/scripts/run-pingpong.sh`.
