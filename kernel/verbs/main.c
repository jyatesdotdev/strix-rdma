// SPDX-License-Identifier: GPL-2.0-only
#include <linux/etherdevice.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/random.h>
#include <linux/pci.h>
#include <linux/sched.h>
#include <linux/rtnetlink.h>
#include <net/net_namespace.h>
#include <rdma/ib_user_verbs.h>
#include "strix_nhi.h"
#include "native_platform.h"

static bool enable;
module_param(enable, bool, 0400);
MODULE_PARM_DESC(enable, "Explicitly enable experimental native NHI software verbs");

/* Poller scheduling: drain this many passes per wake before yielding the
 * lock to uverbs, and busy-poll up to this many microseconds while cold
 * before sleeping. The 1 ms sleep keeps the maintenance tick (refresh,
 * rendezvous publish, handshake) that the old workqueue backstop provided.
 * The spin window is a runtime-tunable so the latency/CPU knee can be
 * measured on hardware without a rebuild or reload. */
#define SN_PASS_BUDGET	8
#define SN_IDLE_SPIN_US	128

static unsigned int idle_spin_us = SN_IDLE_SPIN_US;
module_param(idle_spin_us, uint, 0644);
MODULE_PARM_DESC(idle_spin_us,
	"Microseconds the poller busy-polls while cold before sleeping (default 128)");

/* Keepalive (round nineteen). The NHI's transmit path goes cold within ~50 us
 * of idle: the first frame after a gap costs ~20 us more, and a zero-copy burst
 * can strand its final frame for a whole retry window (round twelve's natural
 * stalls). While the session has carried real traffic within
 * keepalive_window_us, send one SN_CREDIT -- which every receiver ignores --
 * whenever the control TX ring has been idle keepalive_us. After the window
 * the keepalives stop and the poller sleeps as before, so an idle host goes
 * quiet. 0 disables it. */
static unsigned int keepalive_us = 20;
module_param(keepalive_us, uint, 0644);
MODULE_PARM_DESC(keepalive_us,
	"Send an ignored control frame after this many us of TX idle while the session is active (default 20, 0 off)");
/* 10 ms was too short: an application's CPU work between bursts (the smoke
 * tool's pattern check of 8 MiB) let the window lapse, and the next zero-copy
 * burst started cold and stalled. 30 ms sufficed; 50 ms leaves margin. */
static unsigned int keepalive_window_us = 50000;
module_param(keepalive_window_us, uint, 0644);
MODULE_PARM_DESC(keepalive_window_us,
	"Keep the transmit path warm this long after the last real traffic (default 50000 us)");

/* Defined here, consumed by sn_data_rings_start(). See strix_nhi.h for the
 * throughput/latency trade this dial controls. */
unsigned int sn_data_throttle_ns = SN_DATA_THROTTLE_NS;
module_param_named(data_throttle_ns, sn_data_throttle_ns, uint, 0444);
MODULE_PARM_DESC(data_throttle_ns,
	"Data ring interrupt moderation in ns, 0 to disable (default 128000; applied at ring start)");

/* Zero-copy RDMA WRITE, on by default; zc_write=0 is the kill-switch that puts
 * eligible WRITEs back on the staged control-ring path.
 *
 * This was briefly opt-in because a retry could corrupt payload: restarting a
 * burst re-sends the descriptor, the peer zeroes zc_received for it, and frames
 * from the superseded attempt that were still queued on the data TX ring then got
 * counted into the new one -- overshooting the byte count, skipping the for-CPU
 * sync that keyed on exact equality, and completing a buffer assembled from two
 * attempts as IBV_WC_SUCCESS.
 *
 * Two changes make it safe. The retry path now waits for the data TX ring to
 * drain before restarting a burst (sn_data_tx_drained), bounded by the normal
 * retry budget, so no stale frame can outlive the reset; and an overshooting
 * byte count fails the QP instead of completing. Validated on hardware over
 * 16.8 GiB per direction verified byte-for-byte at 449 MiB/s, bad_frames 0.
 * See kernel/verbs/README.md. */
bool sn_zc_write = true;
module_param_named(zc_write, sn_zc_write, bool, 0444);
MODULE_PARM_DESC(zc_write,
	"Let eligible RDMA WRITEs take the zero-copy data ring (default on; 0 forces the staged WRITE path)");

/* Zero-copy RDMA READ, on by default since it passed the same hardware bar as
 * zc_write: 20 consecutive read 2000 runs byte-for-byte with the timeout
 * recovery forced in every run (docs/ZEROCOPY_VERBS.md, round ten).
 *
 * The staged control-ring path pushes a 2 MiB reply through as ~512
 * individually headered fragments reassembled into read_incoming: 62.6 MiB/s.
 * The zero-copy path bursts the reply header-less straight from the source MR
 * into the landing zone the requester armed before sending the request, so it
 * needs no SN_ZC_READY round trip: about 410 MiB/s.
 *
 * Recovery is requester-driven. A zero-copy READ that times out falls back to a
 * staged SN_READ for the same operation; the responder finishes posting and
 * drains its burst, then serves the staged reply from a snapshot, and the
 * requester completes once both the staged reply and the abandoned burst have
 * landed. No data RX ring is ever restarted one-sided, which starves the peer's
 * TX of E2E credits. Without a timeout the READ reads the live source MR, so,
 * unlike the staged path, it gives no snapshot guarantee across retransmits.
 *
 * zc_read=0 is the kill-switch: every READ takes the staged path. See
 * kernel/verbs/README.md. */
bool sn_zc_read = true;
module_param_named(zc_read, sn_zc_read, bool, 0444);
MODULE_PARM_DESC(zc_read,
	"Let eligible RDMA READs take the zero-copy data ring (default on; 0 is the kill-switch that forces the staged READ path)");
/* End-to-end flow control on the control ring pair. The data rings always keep
 * it: the zero-copy recovery design relies on E2E being lossless. The control
 * ring can be run without it, as a diagnostic: this platform's NHI withholds the
 * last frame of a burst for tens of milliseconds (docs/ZEROCOPY_VERBS.md, round
 * twelve), and more than one active E2E ring pair was the suspect. A two-boot
 * A/B per arm found no difference (round seventeen), so leave it on.
 * Read-only: the rings are allocated once, at bring-up. */
/* Control RX ring polling mode (round nineteen), default on. A spinning poller
 * reaps control frames straight from the descriptors instead of waiting for
 * interrupt -> ring_work -> sn_ring_callback: the 256 B round trip falls from
 * ~17 to ~13 us. Without the keepalive it cost 15-35% of bulk throughput and
 * multiplied zero-copy READ stalls -- fewer interrupts left the NHI idle more
 * often -- so the two belong together. 0 restores the callback mode.
 * Read-only: a ring's mode is fixed when it is allocated. */
bool sn_ctl_rx_poll = true;
module_param_named(ctl_rx_poll, sn_ctl_rx_poll, bool, 0444);
MODULE_PARM_DESC(ctl_rx_poll,
	"Poll the control RX ring instead of a callback per frame (default on; keep keepalive_us on with it)");

bool sn_ctl_e2e = true;
module_param_named(ctl_e2e, sn_ctl_e2e, bool, 0444);
MODULE_PARM_DESC(ctl_e2e,
	"End-to-end flow control on the control rings (default on; 0 is a diagnostic that runs them without it)");

/* Fault injection for diagnosing zero-copy READ recovery: every Nth zero-copy
 * READ this host requests has its retransmit window expired the moment its reply
 * is within 32 frames of landing, so the requester falls back to a staged
 * SN_READ while the tail of the responder's burst is still live -- the
 * precondition of every recovery failure seen on hardware. Writable at runtime so
 * a capture needs no reload; 0 (the default) never faults. */
unsigned int sn_zc_read_fault;
module_param_named(zc_read_fault, sn_zc_read_fault, uint, 0644);
/* Fault injection for zero-copy SEND/WRITE recovery: every Nth zero-copy SEND
 * or WRITE this host sends has its first ZC_READY lost (odd selections) or
 * delivered late, right after the descriptor retransmit (even selections). Either
 * way the receiver meets a duplicate descriptor for a receive in progress: with
 * nothing landed yet, or with the burst landing. Writable at runtime; 0 (the
 * default) never faults. */
unsigned int sn_zc_send_fault;
module_param_named(zc_send_fault, sn_zc_send_fault, uint, 0644);
MODULE_PARM_DESC(zc_send_fault,
	"Diagnostic: lose or delay the ZC_READY of every Nth zero-copy SEND/WRITE (default 0 = off)");
/* SENDs and WRITEs larger than this go zero-copy, when eligible (frame
 * aligned, data plane up); READs keep SN_ZC_THRESHOLD. Values above SN_MESSAGE
 * act as SN_MESSAGE: larger messages can only go zero-copy. Writable at
 * runtime; each operation latches its path when it starts. Default
 * SN_ZC_SEND_THRESHOLD (1 MiB); 65536 restores the pre-round-twenty policy. */
unsigned int sn_zc_threshold = SN_ZC_SEND_THRESHOLD;
module_param_named(zc_threshold, sn_zc_threshold, uint, 0644);
MODULE_PARM_DESC(zc_threshold,
	"Send SENDs/WRITEs larger than this many bytes zero-copy when eligible (default 1048576; above 2 MiB means 2 MiB)");
/* Striping across both ring pairs (round twenty-one): a zero-copy SEND or
 * WRITE sends this percentage of its bytes, from the end, as framed SN_STRIPE
 * frames on the control ring while the rest bursts on the data ring. Each ring
 * tops out near 10 Gbit/s per direction; 50 balanced them, at 2.4-2.5 GB/s
 * each way exchanging in both directions and ~1.9 GB/s one way, against
 * 1.2-1.35 and 1.1 unstriped. 0 disables it; writable at runtime, latched per
 * operation. stripe_inflight bounds the stripe frames queued on the control TX
 * ring, so ACKs and READYs never wait behind more than that. */
unsigned int sn_stripe_percent = 50;
module_param_named(stripe_percent, sn_stripe_percent, uint, 0644);
MODULE_PARM_DESC(stripe_percent,
	"Share (percent) of a zero-copy SEND/WRITE framed on the control ring alongside the data-ring burst (default 50; 0 off)");
unsigned int sn_stripe_inflight = 16;
module_param_named(stripe_inflight, sn_stripe_inflight, uint, 0644);
MODULE_PARM_DESC(stripe_inflight,
	"Most stripe frames queued on the control TX ring at once (default 16)");
/* Fault injection for protocol loss recovery: every Nth ACK or READ_ACK this host
 * sends is dropped as if lost on the wire, exercising the sender's ACK probe and
 * the receiver's retained-replay re-ACK at volume. Writable at runtime; 0 (the
 * default) never drops. */
unsigned int sn_ack_drop;
module_param_named(ack_drop, sn_ack_drop, uint, 0644);
MODULE_PARM_DESC(ack_drop,
	"Diagnostic: drop every Nth ACK/READ_ACK this host sends (default 0 = off)");
MODULE_PARM_DESC(zc_read_fault,
	"Diagnostic: force every Nth zero-copy READ to time out near its tail (default 0 = off)");

/* Rail groups (docs/RAIL_GROUP.md): both cables to one peer host form one
 * device, which survives losing either. Must match on both hosts: a grouped
 * host waits for its peer's instance token, which only a grouped peer
 * publishes. Read-only: devices are formed at probe. */
static bool rail_group;
module_param(rail_group, bool, 0444);
MODULE_PARM_DESC(rail_group,
	"Join the cables to one peer host into one device that survives losing either (default off; set on both hosts)");
/* Diagnostic: writing N marks link slot N-1 of the next grouped device to pass
 * as failed, as if its ring had (quarantined; the QP carries on over the
 * other). Consumed once; 0 (the default) never faults. */
static int sn_link_fault_slot;
module_param_named(link_fault, sn_link_fault_slot, int, 0644);
MODULE_PARM_DESC(link_fault,
	"Diagnostic: fail link slot N-1 of a grouped device once (default 0 = off)");

/* v4: this module instance, nonzero, drawn at load (docs/RAIL_GROUP.md). */
static u64 sn_token_hi, sn_token_lo;
/* Rail groups. Lock order: a group's lifecycle mutex, sn_groups_lock, then
 * d->lock. Nobody waits for the poller, a path release or the core while
 * holding sn_groups_lock or d->lock. The rendezvous work, on its own ordered
 * workqueue, is the only creator of groups and the only attacher of links. */
static DEFINE_MUTEX(sn_groups_lock);
static LIST_HEAD(sn_groups);		/* LIVE groups */
static LIST_HEAD(sn_pending);		/* probed links not in a group yet */
static DECLARE_WAIT_QUEUE_HEAD(sn_rendezvous_wait);
static struct workqueue_struct *sn_wq;
static void sn_rendezvous_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(sn_rendezvous, sn_rendezvous_fn);
static bool sn_unloading;
static unsigned int sn_group_serial;
static atomic_t sn_hop_rotor = ATOMIC_INIT(-1);
#define SN_RENDEZVOUS_RETRY_MS	50
#define SN_TOKEN_WARN_MS	5000
static const uuid_t sn_uuid = UUID_INIT(0x9dfdfb88, 0xeaa4, 0x4d26,
				      0x98, 0x92, 0x59, 0xf2, 0x08, 0x45, 0x51, 0x01);
static struct tb_property_dir *sn_directory;

/* Wake the resident poller. Safe from any context (ring callbacks run in the
 * NHI's ring work, uverbs calls run in process context) and a no-op once the
 * thread has been stopped, so it needs no teardown ordering of its own. */
void sn_schedule(struct sn_device *d)
{
	if (READ_ONCE(d->registered) && !READ_ONCE(d->dead)) {
		/* Diagnostic; may race across callers, so the count is a hint only. */
		d->sched_calls++;
		WRITE_ONCE(d->poll_kick, true);
		wake_up(&d->poll_wait);
	}
}
static void sn_gid_from_uuid(union ib_gid *gid, const uuid_t *uuid)
{
	memset(gid, 0, sizeof(*gid));
	gid->raw[0] = 0xfe; gid->raw[1] = 0x80;
	memcpy(gid->raw + 8, uuid->b + 8, 8);
}
/* Static rendezvous: one immediate per service incarnation, published once.
 * The dynamic session handshake is wire-carried (HELLO/BIND), so the property
 * channel only ever carries this single inline VALUE, the class of property
 * that round-trips reliably. */
int sn_publish(struct sn_link *l)
{
	struct tb_service *svc = l->service;
	struct tb_property_dir *dir, *old;
	int ret;

	dir = tb_property_create_dir(&sn_uuid);
	if (!dir) return -ENOMEM;
	ret = tb_property_add_immediate(dir, "rxhop", l->in_hop);
	if (ret) { tb_property_free_dir(dir); return ret; }
	if (l->in_hop2 >= 0) {
		ret = tb_property_add_immediate(dir, "rxhop2", l->in_hop2);
		if (ret) { tb_property_free_dir(dir); return ret; }
	}
	/* Grouped: this module instance's token, so the peer can tell which of
	 * its links reach the same host. */
	if (rail_group) {
		static const char *const keys[] = { "inst0", "inst1", "inst2", "inst3" };
		const u32 words[] = { upper_32_bits(sn_token_hi), lower_32_bits(sn_token_hi),
				      upper_32_bits(sn_token_lo), lower_32_bits(sn_token_lo) };
		unsigned int i;

		for (i = 0; i < ARRAY_SIZE(keys) && !ret; i++)
			ret = tb_property_add_immediate(dir, keys[i], words[i]);
		if (ret) { tb_property_free_dir(dir); return ret; }
	}
	mutex_lock(&svc->lock);
	old = svc->local_properties;
	svc->local_properties = dir;
	mutex_unlock(&svc->lock);
	tb_property_free_dir(old);
	return tb_service_try_native_properties_changed(svc);
}
static int sn_remote_rxhop(struct sn_link *l, const char *key, u64 *hop)
{
	struct tb_service *svc = l->service;
	struct tb_property *p;
	int ret = -EAGAIN;

	mutex_lock(&svc->lock);
	if (svc->remote_properties && uuid_equal(svc->remote_properties->uuid, &sn_uuid)) {
		p = tb_property_find(svc->remote_properties, key, TB_PROPERTY_TYPE_VALUE);
		if (p) { *hop = p->value.immediate; ret = 0; }
	}
	mutex_unlock(&svc->lock);
	return ret;
}
/* The peer instance's token, all four words read under one svc->lock hold:
 * the core replaces remote_properties wholesale under it. */
static int sn_remote_token(struct sn_link *l, u64 *hi, u64 *lo)
{
	static const char *const keys[] = { "inst0", "inst1", "inst2", "inst3" };
	struct tb_service *svc = l->service;
	u32 words[4];
	unsigned int i;
	int ret = -EAGAIN;

	mutex_lock(&svc->lock);
	if (svc->remote_properties && uuid_equal(svc->remote_properties->uuid, &sn_uuid)) {
		for (i = 0; i < ARRAY_SIZE(keys); i++) {
			struct tb_property *p = tb_property_find(svc->remote_properties,
								 keys[i], TB_PROPERTY_TYPE_VALUE);

			if (!p)
				break;
			words[i] = p->value.immediate;
		}
		if (i == ARRAY_SIZE(keys))
			ret = 0;
	}
	mutex_unlock(&svc->lock);
	if (ret)
		return ret;
	*hi = (u64)words[0] << 32 | words[1];
	*lo = (u64)words[2] << 32 | words[3];
	return 0;
}
static int sn_refresh(struct sn_link *l)
{
	struct tb_xdomain *xd = tb_service_parent(l->service);
	u64 hop;
	int ret;

	if (l->out_hop < 0) {
		ret = sn_remote_rxhop(l, "rxhop", &hop);
		if (ret) return ret;
		if (hop < 8 || hop > xd->remote_max_hopid) return -EPROTO;
		ret = tb_xdomain_alloc_out_hopid(xd, hop);
		if (ret < 0) return ret;
		if (ret != hop) { tb_xdomain_release_out_hopid(xd, ret); return -EBUSY; }
		l->out_hop = ret;
	}
	if (l->out_hop2 < 0 && l->in_hop2 >= 0) {
		ret = sn_remote_rxhop(l, "rxhop2", &hop);
		if (!ret && hop >= 8 && hop <= xd->remote_max_hopid) {
			ret = tb_xdomain_alloc_out_hopid(xd, hop);
			if (ret >= 0) {
				if (ret != hop) { tb_xdomain_release_out_hopid(xd, ret); return -EBUSY; }
				l->out_hop2 = ret;
			}
		}
	}
	/* A quarantined link is never restarted in place (v4); it rejoins only
	 * when its service is re-probed. */
	if (!l->rings_started && l->carrier && l->lstate != SN_LS_QUARANTINED)
		return sn_rings_start(l);
	/* Retry a pending data-tuple enable after an earlier busy core. */
	if (l->rings_started && !l->zdata && !l->zc_unavail && l->data_tx_ring) {
		ret = sn_data_rings_start(l);
		if (ret == -ENOMEM)
			l->zc_unavail = true;
		else if (ret && ret != -EAGAIN && ret != -ENODEV)
			return ret;
	}
	return 0;
}
/* One link's maintenance: carrier, ring (re)start, rendezvous publish. Alone,
 * a link failure is the device's, as before rail groups; grouped, it marks
 * the link for quarantine and the device lives on its other link. */
static void sn_link_maintain(struct sn_device *d, struct sn_link *l)
{
	struct tb_xdomain *xd = tb_service_parent(l->service);
	bool stopping;
	int ret = 0;

	/* TB-IP is optional: without it the wire handshake alone proves link and
	 * peer liveness (the XDomain's existence means the link enumerated). */
	l->carrier = l->netdev ? netif_running(l->netdev) && netif_carrier_ok(l->netdev) : true;
	sn_device_ready_update(d);
	/* Latch even a down/up event entirely between worker passes. Do not
	 * overwrite the loss with current carrier and reuse the old DMA paths. */
	if (l->reset_rings) {
		ret = sn_rings_stop(l);
		if (!ret) l->reset_rings = false;
	}
	if (!ret) ret = sn_refresh(l);
	stopping = smp_load_acquire(&xd->native_dma_stopping);
	if (d->grouped) {
		if (((ret && ret != -EAGAIN) || stopping || READ_ONCE(xd->is_unplugged)) &&
		    l->lstate != SN_LS_QUARANTINED)
			l->faulted = true;
	} else {
		if (ret) {
			d->ready.peer_ready = 0;
			if (d->qp && d->qp->bound) sn_qp_error(d->qp, IB_WC_GENERAL_ERR);
		}
		if ((ret != -EAGAIN && ret) || l->net_gone || stopping) {
			d->dead = true;
			if (d->qp) sn_qp_error(d->qp, IB_WC_GENERAL_ERR);
		}
	}
	/* Static rendezvous is a one-shot immediate; retry until the core takes it. */
	if (!l->static_published) {
		ret = sn_publish(l);
		if (!ret) l->static_published = true;
		else if (ret != -EAGAIN)
			pr_notice_ratelimited("strix_nhi: static rendezvous publish failed: %d\n", ret);
	}
}
/* One maintenance + drain pass. Returns true while the link is still busy, so
 * the poller re-passes immediately instead of sleeping. */
static bool sn_pass(struct sn_device *d)
{
	bool active, was_active, progress;
	unsigned long long rx0, tx0;
	unsigned int i;
	int budget;

	mutex_lock(&d->lock);
	if (d->dead) { mutex_unlock(&d->lock); return false; }
	{
		/* Stall diagnosis: how long a pass can be late while work waits. */
		u64 now = ktime_get_ns();

		if (d->pass_busy && now - d->last_pass_ns > d->max_pass_gap_ns)
			d->max_pass_gap_ns = now - d->last_pass_ns;
		d->last_pass_ns = now;
	}
	was_active = sn_ready(&d->ready);
	if (d->grouped && READ_ONCE(sn_link_fault_slot)) {
		int slot = xchg(&sn_link_fault_slot, 0);

		if (slot >= 1 && slot <= SN_MAX_LINKS && d->links[slot - 1]) {
			d->links[slot - 1]->faulted = true;
			ibdev_info(&d->ib, "link_fault: link %d marked failed\n", slot - 1);
		}
	}
	for (i = 0; i < SN_MAX_LINKS; i++)
		if (d->links[i])
			sn_link_maintain(d, d->links[i]);
	active = !d->dead && sn_ready(&d->ready);
	for (i = 0; i < SN_MAX_LINKS; i++) {
		struct sn_link *l = d->links[i];

		if (l && (!l->carrier || d->dead) && l->tx_ring)
			sn_rings_stop(l);
	}
	/* Drain-until-idle with a bounded budget, then release the lock so uverbs
	 * (poll_cq etc.) gets in during sustained bursts. Bursts reschedule at
	 * zero delay; idle work falls through to the bounded spin below. */
	budget = SN_PASS_BUDGET;
	do {
		rx0 = d->rx_frames; tx0 = d->tx_frames;
		sn_ring_receive(d);
		sn_data_receive(d);
		sn_engine_progress(d);
		progress = d->rx_frames != rx0 || d->tx_frames != tx0;
	} while (progress && --budget);
	d->pass_busy = d->qp && (d->qp->sq_count || d->qp->zc_expect ||
				 d->qp->response_active);
	/* Work in flight is activity: a burst stranded on a cold path keeps
	 * getting keepalives for as long as it waits, window or not. */
	if (d->pass_busy)
		WRITE_ONCE(d->last_activity_ns, ktime_get_ns());
	mutex_unlock(&d->lock);
	if (was_active != active && d->registered) {
		struct ib_event event = {.device = &d->ib,
			.event = active ? IB_EVENT_PORT_ACTIVE : IB_EVENT_PORT_ERR};
		event.element.port_num = 1; ib_dispatch_event(&event);
	}
	if (READ_ONCE(d->dead)) return false;
	return progress;
}
/* Lock-free hints for the poller, which alone runs them and is parked while a
 * link is unpublished: control frames queued on any link, and the most recent
 * control transmit on any. */
static bool sn_control_pending(struct sn_device *d)
{
	unsigned int i;

	for (i = 0; i < SN_MAX_LINKS; i++) {
		struct sn_link *l = READ_ONCE(d->links[i]);

		if (l && READ_ONCE(l->control_count))
			return true;
	}
	return false;
}
static u64 sn_last_tx_ns(struct sn_device *d)
{
	unsigned int i;
	u64 last = 0;

	for (i = 0; i < SN_MAX_LINKS; i++) {
		struct sn_link *l = READ_ONCE(d->links[i]);

		if (l)
			last = max(last, READ_ONCE(l->last_tx_ns));
	}
	return last;
}
/* Resident poller (NAPI-shaped, but in process context so the pass may keep
 * taking d->lock for the CQ and control-ring work).
 *
 * Receive latency was bounded by workqueue dispatch: the NHI interrupt queued
 * ring_work, whose frame callback queued this driver's work item, so every
 * frame paid two scheduling hops. Measured against a 36 us hardware floor
 * that produced a 0.8-6.4 ms ping-pong tail, and under sustained bursts the
 * ms-scale drain gaps filled the 64-slot data ring and stalled the pipeline.
 *
 * A thread that never leaves the CPU while the link is busy removes both hops.
 * It spins on the lockless pending check while cold (cheap: no mutex), and
 * otherwise sleeps up to 1 ms -- the same maintenance tick the old backstop
 * gave -- waking immediately when a ring callback or a uverbs call kicks it. */
static int sn_thread(void *arg)
{
	struct sn_device *d = arg;
	unsigned int idle = 0;
	bool maintenance = true;

	while (!kthread_should_stop()) {
		bool kick, pending;

		/* A grouped link is unpublished only while the poller is parked
		 * here, outside d->lock and every lock-free link read. */
		if (kthread_should_park()) {
			kthread_parkme();
			continue;
		}
		kick = READ_ONCE(d->poll_kick);
		pending = kick || sn_ring_pending(d) || sn_control_pending(d);

		if (pending || maintenance) {
			/* Consume the latch only when this pass acts on it. Clearing it
			 * just before sleeping instead discards a kick that raced with
			 * the cold spin -- wake_up was a no-op because we were not yet
			 * queued -- and the frame then waits for the 1 ms tick. A kick
			 * arriving during the pass simply re-arms the next one. */
			if (kick)
				WRITE_ONCE(d->poll_kick, false);
			maintenance = false;
			idle = 0;
			d->poll_passes++;
			if (sn_pass(d)) {
				/* Still busy: yield the CPU to uverbs between passes
				 * (d->lock is not held here) and go again. */
				cond_resched();
				continue;
			}
			/* No progress: fall through to the bounded cold path so a
			 * pending hint the pass cannot act on does not pin the CPU. */
		}
		/* keepalive_us: the engine checks the QP is bound before sending. */
		{
			unsigned int ka = READ_ONCE(keepalive_us);

			u64 now = ktime_get_ns();

			if (ka && sn_ready(&d->ready) && !READ_ONCE(d->keepalive_due) &&
			    now - sn_last_tx_ns(d) >= (u64)ka * 1000 &&
			    now - READ_ONCE(d->last_activity_ns) <
				    (u64)READ_ONCE(keepalive_window_us) * 1000) {
				WRITE_ONCE(d->keepalive_due, true);
				WRITE_ONCE(d->poll_kick, true);
				continue;
			}
		}
		/* Cold: hold the CPU briefly so an imminent frame (a ping-pong
		 * reply lands tens of microseconds away) is caught without a
		 * sleep/wake round trip, then sleep on the 1 ms maintenance tick. */
		if (++idle < READ_ONCE(idle_spin_us)) {
			cpu_relax();
			/* Yield regularly. Without this the spin monopolises the CPU and
			 * starves the NHI's ring work that sets the slot-done flags this
			 * loop is waiting for, so spinning longer made latency far worse
			 * (measured: 1.3 ms at a 128 us window vs 17.6 ms at 20 ms). */
			if (!(idle & 31))
				cond_resched();
			udelay(1);
			continue;
		}
		/* Polling mode: unmask the RX interrupt so the next frame wakes
		 * us, then look once more -- a frame that completed before the
		 * unmask is already in the ring and may raise nothing. */
		sn_ring_poll_rearm(d);
		if (sn_ring_pending(d)) {
			idle = 0;
			continue;
		}
		d->poll_sleeps++;
		/* TASK_IDLE: an idle poller is not uninterruptible work, so it must
		 * not show as D state or add 1 to the load average for as long as the
		 * device exists (it did with wait_event_timeout). */
		wait_event_idle_timeout(d->poll_wait,
			READ_ONCE(d->poll_kick) || sn_ring_pending(d) ||
			sn_control_pending(d) || kthread_should_park() ||
			READ_ONCE(d->dead) || kthread_should_stop(),
			msecs_to_jiffies(1));
		/* Attribute the wake: the latch is only set by sn_schedule, so a
		 * set latch means a kick reached us rather than the 1 ms tick. */
		if (READ_ONCE(d->poll_kick))
			d->poll_wake_kick++;
		else
			d->poll_wake_tick++;
		idle = 0;
		maintenance = true;
	}
	return 0;
}
static struct net_device *sn_find_netdev(struct tb_service *svc)
{
	struct net_device *netdev, *found = NULL;
	struct tb_xdomain *xd = tb_service_parent(svc);

	rtnl_lock();
	for_each_netdev(&init_net, netdev) {
		struct device *parent = netdev->dev.parent;
		struct tb_service *network;

		if (!parent) continue;
		network = tb_to_service(parent);
		if (!network || strcmp(network->key, "network") || network->prtcid != 1 ||
		    tb_service_parent(network) != xd || !parent->driver ||
		    strcmp(parent->driver->name, "thunderbolt-net") || netdev->type != ARPHRD_ETHER)
			continue;
		if (found) { dev_put(found); found = NULL; break; }
		dev_hold(netdev); found = netdev;
	}
	rtnl_unlock();
	return found;
}
static int sn_net_event(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct sn_link *l = container_of(nb, struct sn_link, net_notifier);
	struct sn_device *d = l->device;
	struct net_device *netdev = netdev_notifier_info_to_dev(ptr);

	/* l->netdev is set before this notifier is registered, then changes only
	 * here (rtnl-serialized, written under d->lock for the worker). */
	if (!netdev || netdev != l->netdev) return NOTIFY_DONE;
	/* thunderbolt-net unregistration waits in netdev_wait_allrefs for every
	 * reference, and the RDMA core never drops a port netdev on its own for
	 * NETDEV_UNREGISTER. Release both now; the device stays dead until the
	 * service is reprobed and never re-associates another netdev. */
	if (event == NETDEV_UNREGISTER) ib_device_set_netdev(&d->ib, NULL, 1);
	mutex_lock(&d->lock);
	if (event == NETDEV_UNREGISTER || event == NETDEV_DOWN || !netif_carrier_ok(netdev)) {
		if (l->carrier) {
			do { d->ready.local_epoch = get_random_u64(); } while (!d->ready.local_epoch);
			d->ready.local_echo = d->ready.peer_echo = 0;
			d->ready.peer_ready = 0;
			d->next_hello = 0;
		}
		l->carrier = false;
		sn_device_ready_update(d);
		l->reset_rings = true;
		if (event == NETDEV_UNREGISTER) { l->net_gone = true; l->netdev = NULL; }
		sn_control_clear(d);
		if (d->qp) sn_qp_error(d->qp, IB_WC_GENERAL_ERR);
	}
	mutex_unlock(&d->lock);
	if (event == NETDEV_UNREGISTER) dev_put(netdev);
	sn_schedule(d);
	return NOTIFY_DONE;
}
/* Allocate a device and set what both modes share. */
static struct sn_device *sn_device_alloc(void)
{
	struct sn_device *d = ib_alloc_device(sn_device, ib);

	if (!d)
		return NULL;
	d->token_hi = sn_token_hi; d->token_lo = sn_token_lo;
	d->caps = SN_CAPS_V1;
	mutex_init(&d->lock); mutex_init(&d->lifecycle);
	init_waitqueue_head(&d->poll_wait);
	INIT_LIST_HEAD(&d->mrs); INIT_LIST_HEAD(&d->group_entry);
	kref_init(&d->kref);
	do { d->ready.local_epoch = get_random_u64(); } while (!d->ready.local_epoch);
	d->ib.node_type = RDMA_NODE_IB_CA;
	d->ib.phys_port_cnt = 1; d->ib.num_comp_vectors = 1;
	strscpy(d->ib.node_desc, "Strix native NHI software verbs (experimental)", sizeof(d->ib.node_desc));
	/* Keep the core's default write commands (PD, MR, QP, query, ...). */
	d->ib.uverbs_cmd_mask |= BIT_ULL(IB_USER_VERBS_CMD_POST_SEND) |
		BIT_ULL(IB_USER_VERBS_CMD_POST_RECV) | BIT_ULL(IB_USER_VERBS_CMD_POLL_CQ) |
		BIT_ULL(IB_USER_VERBS_CMD_REQ_NOTIFY_CQ);
	ib_set_device_ops(&d->ib, &sn_verbs_ops);
	return d;
}
/* A link for a newly bound service: its incarnation nonce and HopIDs. */
static struct sn_link *sn_link_alloc(struct tb_service *svc)
{
	struct tb_xdomain *xd = tb_service_parent(svc);
	struct sn_link *l = kzalloc(sizeof(*l), GFP_KERNEL);
	int ret;

	if (!l)
		return ERR_PTR(-ENOMEM);
	/* This link incarnation: lives as long as the service stays bound. */
	do { l->nonce = get_random_u64(); } while (!l->nonce);
	l->service = svc;
	l->in_hop = l->out_hop = -1;
	l->in_hop2 = l->out_hop2 = -1;
	spin_lock_init(&l->ring_lock);
	INIT_LIST_HEAD(&l->pending_entry);
	/* Leave the low HopIDs to thunderbolt-net's login (it requires 8 and may
	 * take more). TB-IP re-login fails while we hold its HopID, and our rings
	 * gate on its carrier. */
	/* Grouped: successive links rotate their input HopIDs (10, 12, 14), so a
	 * re-plugged cable does not reuse the ones its predecessor just left
	 * (see sn_fresh_hop in ring.c). */
	ret = tb_xdomain_alloc_in_hopid(xd, rail_group ?
		10 + 2 * (atomic_inc_return(&sn_hop_rotor) % 3) : 10);
	if (ret < 0) {
		kfree(l);
		return ERR_PTR(ret);
	}
	l->in_hop = ret;
	/* A second HopID for the zero-copy data plane; absence is not fatal
	 * (staged-only when thunderbolt-net holds the low HopIDs). */
	ret = tb_xdomain_alloc_in_hopid(xd, l->in_hop + 1);
	if (ret >= 0)
		l->in_hop2 = ret;
	return l;
}
static void sn_link_put_hops(struct sn_link *l)
{
	struct tb_xdomain *xd = tb_service_parent(l->service);

	if (l->out_hop >= 0) tb_xdomain_release_out_hopid(xd, l->out_hop);
	if (l->out_hop2 >= 0) tb_xdomain_release_out_hopid(xd, l->out_hop2);
	tb_xdomain_release_in_hopid(xd, l->in_hop);
	if (l->in_hop2 >= 0) tb_xdomain_release_in_hopid(xd, l->in_hop2);
}
/* The last of a link whose paths are released (sn_rings_stop): withdraw its
 * properties, release its HopIDs and rings, free it. */
static void sn_link_free(struct sn_link *l)
{
	struct tb_service *svc = l->service;
	struct tb_property_dir *old;

	/* Ring callbacks, the notifier and uverbs commands that raced with the
	 * stop may still call sn_schedule; that only wakes an empty waitqueue
	 * now, so the poller cannot outlive d. */
	mutex_lock(&svc->lock);
	old = svc->local_properties; svc->local_properties = NULL;
	mutex_unlock(&svc->lock);
	tb_property_free_dir(old);
	while (tb_service_try_native_properties_changed(svc) == -EAGAIN)
		msleep(1);
	sn_link_put_hops(l);
	if (l->data_tx_ring) tb_ring_free(l->data_tx_ring);
	if (l->data_rx_ring) tb_ring_free(l->data_rx_ring);
	dev_put(l->netdev); /* NULL after NETDEV_UNREGISTER released it */
	kfree(l);
}
/* One cable, one device, as before rail groups: the service is the parent. */
static int sn_probe_single(struct tb_service *svc, struct sn_link *l)
{
	struct tb_xdomain *xd = tb_service_parent(svc);
	struct sn_device *d = sn_device_alloc();
	int ret;

	if (!d)
		return -ENOMEM;
	l->device = d; d->links[0] = l;
	sn_gid_from_uuid(&d->gid, xd->local_uuid);
	sn_gid_from_uuid(&d->peer_gid, xd->remote_uuid);
	memcpy(&d->ib.node_guid, d->gid.raw + 8, 8);
	d->ib.dev.parent = &svc->dev;
	if (l->netdev) {
		ret = ib_device_set_netdev(&d->ib, l->netdev, 1);
		if (ret) goto free;
		/* After set_netdev: an unregistration that already raced past the
		 * lookup is rebroadcast by netdev_wait_allrefs_any while references
		 * remain. */
		l->net_notifier.notifier_call = sn_net_event;
		ret = register_netdevice_notifier(&l->net_notifier);
		if (ret) goto free;
	}
	ret = ib_register_device(&d->ib, "strix_nhi%d", NULL);
	if (ret) goto notifier;
	d->registered = true;
	/* The service's driver data is its link; the link names its device. */
	tb_service_set_drvdata(svc, l);
	/* Start the poller last: it drives the handshake, so everything it
	 * touches (service, device, readiness state) must already be live. */
	d->thread = kthread_run(sn_thread, d, "strix_nhi/%s", dev_name(&svc->dev));
	if (IS_ERR(d->thread)) {
		ret = PTR_ERR(d->thread);
		d->thread = NULL;
		d->registered = false;
		ib_unregister_device(&d->ib);
		goto notifier;
	}
	return 0;
notifier:
	if (l->netdev) unregister_netdevice_notifier(&l->net_notifier);
free:
	ib_dealloc_device(&d->ib);
	return ret;
}
static void sn_remove_single(struct tb_service *svc, struct sn_link *l)
{
	struct sn_device *d = l->device;
	int ret;

	mutex_lock(&d->lock);
	d->dead = true; d->ready.peer_ready = 0;
	if (d->qp) sn_qp_error(d->qp, IB_WC_GENERAL_ERR);
	mutex_unlock(&d->lock);
	if (l->netdev) unregister_netdevice_notifier(&l->net_notifier);
	/* Stop the poller before tearing down the rings it drains. kthread_stop
	 * must NOT run under d->lock: the thread takes it for its final pass,
	 * observes d->dead (set above, lock released) and exits on its own. */
	if (d->thread) {
		wake_up(&d->poll_wait);
		kthread_stop(d->thread);
		d->thread = NULL;
	}
	/* No object lock or workqueue is held while waiting for local core
	 * ownership. Core-removal callbacks observe its release-published
	 * cleanup marker immediately. Ordinary unbind retries in this thread,
	 * never on a workqueue that core teardown might be draining. */
	while ((ret = sn_rings_stop(l))) {
		/* Only EAGAIN is possible after software-CM admission. Never
		 * turn an unexpected core error into unsafe ownership release. */
		WARN_ON_ONCE(ret != -EAGAIN);
		msleep(1);
	}
	ib_unregister_device(&d->ib);
	sn_link_free(l);
	ib_dealloc_device(&d->ib);
}

/* ---- Rail groups (docs/RAIL_GROUP.md) ---- */

static void sn_gid_from_token(union ib_gid *gid, u64 lo)
{
	__be64 v = cpu_to_be64(lo);

	memset(gid, 0, sizeof(*gid));
	gid->raw[0] = 0xfe; gid->raw[1] = 0x80;
	memcpy(gid->raw + 8, &v, 8);
}
static void sn_group_release(struct kref *kref)
{
	ib_dealloc_device(&container_of(kref, struct sn_device, kref)->ib);
}
/* Park the poller around unpublishing a link; refcounted, so concurrent
 * detaches nest. Under the lifecycle mutex, never d->lock: the poller parks
 * at its loop top, outside d->lock. */
static void sn_poller_park(struct sn_device *d)
{
	lockdep_assert_held(&d->lifecycle);
	/* Cannot fail today: the poller exits only on kthread_stop, which runs
	 * under the lifecycle mutex too. A failure would unpublish a link the
	 * poller still reads. */
	if (!d->parked++ && d->thread)
		WARN_ON_ONCE(kthread_park(d->thread));
}
static void sn_poller_unpark(struct sn_device *d)
{
	lockdep_assert_held(&d->lifecycle);
	if (!--d->parked && d->thread)
		kthread_unpark(d->thread);
}
/* A device for the peer instance with this token, registered under a faux
 * parent, poller running, in the LIVE list; no link yet. Returns it with a
 * reference for the caller; its initial one is the group's own. */
static struct sn_device *sn_group_create(u64 hi, u64 lo)
{
	struct sn_device *d = sn_device_alloc();
	char name[48];
	int ret;

	if (!d)
		return ERR_PTR(-ENOMEM);
	d->grouped = true;
	/* Fixed for the group's life: a link whose LINK_HELLO names another
	 * peer instance is quarantined. */
	d->peer_token_hi = hi; d->peer_token_lo = lo;
	/* Today's GIDs collide on this pair; the instance tokens do not. */
	sn_gid_from_token(&d->gid, sn_token_lo);
	sn_gid_from_token(&d->peer_gid, lo);
	memcpy(&d->ib.node_guid, d->gid.raw + 8, 8);
	mutex_lock(&sn_groups_lock);
	d->serial = ++sn_group_serial;
	mutex_unlock(&sn_groups_lock);
	/* Unique even while a dying group of the same peer still exists. */
	snprintf(name, sizeof(name), "strix_nhi-%016llx-%u", hi, d->serial);
	d->faux = faux_device_create(name, NULL, NULL);
	if (!d->faux) {
		ret = -ENOMEM;
		goto free;
	}
	d->ib.dev.parent = &d->faux->dev;
	ret = ib_register_device(&d->ib, "strix_nhi%d", NULL);
	if (ret)
		goto faux;
	d->registered = true;
	d->thread = kthread_run(sn_thread, d, "strix_nhi/g%u", d->serial);
	if (IS_ERR(d->thread)) {
		ret = PTR_ERR(d->thread);
		d->thread = NULL;
		goto unregister;
	}
	mutex_lock(&sn_groups_lock);
	if (sn_unloading) {
		mutex_unlock(&sn_groups_lock);
		ret = -ENODEV;
		kthread_stop(d->thread);
		d->thread = NULL;
		goto unregister;
	}
	list_add_tail(&d->group_entry, &sn_groups);
	kref_get(&d->kref);
	mutex_unlock(&sn_groups_lock);
	return d;
unregister:
	d->registered = false;
	ib_unregister_device(&d->ib);
	d->ib.dev.parent = NULL;
faux:
	faux_device_destroy(d->faux);
free:
	ib_dealloc_device(&d->ib);
	return ERR_PTR(ret);
}
/* A group with no link left, or that never got one: out of the LIVE list
 * (already, when its last detacher marked it DYING), poller stopped,
 * unregistered, its own reference dropped. Waits, so holds no lock. */
static void sn_group_kill(struct sn_device *d)
{
	mutex_lock(&sn_groups_lock);
	d->dying = true;
	list_del_init(&d->group_entry);
	mutex_unlock(&sn_groups_lock);
	mutex_lock(&d->lock);
	d->dead = true; d->ready.peer_ready = 0;
	if (d->qp) sn_qp_error(d->qp, IB_WC_GENERAL_ERR);
	mutex_unlock(&d->lock);
	/* The poller never takes the lifecycle mutex; nobody is parked while
	 * we hold it. */
	mutex_lock(&d->lifecycle);
	if (d->thread) {
		wake_up(&d->poll_wait);
		kthread_stop(d->thread);
		d->thread = NULL;
	}
	mutex_unlock(&d->lifecycle);
	ib_unregister_device(&d->ib);
	/* device_del() in the unregister dropped the ib_device's hold on its
	 * parent, so the faux device goes now; nothing may print through the
	 * ib_device (ibdev_*) after this. */
	d->ib.dev.parent = NULL;
	faux_device_destroy(d->faux);
	kref_put(&d->kref, sn_group_release);
}
/* Publish a pending link in its group. The poller reads links[] without
 * d->lock, so the link is complete before the release store makes it
 * visible; nothing of it runs until the poller starts its rings. */
static int sn_group_attach(struct sn_device *d, struct sn_link *l)
{
	unsigned int i, slot = SN_MAX_LINKS;
	int ret = 0;

	mutex_lock(&d->lifecycle);
	mutex_lock(&sn_groups_lock);
	mutex_lock(&d->lock);
	for (i = 0; i < SN_MAX_LINKS && slot == SN_MAX_LINKS; i++)
		if (!d->links[i])
			slot = i;
	if (l->removing || d->dying || d->shut_down || d->dead || sn_unloading) {
		ret = -ENODEV;
	} else if (slot == SN_MAX_LINKS) {
		ret = -ENOSPC;
	} else {
		l->device = d;
		smp_store_release(&d->links[slot], l);
		list_del_init(&l->pending_entry);
		l->attached = true;
		d->attached++;
		d->link_attaches++;
	}
	mutex_unlock(&d->lock);
	mutex_unlock(&sn_groups_lock);
	mutex_unlock(&d->lifecycle);
	if (ret)
		return ret;
	dev_info(&l->service->dev, "strix_nhi: link %u of %s\n", slot, dev_name(&d->ib.dev));
	sn_schedule(d);
	return 0;
}
/* One pending link: publish our properties, read the peer's token, find or
 * create its group, attach. True when it should be looked at again. */
static bool sn_rendezvous_one(struct sn_link *l)
{
	struct sn_device *d, *x;
	bool created = false;
	u64 hi, lo;
	int ret;

	if (!l->pending_since)
		l->pending_since = jiffies ?: 1;
	if (!l->static_published) {
		ret = sn_publish(l);
		if (!ret)
			l->static_published = true;
		else if (ret != -EAGAIN)
			dev_warn_ratelimited(&l->service->dev,
				"strix_nhi: publishing properties failed: %d\n", ret);
	}
	if (sn_remote_token(l, &hi, &lo)) {
		if (!l->token_warned &&
		    time_after(jiffies, l->pending_since + msecs_to_jiffies(SN_TOKEN_WARN_MS))) {
			l->token_warned = true;
			dev_warn(&l->service->dev,
				 "strix_nhi: the peer publishes no instance token; is rail_group set on both hosts?\n");
		}
		return true;
	}
	if ((!hi && !lo) || (hi == sn_token_hi && lo == sn_token_lo)) {
		if (!l->token_warned)
			dev_warn(&l->service->dev, "strix_nhi: invalid peer instance token; link not used\n");
		l->token_warned = true;
		return false;
	}
	d = NULL;
	mutex_lock(&sn_groups_lock);
	list_for_each_entry(x, &sn_groups, group_entry) {
		if (!x->dying && x->peer_token_hi == hi && x->peer_token_lo == lo) {
			d = x;
			kref_get(&d->kref);
			break;
		}
	}
	mutex_unlock(&sn_groups_lock);
	if (!d) {
		d = sn_group_create(hi, lo);
		if (IS_ERR(d)) {
			dev_warn_ratelimited(&l->service->dev,
				"strix_nhi: creating the device failed: %ld\n", PTR_ERR(d));
			return true;
		}
		created = true;
	}
	ret = sn_group_attach(d, l);
	/* A group created for a link that went away meanwhile. */
	if (ret && created)
		sn_group_kill(d);
	kref_put(&d->kref, sn_group_release);
	/* Attached, or removed meanwhile: done. A full or dying group may
	 * change; look again. */
	return ret && !READ_ONCE(l->removing);
}
#define SN_RENDEZVOUS_BATCH 8
static void sn_rendezvous_fn(struct work_struct *work)
{
	struct sn_link *batch[SN_RENDEZVOUS_BATCH];
	struct tb_service *svcs[SN_RENDEZVOUS_BATCH];
	unsigned int n = 0, i;
	bool again = false;
	struct sn_link *l;

	mutex_lock(&sn_groups_lock);
	list_for_each_entry(l, &sn_pending, pending_entry) {
		if (l->removing)
			continue;
		if (n == ARRAY_SIZE(batch)) {
			again = true;
			break;
		}
		/* Remove waits for this to clear before it frees the link. */
		l->rendezvous_busy = true;
		svcs[n] = l->service;
		get_device(&svcs[n]->dev);
		batch[n++] = l;
	}
	mutex_unlock(&sn_groups_lock);
	for (i = 0; i < n; i++)
		again |= sn_rendezvous_one(batch[i]);
	mutex_lock(&sn_groups_lock);
	for (i = 0; i < n; i++)
		batch[i]->rendezvous_busy = false;
	if (again && !sn_unloading)
		queue_delayed_work(sn_wq, &sn_rendezvous, msecs_to_jiffies(SN_RENDEZVOUS_RETRY_MS));
	mutex_unlock(&sn_groups_lock);
	wake_up_all(&sn_rendezvous_wait);
	for (i = 0; i < n; i++)
		put_device(&svcs[i]->dev);
}
/* Grouped probe: the link waits on the pending list for the rendezvous work,
 * which reads the peer's token and attaches it to that peer's device. */
static int sn_probe_grouped(struct tb_service *svc, struct sn_link *l)
{
	/* Retried by the rendezvous work if the core is busy. */
	if (!sn_publish(l))
		l->static_published = true;
	tb_service_set_drvdata(svc, l);
	mutex_lock(&sn_groups_lock);
	list_add_tail(&l->pending_entry, &sn_pending);
	if (!sn_unloading)
		mod_delayed_work(sn_wq, &sn_rendezvous, 0);
	mutex_unlock(&sn_groups_lock);
	return 0;
}
/* Grouped remove: a pending link is simply freed. An attached one is
 * quarantined and unpublished with the poller parked (its SN_LINK_DOWN stays
 * with the device), its paths released with the poller running again, and
 * the last link out takes the device with it. */
static void sn_remove_grouped(struct tb_service *svc, struct sn_link *l)
{
	struct sn_device *d = NULL;
	bool last = false;
	int ret;

	mutex_lock(&sn_groups_lock);
	l->removing = true;
	mutex_unlock(&sn_groups_lock);
	wait_event(sn_rendezvous_wait, !READ_ONCE(l->rendezvous_busy));
	mutex_lock(&sn_groups_lock);
	if (l->attached) {
		d = l->device;
		kref_get(&d->kref);
	} else {
		list_del_init(&l->pending_entry);
	}
	mutex_unlock(&sn_groups_lock);
	if (d) {
		mutex_lock(&d->lifecycle);
		sn_poller_park(d);
		mutex_lock(&d->lock);
		sn_link_detach(d, l);
		d->link_detaches++;
		mutex_unlock(&d->lock);
		sn_poller_unpark(d);
		mutex_unlock(&d->lifecycle);
		/* As sn_remove_single(), but the poller runs again: the lock is
		 * taken per attempt and never held across the wait. */
		for (;;) {
			mutex_lock(&d->lock);
			ret = sn_rings_stop(l);
			mutex_unlock(&d->lock);
			if (!ret)
				break;
			WARN_ON_ONCE(ret != -EAGAIN);
			msleep(1);
		}
		dev_info(&svc->dev, "strix_nhi: left %s\n", dev_name(&d->ib.dev));
	}
	sn_link_free(l);
	if (!d)
		return;
	mutex_lock(&sn_groups_lock);
	if (!--d->attached) {
		/* In the same hold as the count: nothing attaches to it now. */
		d->dying = true;
		list_del_init(&d->group_entry);
		last = true;
	}
	mutex_unlock(&sn_groups_lock);
	if (last)
		sn_group_kill(d);
	kref_put(&d->kref, sn_group_release);
}
/* Grouped shutdown: the first member to shut down stops the group's poller
 * and every link's rings, as sn_shutdown() does for one. */
static void sn_shutdown_grouped(struct tb_service *svc, struct sn_link *l)
{
	struct sn_device *d = NULL;
	unsigned int i;

	/* A pending link must not be attached (and its rings started) after
	 * its shutdown hook: fence the rendezvous as remove does. */
	mutex_lock(&sn_groups_lock);
	l->removing = true;
	mutex_unlock(&sn_groups_lock);
	wait_event(sn_rendezvous_wait, !READ_ONCE(l->rendezvous_busy));
	mutex_lock(&sn_groups_lock);
	if (l->attached) {
		d = l->device;
		kref_get(&d->kref);
	}
	mutex_unlock(&sn_groups_lock);
	if (!d)
		return;
	mutex_lock(&d->lifecycle);
	if (!d->shut_down) {
		d->shut_down = true;
		mutex_lock(&d->lock);
		d->dead = true; d->ready.peer_ready = 0;
		if (d->qp) sn_qp_error(d->qp, IB_WC_GENERAL_ERR);
		mutex_unlock(&d->lock);
		if (d->thread) {
			wake_up(&d->poll_wait);
			kthread_stop(d->thread);
			d->thread = NULL;
		}
		/* Links detach only under the lifecycle mutex, which we hold. */
		for (i = 0; i < SN_MAX_LINKS; i++) {
			struct sn_link *x = d->links[i];
			int ret, tries = 1000;

			if (!x)
				continue;
			for (;;) {
				mutex_lock(&d->lock);
				ret = sn_rings_stop(x);
				mutex_unlock(&d->lock);
				if (ret != -EAGAIN || !--tries)
					break;
				msleep(1);
			}
			dev_info(&x->service->dev, "shutdown: poller and rings stopped, path release %d\n", ret);
		}
	}
	mutex_unlock(&d->lifecycle);
	kref_put(&d->kref, sn_group_release);
}
static int sn_probe(struct tb_service *svc, const struct tb_service_id *id)
{
	struct tb_xdomain *xd = tb_service_parent(svc);
	struct net_device *netdev;
	struct sn_link *l;
	int ret;

	if (!sn_supported_nhi(to_pci_dev(xd->tb->nhi->dev)->vendor,
	    to_pci_dev(xd->tb->nhi->dev)->device))
		return -EOPNOTSUPP;
	netdev = sn_find_netdev(svc);
	/* TB-IP is optional: absent it the wire handshake alone proves link and
	 * peer liveness, and the zero-copy data plane gets its ring HopID. A
	 * grouped link has no carrier to gate on (out of scope). */
	if (netdev && rail_group) {
		dev_warn(&svc->dev, "strix_nhi: rail_group does not run beside thunderbolt-net\n");
		dev_put(netdev);
		return -EBUSY;
	}
	l = sn_link_alloc(svc);
	if (IS_ERR(l)) {
		dev_put(netdev);
		return PTR_ERR(l);
	}
	l->netdev = netdev;
	ret = rail_group ? sn_probe_grouped(svc, l) : sn_probe_single(svc, l);
	if (ret) {
		sn_link_put_hops(l);
		dev_put(l->netdev);
		kfree(l);
	}
	return ret;
}
static void sn_remove(struct tb_service *svc)
{
	struct sn_link *l = tb_service_get_drvdata(svc);

	if (rail_group)
		sn_remove_grouped(svc, l);
	else
		sn_remove_single(svc, l);
}
/* An active experimental service cannot yet be safely suspended/resumed.
 * Reject system suspend rather than silently leaving active DMA paths. */
static int sn_suspend(struct device *dev)
{
	return -EBUSY;
}
/* System shutdown or reboot. Nothing stops this device before the NHI's own
 * shutdown, which removes the whole domain and only then runs sn_remove(), under
 * the core lock; until that point the poller and the DMA rings kept running
 * through device_shutdown(). Quiesce them first, as thunderbolt_net does: the
 * poller, then the rings. The IB device stays registered and sn_remove() still
 * runs later, finding both already stopped. Bounded, because a reboot must never
 * wait on the core lock without limit; sn_rings_stop() stops the rings before it
 * can return -EAGAIN, so DMA is quiet even if the path release is left to
 * sn_remove(). Added after a reboot hung in late shutdown with this driver
 * active (2026-10-12, docs/ZEROCOPY_VERBS.md round seventeen). The hang's cause
 * was not captured: this removes one candidate, it is not a demonstrated fix. */
static void sn_shutdown(struct tb_service *svc)
{
	struct sn_link *l = tb_service_get_drvdata(svc);
	struct sn_device *d = l->device;
	int ret, tries = 1000;

	if (rail_group) {
		sn_shutdown_grouped(svc, l);
		return;
	}
	mutex_lock(&d->lock);
	d->dead = true; d->ready.peer_ready = 0;
	if (d->qp) sn_qp_error(d->qp, IB_WC_GENERAL_ERR);
	mutex_unlock(&d->lock);
	/* As in sn_remove(): the poller goes first, and never under d->lock. */
	if (d->thread) {
		wake_up(&d->poll_wait);
		kthread_stop(d->thread);
		d->thread = NULL;
	}
	while ((ret = sn_rings_stop(l)) == -EAGAIN && --tries)
		msleep(1);
	/* One line per reboot, so a capture shows the hook ran and how it ended. */
	dev_info(&svc->dev, "shutdown: poller and rings stopped, path release %d\n", ret);
}
static const struct dev_pm_ops sn_pm_ops = {
	.suspend = sn_suspend, .freeze = sn_suspend, .poweroff = sn_suspend,
};
static const struct tb_service_id sn_ids[] = {{ TB_SERVICE(SN_SERVICE, 1) }, {}};
/* Intentionally no module-device alias: never auto-load from a peer advert. */
static struct tb_service_driver sn_driver = {
	.driver = {.owner = THIS_MODULE, .name = "strix_nhi", .pm = &sn_pm_ops},
	.probe = sn_probe, .remove = sn_remove, .shutdown = sn_shutdown,
	.id_table = sn_ids,
};
/* The accelerated frame CRC must equal the bit-serial definition at every
 * length the wire uses, with the CRC field both clear and set, or this build
 * could not talk to any other. Checked once at load; the reference costs about
 * 25 us per 4 KiB, so this is well under a millisecond. */
static int __init sn_crc_selftest(void)
{
	static const size_t sizes[] = { 0, 1, 95, 96, 97, 99, 100, 101,
		SN_HEADER, SN_HEADER + 256, SN_HEADER + 3000, SN_FRAME };
	size_t i, j;
	int ret = 0;
	u8 *buf = kmalloc(SN_FRAME, GFP_KERNEL);

	if (!buf) return -ENOMEM;
	for (j = 0; j < SN_FRAME; j++)
		buf[j] = (u8)(j * 131 + 7) ^ (u8)(j >> 5);
	for (i = 0; i < ARRAY_SIZE(sizes) && !ret; i++) {
		if (sn_crc(buf, sizes[i]) != sn_crc_reference(buf, sizes[i]))
			ret = -EINVAL;
		/* Set the CRC field: both must still treat it as zero. */
		buf[97] ^= 0x5a;
		if (sn_crc(buf, sizes[i]) != sn_crc_reference(buf, sizes[i]))
			ret = -EINVAL;
	}
	kfree(buf);
	if (ret)
		pr_err("strix_nhi: crc32c() disagrees with the wire CRC; refusing to load\n");
	return ret;
}
static int __init sn_init(void)
{
	int ret;

	if (!enable) return -EACCES;
	do {
		sn_token_hi = get_random_u64(); sn_token_lo = get_random_u64();
	} while (!sn_token_hi && !sn_token_lo);
	ret = sn_crc_selftest();
	if (ret) return ret;
	sn_directory = tb_property_create_dir(&sn_uuid);
	if (!sn_directory) return -ENOMEM;
	ret = tb_property_add_immediate(sn_directory, "prtcid", 1);
	if (!ret) ret = tb_property_add_immediate(sn_directory, "prtcvers", SN_VERSION);
	if (!ret) ret = tb_property_add_immediate(sn_directory, "prtcrevs", 0);
	if (!ret) ret = tb_property_add_immediate(sn_directory, "prtcstns", 0);
	if (ret) goto free;
	ret = tb_register_property_dir(SN_SERVICE, sn_directory);
	if (ret) goto free;
	if (rail_group) {
		sn_wq = alloc_ordered_workqueue("strix_nhi_rendezvous", 0);
		if (!sn_wq) { ret = -ENOMEM; goto unregister; }
	}
	ret = tb_register_service_driver(&sn_driver);
	if (!ret) return 0;
	if (sn_wq) {
		/* Services probed before the failure may have queued it. */
		mutex_lock(&sn_groups_lock);
		sn_unloading = true;
		mutex_unlock(&sn_groups_lock);
		cancel_delayed_work_sync(&sn_rendezvous);
		destroy_workqueue(sn_wq);
		sn_wq = NULL;
	}
unregister:
	tb_unregister_property_dir(SN_SERVICE, sn_directory);
free:
	tb_property_free_dir(sn_directory);
	return ret;
}
static void __exit sn_exit(void)
{
	/* Grouped: block new groups and the rendezvous first, then detach every
	 * link (the last of each group takes its device), then the queue. */
	if (sn_wq) {
		mutex_lock(&sn_groups_lock);
		sn_unloading = true;
		mutex_unlock(&sn_groups_lock);
		cancel_delayed_work_sync(&sn_rendezvous);
	}
	tb_unregister_service_driver(&sn_driver);
	if (sn_wq) {
		cancel_delayed_work_sync(&sn_rendezvous);
		destroy_workqueue(sn_wq);
		WARN_ON(!list_empty(&sn_groups) || !list_empty(&sn_pending));
	}
	tb_unregister_property_dir(SN_SERVICE, sn_directory);
	tb_property_free_dir(sn_directory);
}
module_init(sn_init);
module_exit(sn_exit);
MODULE_LICENSE("GPL");
/* dma_buf_vmap_unlocked() for GPU-memory MRs (mr.c). */
MODULE_IMPORT_NS("DMA_BUF");
MODULE_DESCRIPTION("Opt-in native NHI CPU-copy software verbs; not RoCE");
