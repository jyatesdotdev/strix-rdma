// SPDX-License-Identifier: GPL-2.0-only
#include <linux/dma-mapping.h>
#include "strix_nhi.h"

static void sn_ring_callback(struct tb_ring *ring, struct ring_frame *frame, bool canceled)
{
	struct sn_slot *s = container_of(frame, struct sn_slot, frame);
	struct sn_link *l = s->link;
	unsigned long flags;

	spin_lock_irqsave(&l->ring_lock, flags);
	s->canceled = canceled;
	s->done = true;
	spin_unlock_irqrestore(&l->ring_lock, flags);
	sn_schedule(l->device);
}
static bool sn_slot_done(struct sn_link *l, struct sn_slot *s)
{
	unsigned long flags;
	bool done;

	spin_lock_irqsave(&l->ring_lock, flags);
	done = s->done;
	if (done)
		s->done = false;
	spin_unlock_irqrestore(&l->ring_lock, flags);
	return done;
}
/* Control RX ring polling mode (round nineteen). Instead of scheduling
 * ring_work, which then calls sn_ring_callback() per frame, the core masks the
 * ring interrupt and calls this in interrupt context; the completed frames stay
 * in the descriptors until sn_ring_reap() takes them. A spinning poller so
 * harvests a frame as soon as its descriptor completes, without the interrupt
 * -> workqueue -> callback hop (about 2-3 us per frame, measured), and the
 * interrupt only matters for waking a poller that sleeps. */
static void sn_rx_start_poll(void *data)
{
	struct sn_link *l = data;

	WRITE_ONCE(l->rx_poll_masked, true);
	sn_schedule(l->device);
}
/* Take every completed control RX descriptor and mark its slot done, exactly
 * as sn_ring_callback() would. Runs only in the poller thread, which alone
 * starts and stops the rings, so the ring cannot go away underneath it; frames
 * still in flight at a ring stop are cancelled through the callback as before. */
static bool sn_ring_take(struct sn_link *l)
{
	struct ring_frame *f;
	bool any = false;

	while ((f = tb_ring_poll(l->rx_ring))) {
		struct sn_slot *s = container_of(f, struct sn_slot, frame);
		unsigned long flags;

		spin_lock_irqsave(&l->ring_lock, flags);
		s->canceled = false;
		s->done = true;
		spin_unlock_irqrestore(&l->ring_lock, flags);
		any = true;
	}
	return any;
}
/* Grouped, a link idle this long goes back to its interrupt: the poller spins
 * for the link that carries traffic, and polling an idle one beside it cost
 * the bulk path ~7% (2026-10-25, grouped boot 2). */
#define SN_RX_IDLE_NS (1000 * 1000)
static void sn_ring_reap(struct sn_link *l)
{
	struct sn_device *d;

	if (!READ_ONCE(l->rings_started) || !l->rx_ring || !l->rx_polling)
		return;
	d = l->device;
	if (!d->grouped) {
		sn_ring_take(l);
		return;
	}
	/* Unmasked, the ring's next frame raises its interrupt, which masks it
	 * again and wakes us (sn_rx_start_poll): nothing to poll until then. */
	if (!READ_ONCE(l->rx_poll_masked))
		return;
	if (sn_ring_take(l)) {
		l->rx_seen_ns = READ_ONCE(d->last_pass_ns);
		return;
	}
	if (READ_ONCE(d->last_pass_ns) - l->rx_seen_ns < SN_RX_IDLE_NS)
		return;
	/* Idle: unmask, then look once more for a frame that completed before
	 * the unmask, which raises nothing. The flag is cleared first, so an
	 * interrupt right after the unmask re-arms it. */
	WRITE_ONCE(l->rx_poll_masked, false);
	tb_ring_poll_complete(l->rx_ring);
	if (sn_ring_take(l))
		l->rx_seen_ns = READ_ONCE(d->last_pass_ns);
}
/* Before the poller sleeps: unmask the RX interrupt so the next frame wakes
 * it. The flag is cleared first, so an interrupt right after the unmask
 * re-arms it. The caller then checks once more for frames that completed
 * before the unmask. */
void sn_ring_poll_rearm(struct sn_device *d)
{
	unsigned int i;

	for (i = 0; i < SN_MAX_LINKS; i++) {
		struct sn_link *l = READ_ONCE(d->links[i]);

		if (!l || !READ_ONCE(l->rings_started) || !l->rx_ring ||
		    !l->rx_polling || !READ_ONCE(l->rx_poll_masked))
			continue;
		WRITE_ONCE(l->rx_poll_masked, false);
		tb_ring_poll_complete(l->rx_ring);
		/* Grouped, sn_ring_reap() skips an unmasked ring, so the caller's
		 * look for frames that beat the unmask is made here. */
		if (l->device->grouped)
			sn_ring_take(l);
	}
}
/* Advisory scheduling hint only, so it must be lock-free. The poller peeks
 * roughly once per microsecond while cold; taking ring_lock that often
 * contends with the ring callback that sets the flag, and measurably slows
 * the receive path (a 2 ms spin window cost ~85% of throughput). A stale or
 * torn read costs at most one extra spin iteration or one callback-driven
 * wake, so correctness does not depend on it -- the drain re-reads under the
 * lock in sn_slot_done. */
static bool sn_slot_peek(struct sn_slot *s)
{
	return READ_ONCE(s->done);
}
/* Stop the control ring pair. The RX ring runs in the core's polling mode,
 * whose interrupt the core masks while we poll; tb_ring_stop() then finds it
 * masked and warns (seen on hardware when a link was quarantined mid-traffic,
 * 2026-10-25). Unmask it first, with the ring's vector held off so no
 * interrupt can mask it again before the stop. */
static void sn_ctl_rings_stop(struct sn_link *l)
{
	struct tb_ring *rx = l->rx_ring;

	tb_ring_stop(l->tx_ring);
	if (l->rx_polling && rx->irq > 0) {
		disable_irq(rx->irq);
		tb_ring_poll_complete(rx);
		WRITE_ONCE(l->rx_poll_masked, false);
		tb_ring_stop(rx);
		enable_irq(rx->irq);
	} else {
		tb_ring_stop(rx);
	}
}
/* Lock-free hint for the idle spin: any completed ring work pending? Runs only
 * in the poller, which is parked while a link is unpublished. */
bool sn_ring_pending(struct sn_device *d)
{
	unsigned int i;

	for (i = 0; i < SN_MAX_LINKS; i++) {
		struct sn_link *l = READ_ONCE(d->links[i]);

		if (!l || !READ_ONCE(l->rings_started))
			continue;
		sn_ring_reap(l);
		/* Only RX completions are latency-critical pending work. A
		 * completed TX slot is bookkeeping: the send path reaps it before
		 * it needs the space. Treating it as pending would pin the poller
		 * between sends. */
		if (sn_slot_peek(&l->rx[l->rx_tail % SN_RING_SIZE]))
			return true;
		/* The zero-copy burst path lands on the second ring pair; the
		 * poller must see it too or it sleeps mid-burst and pays a wake-up
		 * per frame. Both are hints: a stale read only costs one
		 * callback-driven wake. */
		if (READ_ONCE(l->zdata) && l->data_rx_tail != l->data_rx_head &&
		    sn_slot_peek(&l->data_rx[l->data_rx_tail % SN_RING_SIZE]))
			return true;
	}
	return false;
}
/* Aggregate readiness: the device can carry the session while some link can.
 * Each engine send still checks its own link (sn_link_local_ready). Alone,
 * these are exactly the link's flags. */
void sn_device_ready_update(struct sn_device *d)
{
	unsigned int i, primed = 0, started = 0, paths = 0, carrier = 0;
	bool zdata = false;

	for (i = 0; i < SN_MAX_LINKS; i++) {
		struct sn_link *l = d->links[i];

		if (!l)
			continue;
		primed |= l->rx_primed; started |= l->rings_started;
		paths |= l->paths_active; carrier |= l->carrier;
		zdata |= l->zdata;
	}
	d->ready.rx_primed = primed; d->ready.rings_started = started;
	d->ready.paths_active = paths; d->ready.carrier = carrier;
	WRITE_ONCE(d->zdata, zdata);
	/* The kill-switches are read-only parameters, latched with the plane. */
	d->zc_write = zdata && sn_zc_write;
	d->zc_read = zdata && sn_zc_read;
	d->caps = SN_CAPS_V1 | (zdata ? SN_CAP_ZDATA : 0);
}
int sn_link_error(struct sn_link *l, int err)
{
	if (!l->device->grouped)
		return err;
	l->faulted = true;
	return -EAGAIN;
}

/* Grouped: a new link's rings take fresh NHI ring numbers, round robin,
 * instead of the lowest free ones its predecessor just released. A cable
 * pulled in the middle of heavy bursts left its re-plugged successor unable to
 * send a single frame until a power cycle, on rings with the same numbers
 * (2026-10-25); the suspect is E2E credit state the NHI keeps per ring. Rings
 * whose number is taken are skipped without asking the core, which warns. */
static atomic_t sn_ring_rotor = ATOMIC_INIT(0);
static int sn_fresh_hop(struct sn_link *l, struct tb_nhi *nhi, bool tx)
{
	unsigned int n = nhi->hop_count, i, start;

	if (!l->device->grouped || n < 6)
		return -1;
	start = atomic_inc_return(&sn_ring_rotor);
	/* 2 .. n - 1: ring 0 is the control channel, 1 may be E2E-reserved. */
	for (i = 0; i < n - 2; i++) {
		unsigned int hop = 2 + (start + i) % (n - 2);

		if (!(tx ? READ_ONCE(nhi->tx_rings[hop]) : READ_ONCE(nhi->rx_rings[hop])))
			return hop;
	}
	return -1;
}
static struct tb_ring *sn_ring_alloc_tx(struct sn_link *l, struct tb_nhi *nhi, unsigned int flags)
{
	struct tb_ring *r = tb_ring_alloc_tx(nhi, sn_fresh_hop(l, nhi, true), SN_RING_SIZE, flags);

	return r ?: tb_ring_alloc_tx(nhi, -1, SN_RING_SIZE, flags);
}
/* The RX ring takes its TX partner's number when free, as -1 would. */
static struct tb_ring *sn_ring_alloc_rx(struct sn_link *l, struct tb_nhi *nhi, unsigned int flags,
					int e2e_tx_hop, void (*start_poll)(void *), void *data)
{
	int hop = -1;
	struct tb_ring *r;

	if (l->device->grouped)
		hop = !READ_ONCE(nhi->rx_rings[e2e_tx_hop]) ? e2e_tx_hop : sn_fresh_hop(l, nhi, false);
	r = tb_ring_alloc_rx(nhi, hop, SN_RING_SIZE, flags, e2e_tx_hop, BIT(1), BIT(2), start_poll, data);
	return r ?: tb_ring_alloc_rx(nhi, -1, SN_RING_SIZE, flags, e2e_tx_hop, BIT(1), BIT(2), start_poll, data);
}

/* ---- Zero-copy data plane: header-less payload frames over a second ring
 * pair, DMA'd directly from/to the application's registered-MR pages. */

static void sn_data_slots_init(struct sn_link *l, struct sn_slot *slots)
{
	int i;

	for (i = 0; i < SN_RING_SIZE; i++) {
		slots[i].link = l;
		slots[i].frame.callback = sn_ring_callback;
		slots[i].buffer = NULL;	/* frames point at MR pages, not coherent buffers */
	}
}
/* Allocate and start the data ring pair and enable its path tuple (slot 1).
 * Returns -EAGAIN for a busy core (retry next pass), -ENOMEM when no second
 * ring HopID exists (thunderbolt-net present: stay staged-only), 0 on success. */
int sn_data_rings_start(struct sn_link *l)
{
	struct sn_device *d = l->device;
	struct tb_xdomain *xd = tb_service_parent(l->service);
	int ret;

	lockdep_assert_held(&d->lock);
	if (l->zdata)
		return 0;
	if (l->out_hop2 < 0 || l->in_hop2 < 0)
		return -ENOMEM;
	if (!l->data_tx_ring) {
		l->data_tx_ring = sn_ring_alloc_tx(l, xd->tb->nhi,
						 RING_FLAG_FRAME | RING_FLAG_E2E);
		if (!l->data_tx_ring)
			return -ENOMEM;
		l->data_rx_ring = sn_ring_alloc_rx(l, xd->tb->nhi,
			RING_FLAG_FRAME | RING_FLAG_E2E, l->data_tx_ring->hop, NULL, NULL);
		if (!l->data_rx_ring) {
			tb_ring_free(l->data_tx_ring); l->data_tx_ring = NULL;
			return -ENOMEM;
		}
		sn_data_slots_init(l, l->data_tx);
		sn_data_slots_init(l, l->data_rx);
		/* Moderate data-ring interrupts before they go live
		 * (tb_ring_throttling requires a stopped ring). Without this each
		 * 4 KiB frame raises one interrupt: measured 1,229,852 RX
		 * interrupts for 1,228,800 frames received. Batching them is safe
		 * because the drain consumes every pending frame per pass (37 frames
		 * accumulate per 128 us at wire speed, well inside the 64-slot ring).
		 * The control ring stays unthrottled -- it carries the acks and
		 * descriptors whose latency the 36 us ping-pong floor depends on.
		 * The window is the data_throttle_ns module parameter; 0 leaves both
		 * data rings unmoderated (lowest latency, per-frame interrupts). */
		if (sn_data_throttle_ns &&
		    (tb_ring_throttling(l->data_tx_ring, sn_data_throttle_ns) ||
		     tb_ring_throttling(l->data_rx_ring, sn_data_throttle_ns)))
			dev_warn(&l->service->dev,
				 "strix_nhi: data ring interrupt throttling unavailable\n");
		tb_ring_start(l->data_tx_ring);
		tb_ring_start(l->data_rx_ring);
		l->data_rings_started = true;
	}
	ret = tb_xdomain_try_enable_native_paths(xd, l->out_hop2,
		l->data_tx_ring->hop, l->in_hop2, l->data_rx_ring->hop);
	/* EBUSY means an old single-tuple core; stay staged-only. */
	if (ret == -EBUSY)
		return -ENOMEM;
	if (ret)
		return ret;	/* EAGAIN retries next pass; rings stay allocated. */
	l->zdata = true;
	sn_device_ready_update(d);
	if (d->grouped)
		dev_info(&l->service->dev, "strix_nhi: data rings %d/%d\n",
			 l->data_tx_ring->hop, l->data_rx_ring->hop);
	return 0;
}
static int sn_slots_alloc(struct sn_link *l, struct tb_ring *r, struct sn_slot *slots)
{
	int i;

	for (i = 0; i < SN_RING_SIZE; i++) {
		struct sn_slot *s = &slots[i];

		s->link = l;
		s->frame.callback = sn_ring_callback;
		s->buffer = dma_alloc_coherent(tb_ring_dma_device(r), SN_FRAME,
				&s->frame.buffer_phy, GFP_KERNEL);
		if (!s->buffer)
			return -ENOMEM;
	}
	return 0;
}
static void sn_slots_free(struct tb_ring *r, struct sn_slot *slots)
{
	int i;

	if (!r)
		return;
	for (i = 0; i < SN_RING_SIZE; i++) {
		struct sn_slot *s = &slots[i];

		if (s->buffer)
			dma_free_coherent(tb_ring_dma_device(r), SN_FRAME,
					  s->buffer, s->frame.buffer_phy);
		s->buffer = NULL;
		s->done = false;
	}
}
int sn_rings_start(struct sn_link *l)
{
	struct sn_device *d = l->device;
	struct tb_xdomain *xd = tb_service_parent(l->service);
	unsigned int flags;
	int ret, i;

	/* A previous nonblocking teardown may still own the exact path tuple. */
	if (l->tx_ring || l->rx_ring) {
		ret = sn_rings_stop(l);
		if (ret) return ret;
	}
	/* ctl_e2e=0 drops E2E from this pair only, leaving one E2E pair per host
	 * (rounds twelve and seventeen). The hop is still passed: the core only
	 * consults it when the flag is set. */
	flags = RING_FLAG_FRAME | (sn_ctl_e2e ? RING_FLAG_E2E : 0);
	l->tx_ring = sn_ring_alloc_tx(l, xd->tb->nhi, flags);
	if (!l->tx_ring)
		return -ENOMEM;
	l->rx_poll_masked = false;
	l->rx_polling = sn_ctl_rx_poll;
	l->rx_ring = sn_ring_alloc_rx(l, xd->tb->nhi, flags, l->tx_ring->hop,
		l->rx_polling ? sn_rx_start_poll : NULL, l);
	if (!l->rx_ring) {
		ret = -ENOMEM;
		goto fail;
	}
	ret = sn_slots_alloc(l, l->tx_ring, l->tx);
	if (ret) goto fail;
	ret = sn_slots_alloc(l, l->rx_ring, l->rx);
	if (ret) goto fail;
	tb_ring_start(l->tx_ring);
	tb_ring_start(l->rx_ring);
	l->rings_started = true;
	for (i = 0; i < SN_RING_SIZE; i++) {
		ret = tb_ring_rx(l->rx_ring, &l->rx[i].frame);
		if (ret) goto fail;
	}
	l->rx_primed = true;
	ret = tb_xdomain_try_enable_native_paths(xd, l->out_hop, l->tx_ring->hop,
				     l->in_hop, l->rx_ring->hop);
	if (ret) goto fail;
	l->paths_active = true;
	sn_device_ready_update(d);
	if (d->grouped)
		dev_info(&l->service->dev,
			 "strix_nhi: control rings %d/%d, HopIDs in %d/%d out %d/%d\n",
			 l->tx_ring->hop, l->rx_ring->hop, l->in_hop, l->in_hop2,
			 l->out_hop, l->out_hop2);
	/* The zero-copy data plane starts with the control rings so the HELLO
	 * capabilities advertise the actual local state from the first frame.
	 * Missing second HopID/tuple slot keeps the driver staged-only. */
	if (!l->zc_unavail && l->out_hop2 >= 0 && l->in_hop2 >= 0) {
		ret = sn_data_rings_start(l);
		if (ret == -ENOMEM)
			l->zc_unavail = true;
		else if (ret && ret != -EAGAIN && ret != -ENODEV)
			goto fail;
	}
	return 0;
fail:
	sn_rings_stop(l);
	return ret;
}
/* Wire-version mismatch from a peer: the session is refused frame by frame, so
 * this is the only place it becomes visible. Warn on the first frame. */
void sn_peer_version_mismatch(struct sn_device *d, unsigned int version)
{
	if (d->version_mismatch == 1)
		ibdev_warn(&d->ib,
			   "strix_nhi: peer speaks wire version %u, this build speaks %u; refusing the session\n",
			   version, SN_VERSION);
}
int sn_rings_stop(struct sn_link *l)
{
	struct sn_device *d = l->device;
	struct tb_xdomain *xd = tb_service_parent(l->service);
	int ret;

	/* No peer close packet. tb_ring_stop disables local DMA and synchronously
	 * joins cancellation callbacks. Only then may staging memory be freed. */
	/* Stop each pair only while it runs: this is retried on EAGAIN below (from
	 * sn_remove and from every poller pass after carrier loss), and a hot
	 * unplug makes that the normal case because core removal holds the lock
	 * the disable trylocks. Re-stopping a stopped ring trips a core WARN. */
	if (l->data_rings_started) {
		if (l->data_tx_ring) tb_ring_stop(l->data_tx_ring);
		if (l->data_rx_ring) tb_ring_stop(l->data_rx_ring);
		l->data_rings_started = false;
	}
	if (l->rings_started) {
		sn_ctl_rings_stop(l);
		l->rings_started = false;
	}
	l->zdata = false;
	sn_device_ready_update(d);
	if (l->paths_active) {
		ret = tb_xdomain_try_disable_native_paths(xd);
		/* Core owns the exact admitted tuple. EAGAIN retains EVERY ring,
		 * buffer and HopID; ENODEV proves core cleanup already completed. */
		if (ret && ret != -ENODEV) return ret;
		l->paths_active = false;
	}
	if (l->data_tx_ring) { tb_ring_free(l->data_tx_ring); l->data_tx_ring = NULL; }
	if (l->data_rx_ring) { tb_ring_free(l->data_rx_ring); l->data_rx_ring = NULL; }
	l->data_tx_head = l->data_tx_tail = l->data_rx_head = l->data_rx_tail = 0;
	l->rx_primed = false;
	sn_device_ready_update(d);
	sn_slots_free(l->tx_ring, l->tx);
	sn_slots_free(l->rx_ring, l->rx);
	if (l->tx_ring) tb_ring_free(l->tx_ring);
	if (l->rx_ring) tb_ring_free(l->rx_ring);
	l->tx_ring = l->rx_ring = NULL;
	l->tx_head = l->tx_tail = l->rx_tail = 0;
	return 0;
}
/* The link's rings and paths are up and it has not been quarantined. */
bool sn_link_local_ready(const struct sn_link *l)
{
	return l && l->rings_started && l->paths_active && l->rx_primed &&
	       !l->reset_rings && l->lstate != SN_LS_QUARANTINED &&
	       !l->device->dead && l->carrier &&
	       /* Grouped, every link an attempt may take runs the data plane. */
	       (l->zdata || !l->device->grouped);
}
/* Quarantine (protocol.c): stop the link's rings. tb_ring_stop() disables the
 * ring and joins its callbacks, so no DMA from this incarnation lands after
 * this returns. Paths, HopIDs, buffers and the ring objects stay until the
 * service is removed: v4 never restarts a link in place. */
void sn_link_stop(struct sn_link *l)
{
	struct sn_device *d = l->device;

	lockdep_assert_held(&d->lock);
	if (l->data_rings_started) {
		if (l->data_tx_ring) tb_ring_stop(l->data_tx_ring);
		if (l->data_rx_ring) tb_ring_stop(l->data_rx_ring);
		l->data_rings_started = false;
	}
	if (l->rings_started) {
		sn_ctl_rings_stop(l);
		l->rings_started = false;
	}
	l->zdata = false;
	sn_device_ready_update(d);
}
/* Harvest completed control TX slots, stamping the link's TX clocks once if
 * any completed. True at a canceled slot, which stays unharvested. */
static bool sn_link_tx_reap(struct sn_link *l)
{
	bool reaped = false, canceled = false;

	while (l->tx_head != l->tx_tail &&
	       sn_slot_done(l, &l->tx[l->tx_tail % SN_RING_SIZE])) {
		if (l->tx[l->tx_tail % SN_RING_SIZE].canceled) {
			canceled = true;
			break;
		}
		l->tx_tail++;
		reaped = true;
	}
	/* The pass's start is close enough for a 100 ms diagnostic, and costs
	 * no clock read per reap (one per stripe frame, before this). */
	if (reaped)
		l->tx_moved_ns = READ_ONCE(l->device->last_pass_ns);
	return canceled;
}
int sn_link_send(struct sn_link *l, struct sn_header *h, const void *payload, bool control)
{
	struct sn_device *d;
	struct sn_slot *s;
	bool link = h->opcode == SN_LINK_HELLO || h->opcode == SN_LINK_DOWN;
	bool hs = h->opcode >= SN_HELLO && h->opcode <= SN_BIND_ACK;
	unsigned int limit = SN_RING_SIZE - 1;
	int ret;

	if (!l)
		return -ENOLINK;
	d = l->device;
	lockdep_assert_held(&d->lock);
	if (!sn_link_local_ready(l))
		return -ENOLINK;
	/* Marked for quarantine at the engine's next pass: nothing more goes
	 * out on it, and the caller waits rather than failing the QP. */
	if (l->faulted)
		return -EAGAIN;
	if (d->dead || l->reset_rings)
		return -ENOLINK;
	if (smp_load_acquire(&tb_service_parent(l->service)->native_dma_stopping) ||
	    READ_ONCE(tb_service_parent(l->service)->is_unplugged))
		return sn_link_error(l, -ENOLINK);
	/* Link frames need only the link; session handshake frames local paths;
	 * everything else the fully established reciprocal session. */
	if (!link && (hs ? !sn_local_ready(&d->ready) : !sn_ready(&d->ready)))
		return -ENOLINK;
	if (!control) limit -= SN_CONTROL_RESERVE;
	if (sn_link_tx_reap(l))
		return sn_link_error(l, -EIO);
	if (l->tx_head - l->tx_tail >= limit)
		return -EAGAIN;
	s = &l->tx[l->tx_head % SN_RING_SIZE];
	if (h->length) memcpy(s->buffer + SN_HEADER, payload, h->length);
	if (sn_encode(s->buffer, SN_FRAME, h))
		return -EINVAL;
	s->frame.size = (SN_HEADER + h->length) & 0xfff;
	s->frame.flags = 0;
	/* Match tbnet's proven framing: sof=FRAME_START(1), eof=FRAME_END(2). */
	s->frame.sof = 1; s->frame.eof = 2;
	s->canceled = false;
	dma_wmb();
	ret = tb_ring_tx(l->tx_ring, &s->frame);
	if (!ret) {
		u64 now = ktime_get_ns();

		if (l->tx_head == l->tx_tail)
			l->tx_moved_ns = now;	/* the stall clock starts now */
		l->tx_head++; d->tx_frames++;
		WRITE_ONCE(l->last_tx_ns, now);
		/* Keepalives and handshakes are not traffic: an idle pair goes
		 * quiet (round nineteen, and v4's periodic LINK_HELLO). */
		if (h->opcode != SN_CREDIT && !link && !hs)
			WRITE_ONCE(d->last_activity_ns, now);
		return 0;
	}
	return sn_link_error(l, ret);
}
unsigned int sn_link_tx_queued(struct sn_link *l)
{
	lockdep_assert_held(&l->device->lock);
	sn_link_tx_reap(l);
	return l->tx_head - l->tx_tail;
}
/* One link's control RX: hand every completed frame to the engine and repost
 * its slot. Grouped, a damaged frame or a failed repost marks the link for
 * quarantine and stops its harvest; alone, a damaged frame is dropped and a
 * failed repost fails the QP, as before rail groups. */
static void sn_link_receive(struct sn_device *d, struct sn_link *l)
{
	int i;

	if (!l->rings_started || l->faulted)
		return;
	sn_ring_reap(l);
	for (i = 0; i < SN_RING_SIZE; i++) {
		struct sn_slot *s = &l->rx[l->rx_tail % SN_RING_SIZE];

		if (!sn_slot_done(l, s)) break;
		l->rx_tail++;
		if (s->canceled) continue;
		dma_rmb();
		d->rx_frames++;
		if (!(s->frame.flags & (RING_DESC_CRC_ERROR | RING_DESC_BUFFER_OVERRUN)))
			sn_engine_receive(d, l, s->buffer, tb_ring_frame_size(&s->frame));
		else if (d->grouped)
			l->faulted = true;
		s->frame.size = 0;
		s->frame.flags = 0;
		if (tb_ring_rx(l->rx_ring, &s->frame)) {
			if (d->grouped)
				l->faulted = true;
			else if (d->qp)
				sn_qp_error(d->qp, IB_WC_GENERAL_ERR);
		}
		/* The engine may have quarantined it, or we just marked it. */
		if (l->faulted || !l->rings_started)
			break;
	}
}
void sn_ring_receive(struct sn_device *d)
{
	unsigned int i;

	lockdep_assert_held(&d->lock);
	for (i = 0; i < SN_MAX_LINKS && !d->dead; i++)
		if (d->links[i])
			sn_link_receive(d, d->links[i]);
}
/* Bound the IRQ-disabled core-ring section; DMA lookups and slot preparation
 * happen before it. One trailing doorbell per batch instead of per frame. */
#define SN_DATA_BATCH 16
static int sn_data_enqueue(struct tb_ring *ring, struct sn_slot *slots,
			   unsigned int head, unsigned int count)
{
	unsigned long flags;
	unsigned int i;
	int ret;

	ret = __tb_ring_batch_begin(ring, &flags);
	if (ret)
		return ret;
	for (i = 0; i < count; i++)
		__tb_ring_batch_add(ring, &slots[(head + i) % SN_RING_SIZE].frame);
	__tb_ring_batch_commit(ring, flags);
	return 0;
}
/* Queue header-less payload frames for one burst: the source MR, the address
 * inside it, the total bytes, and the cursor to advance. Frames never span a
 * physical page; the burst address must be page-aligned (checked by the
 * engine's eligibility). Returns 0 when the whole message is queued, -EAGAIN
 * when the data TX ring is full. The cursor belongs to the caller because not
 * every burst has an SQ WQE: a READ response bursts from the source MR the
 * request named and tracks its own offset. */
static int sn_data_burst(struct sn_link *l, struct sn_mr *mr, u64 address,
			 u32 total, u32 *offset)
{
	struct sn_device *d;
	struct sn_mr_map *map;
	int ret;

	if (!l)
		return -ENOLINK;
	d = l->device;

	lockdep_assert_held(&d->lock);
	if (d->dead)
		return -ENOLINK;
	if (l->faulted)
		return -EAGAIN;
	if (!l->zdata || l->reset_rings)
		return sn_link_error(l, -ENOLINK);
	map = sn_mr_mapping(l, mr);
	if (IS_ERR(map))
		return PTR_ERR(map);
	/* A GPU MR's mapping belongs to its exporter; never sync it here. */
	if (!mr->dmabuf)
		dma_sync_sg_for_device(map->dev, map->sgt->sgl,
			map->sgt->orig_nents, DMA_TO_DEVICE);
	while (l->data_tx_head != l->data_tx_tail &&
	       sn_slot_done(l, &l->data_tx[l->data_tx_tail % SN_RING_SIZE])) {
		if (l->data_tx[l->data_tx_tail % SN_RING_SIZE].canceled)
			return sn_link_error(l, -EIO);
		l->data_tx_tail++;
	}
	while (*offset < total) {
		unsigned int count = 0;
		u32 bytes = 0;

		while (count < SN_DATA_BATCH && *offset + bytes < total &&
		       l->data_tx_head - l->data_tx_tail + count < SN_RING_SIZE - 1) {
			struct sn_slot *s;
			dma_addr_t dma;
			u32 max, size;

			dma = sn_mr_dma(mr, map, address + *offset + bytes, &max);
			if (!dma || !max)
				return -EFAULT;
			size = min3(max, (u32)SN_FRAME, total - *offset - bytes);
			s = &l->data_tx[(l->data_tx_head + count) % SN_RING_SIZE];
			s->frame.buffer_phy = dma;
			s->frame.size = size & 0xfff;
			s->frame.flags = 0;
			s->frame.sof = 1;
			s->frame.eof = 2;
			s->canceled = false;
			count++;
			bytes += size;
		}
		if (!count)
			return -EAGAIN;
		ret = sn_data_enqueue(l->data_tx_ring, l->data_tx, l->data_tx_head, count);
		if (ret)
			return sn_link_error(l, ret);
		l->data_tx_head += count;
		d->tx_frames += count;
		*offset += bytes;
	}
	return 0;
}
/* Sender: queue the active SQ operation's payload from its own MR -- up to its
 * split point when striped, the rest going framed on the control ring. */
int sn_data_send_burst(struct sn_link *l, struct sn_qp *q)
{
	struct sn_wqe *w = &q->sq[q->sq_head];

	return sn_data_burst(l, w->mr, w->address,
			     q->stripe_point ? q->stripe_point : w->length, &q->zc_offset);
}
/* Responder: queue a zero-copy READ response straight from the source MR the
 * request named, which is retained until the READ_ACK. There is no SQ WQE for
 * it, so the cursor is the response's own. */
int sn_data_response_burst(struct sn_link *l, struct sn_qp *q)
{
	if (!q->remote_mr)
		return -EFAULT;
	return sn_data_burst(l, q->remote_mr, q->read_request.address,
		q->read_request.total, &q->response_offset);
}
/* Post more of the expected burst's landing-zone pages to the data RX ring.
 * The zone is the matched receive WQE's MR for a SEND burst, the
 * requester-addressed remote MR for a WRITE burst and the requester's own MR for
 * a READ response; q->zc_mr names it and is cleared the moment the expected byte
 * count lands. */
static int sn_zdata_repost(struct sn_link *l, struct sn_qp *q)
{
	struct sn_mr_map *map;

	lockdep_assert_held(&l->device->lock);
	if (!q->zc_mr)
		return 0;
	/* Mapped for this link's NHI when the landing was armed, and cached
	 * then: this runs every pass while a burst lands. */
	map = l->zdata_map_mr == q->zc_mr ? l->zdata_map : sn_mr_find_map(q->zc_mr, sn_link_nhi(l));
	if (!map)
		return -EFAULT;
	while (l->zdata_posted < q->zc_total &&
	       l->data_rx_head - l->data_rx_tail < SN_RING_SIZE - 1) {
		unsigned int count = 0;
		u32 bytes = 0;
		int ret;

		while (count < SN_DATA_BATCH && l->zdata_posted + bytes < q->zc_total &&
		       l->data_rx_head - l->data_rx_tail + count < SN_RING_SIZE - 1) {
			struct sn_slot *s;
			dma_addr_t dma;
			u32 max, size;

			dma = sn_mr_dma(q->zc_mr, map, q->zc_address + l->zdata_posted + bytes, &max);
			if (!dma || !max)
				return -EFAULT;
			size = min3(max, (u32)SN_FRAME, q->zc_total - l->zdata_posted - bytes);
			s = &l->data_rx[(l->data_rx_head + count) % SN_RING_SIZE];
			s->frame.buffer_phy = dma;
			s->frame.size = 0;
			s->frame.flags = 0;
			s->canceled = false;
			count++;
			bytes += size;
		}
		ret = sn_data_enqueue(l->data_rx_ring, l->data_rx, l->data_rx_head, count);
		if (ret)
			return sn_link_error(l, ret);
		l->data_rx_head += count;
		l->zdata_posted += bytes;
	}
	return 0;
}
/* Harvest completed data TX slots and report whether the ring is now empty.
 * A canceled slot is deliberately not harvested here, so it reads as not drained
 * and the caller's bounded retry budget fails the QP instead of spinning. */
bool sn_data_tx_drained(struct sn_link *l)
{
	/* A link that is gone or stopped holds nothing that can still go out. */
	if (!l || !l->data_rings_started)
		return true;
	lockdep_assert_held(&l->device->lock);
	while (l->data_tx_head != l->data_tx_tail &&
	       sn_slot_done(l, &l->data_tx[l->data_tx_tail % SN_RING_SIZE])) {
		if (l->data_tx[l->data_tx_tail % SN_RING_SIZE].canceled)
			break;
		l->data_tx_tail++;
	}
	return l->data_tx_head == l->data_tx_tail;
}
int sn_data_recv_start(struct sn_link *l, struct sn_qp *q)
{
	struct sn_mr_map *map;
	struct sn_device *d;
	int ret;

	if (!l || !q->zc_mr)
		return -EINVAL;
	d = l->device;
	lockdep_assert_held(&d->lock);
	map = sn_mr_mapping(l, q->zc_mr);
	if (IS_ERR(map))
		return PTR_ERR(map);
	if (!q->zc_mr->dmabuf)
		dma_sync_sg_for_device(map->dev, map->sgt->sgl,
			map->sgt->orig_nents, DMA_FROM_DEVICE);
	l->zdata_map = map; l->zdata_map_mr = q->zc_mr;
	l->zdata_posted = 0;
	ret = sn_zdata_repost(l, q);
	/* Grouped, a link that failed while arming is quarantined at the next
	 * pass, which abandons this landing and restarts the attempt; the
	 * QP is not the link's to fail. */
	return l->faulted ? 0 : ret;
}
/* Abort any in-progress zero-copy burst: stop+start both data rings (stop
 * synchronously joins the cancellation callbacks), drain every completed /
 * canceled slot so head/tail resync, and drop any slot that was queued but
 * never transmitted or filled. Without this an aborted burst leaves posted
 * RX buffers (and stale TX payload) in the rings, which then fill and
 * deadlock every subsequent burst. */
void sn_data_abort(struct sn_device *d)
{
	unsigned int i;

	lockdep_assert_held(&d->lock);
	/* Every link whose data plane runs; a quarantined link's rings are
	 * stopped for good and never restarted here. */
	for (i = 0; i < SN_MAX_LINKS; i++) {
		struct sn_link *l = d->links[i];

		if (!l || !l->zdata || !l->data_rx_ring || !l->data_tx_ring)
			continue;
		d->zc_aborts++;
		tb_ring_stop(l->data_tx_ring);
		tb_ring_start(l->data_tx_ring);
		tb_ring_stop(l->data_rx_ring);
		tb_ring_start(l->data_rx_ring);
		while (l->data_tx_tail != l->data_tx_head &&
		       sn_slot_done(l, &l->data_tx[l->data_tx_tail % SN_RING_SIZE]))
			l->data_tx_tail++;
		while (l->data_rx_tail != l->data_rx_head &&
		       sn_slot_done(l, &l->data_rx[l->data_rx_tail % SN_RING_SIZE]))
			l->data_rx_tail++;
		l->data_tx_head = l->data_tx_tail;
		l->data_rx_head = l->data_rx_tail;
		l->zdata_posted = 0;
	}
}
/* The link a snapshot describes: the QP's landing or attempt link, else the
 * first the device has. */
static struct sn_link *sn_snap_link(struct sn_device *d, struct sn_qp *q)
{
	unsigned int i;

	if (q && q->zc_link)
		return q->zc_link;
	if (q && q->tx_link)
		return q->tx_link;
	for (i = 0; i < SN_MAX_LINKS; i++)
		if (d->links[i])
			return d->links[i];
	return NULL;
}
void sn_stall_snapshot(struct sn_device *d, struct sn_qp *q, int status)
{
	struct sn_link *l = sn_snap_link(d, q);
	struct sn_stall_snap *s = status == SN_SNAP_BURST ? &d->snap_burst :
				  status < 0 ? &d->snap_tmo :
				  status ? &d->snap_err : &d->snap_drain;
	u64 now = ktime_get_ns(), count = s->count + 1;
	bool rings;

	lockdep_assert_held(&d->lock);
	if (!status && s->count && now - s->at_ns < NSEC_PER_MSEC)
		return;
	memset(s, 0, sizeof(*s));
	s->count = count; s->at_ns = now; s->status = status;
	s->since_land_ns = d->last_land_ns ? now - d->last_land_ns : 0;
	s->max_pass_gap_ns = d->max_pass_gap_ns;
	if (l) {
		s->data_tx_head = l->data_tx_head; s->data_tx_tail = l->data_tx_tail;
		s->data_rx_head = l->data_rx_head; s->data_rx_tail = l->data_rx_tail;
		s->zdata_posted = l->zdata_posted;
	}
	if (q) {
		s->qp = true;
		s->zc_received = q->zc_received; s->zc_total = q->zc_total;
		s->zc_expect = q->zc_expect; s->zc_state = q->zc_state;
		s->zc_read_staged = q->zc_read_staged;
		s->zc_read_armed = q->zc_read_armed;
		s->response_active = q->response_active;
		s->response_sent = q->response_sent;
		s->response_fallback = q->response_fallback;
		s->response_offset = q->response_offset;
	}
	rings = l && l->zdata && !d->dead && l->data_tx_ring && l->data_rx_ring;
	s->tx_ret = rings ? tb_ring_get_stats(l->data_tx_ring, &s->tx) : -ENODEV;
	s->rx_ret = rings ? tb_ring_get_stats(l->data_rx_ring, &s->rx) : -ENODEV;
}
/* One link's data RX: count landed bytes into the expected burst. */
static void sn_link_data_receive(struct sn_device *d, struct sn_link *l)
{
	int i;

	/* Nothing posted, nothing can land: no slot lock per pass. */
	if (!l->zdata || l->faulted || l->data_rx_head == l->data_rx_tail)
		return;
	for (i = 0; i < SN_RING_SIZE; i++) {
		struct sn_slot *s = &l->data_rx[l->data_rx_tail % SN_RING_SIZE];
		u32 size;

		if (!sn_slot_done(l, s)) break;
		l->data_rx_tail++;
		if (s->canceled) continue;
		dma_rmb();
		size = tb_ring_frame_size(&s->frame);
		if (s->frame.flags & (RING_DESC_CRC_ERROR | RING_DESC_BUFFER_OVERRUN)) {
			/* E2E makes this unreachable; byte accounting cannot
			 * recover. Grouped, the attempt restarts on another link. */
			if (d->grouped) {
				l->faulted = true;
				return;
			}
			if (d->qp)
				sn_qp_error(d->qp, IB_WC_GENERAL_ERR);
			continue;
		}
		d->rx_frames++;
		d->last_land_ns = ktime_get_ns();
		if (d->qp && d->qp->zc_expect) {
			if (d->qp->zc_received + size > d->qp->zc_total) {
				/* Overshoot: more bytes than the burst holds. A sender bursts
				 * each operation once and a receiver never restarts its ring, so
				 * this needs a peer that broke the protocol -- for example one
				 * running an older module that still re-bursts on retry -- and
				 * the byte stream then describes parts of two attempts.
				 * Completing would hand the caller a buffer assembled from
				 * both -- and because the sync
				 * below keys on exact equality, it would also hand back pages
				 * never synced for the CPU. Fail the QP loudly instead of
				 * corrupting silently. */
				sn_qp_error(d->qp, IB_WC_GENERAL_ERR);
				continue;
			}
			/* Sync the burst pages for the CPU just before the completing
			 * byte count makes the placement visible. */
			if (d->qp->zc_received + size == d->qp->zc_total) {
				struct sn_mr *m = d->qp->zc_mr;
				struct sn_mr_map *map = !m ? NULL : l->zdata_map_mr == m ?
					l->zdata_map : sn_mr_find_map(m, sn_link_nhi(l));

				if (map && !m->dmabuf)
					dma_sync_sg_for_cpu(map->dev, map->sgt->sgl,
						map->sgt->orig_nents, DMA_FROM_DEVICE);
			}
			sn_engine_zc_bytes(d->qp, size);
			/* The engine may have stopped this link meanwhile. */
			if (l->faulted || !l->zdata)
				return;
		}
	}
	if (d->qp && d->qp->zc_expect && d->qp->zc_link == l)
		sn_zdata_repost(l, d->qp);
}
void sn_data_receive(struct sn_device *d)
{
	unsigned int i;

	lockdep_assert_held(&d->lock);
	for (i = 0; i < SN_MAX_LINKS && !d->dead; i++)
		if (d->links[i])
			sn_link_data_receive(d, d->links[i]);
}
