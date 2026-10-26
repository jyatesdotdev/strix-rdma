# gufo on strix-rdma

gufo serves Qwen3.8 Flash-Next tensor parallel
over both hosts (TP2) on a `strix_nhi` verbs device. Measurements are in
`LOG.md` (2026-10-19 and 2026-10-25).

- `0001-tp2-accept-an-explicit-non-RoCE-v2-GID.patch`: the 4-line patch gufo's
  TP2 needs (our GID is IB-typed on an Ethernet-typed port). The lab build is
  fork `3eb33a5` with it applied.
- `gufo-tp2.service`, `run-gufo-tp2.sh`, `gufo-tp2.env.example`: TP2 as a
  persistent service on both hosts, with
  `tools/systemd/strix-verbs-bringup.service` bringing the device up at boot.

## The persistent setup on max and max2 (since 2026-10-25)

| | max (rank 0) | max2 (rank 1) |
|---|---|---|
| serves | HTTP on `0.0.0.0:8080` | nothing |
| model | Qwen3.8 Flash-Next **Q8_0** (unsloth, 188 GB) + the shared Q8_0 MTP head | same files |
| context | 262,144 tokens per session, 2 sessions (the model's maximum) | same |
| GPU memory | about 77 GiB | about 77 GiB |
| device | `strix_nhi0`, rail group over both cables (`rail_group=1`) | same |
| disk cache | `/var/lib/gufo-qwen-cache-tp2`, 128 GiB + 4 GiB staging; decides what is saved and restored | its half of each snapshot, same budgets |

Installed per host: the gufo binary as `/usr/local/bin/gufo-tp2`, the wrapper as
`/usr/local/sbin/gufo-tp2-run`, the bring-up script as
`/usr/local/sbin/strix-verbs-bringup`, both units under `/etc/systemd/system`,
`/etc/gufo-tp2.env` (mode 0600; the rank arguments and a shared control token)
and `/etc/modprobe.d/strix-rail-group.conf`. The binaries live in `bin_t`
paths because SELinux is enforcing and `/usr/local/libexec` is `usr_t`.

Behaviour, as tested on hardware:

- **Boot, in either order:** the bring-up waits for the peer's XDomain, and the
  wrapper waits for `strix_nhi0` to go ACTIVE, so a host that boots first
  simply waits. Neither holds up boot.
- **One rank restarts:** the other logs `tp_pair_lost action=exit` and exits,
  systemd restarts it after 15 s, and the pair is serving again in about 35 s.
- **Restarting the bring-up is refused:** reloading `strix_nhi` after its data
  plane has carried bursts can wedge the router until a power cycle.

Operations:

```sh
systemctl status gufo-tp2               # either host
sudo systemctl stop gufo-tp2            # both hosts, before running verbs test tools
sudo systemctl start gufo-tp2           # both hosts; either order
journalctl -u gufo-tp2 -u strix-verbs-bringup -b
```

The disk continuation cache keeps prompt prefixes across restarts and beyond
the in-memory snapshot cache (26.6 GiB with it on). Each rank stores its half
of every snapshot on its own host; rank 0 decides what is saved, restored and
evicted, and a half missing on rank 1 only turns a restore into a miss. Tested:
a 26,480-token prompt, 17.2 s cold, came back after a restart of both ranks
with 26,473 tokens from disk in 0.93 s, the same answer. It stores
continuation state (KV, recurrent state and the n-gram hash window); the
54 GB n-gram embedding table has its own bounded row cache and is read with
direct I/O. The single-host Q4 cache in `/var/lib/gufo-qwen-cache` is left
untouched.

Back to the single-host Q4 service on each host:

```sh
sudo systemctl disable --now gufo-tp2 strix-verbs-bringup
sudo rm /etc/modprobe.d/strix-rail-group.conf   # independent devices again, after a reboot
sudo systemctl enable --now gufo
```
