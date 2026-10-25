// SPDX-License-Identifier: GPL-2.0-only
#include "strix_nhi.h"

/* zc_send_fault modes (sn_qp.zc_send_fault); 0 is no fault. */
#define SN_FAULT_READY_LOST	1
#define SN_FAULT_READY_LATE	2

/* ---- v4 links (docs/RAIL_GROUP.md) ----
 * A link ACCEPTS session and QP frames once it has recorded the peer's
 * incarnation nonce, and SENDS them only once the peer has also echoed ours,
 * so the first frame a peer sends after association is never dropped. An
 * incarnation never comes back: any mismatch quarantines the link, whose rings
 * stay stopped until its service is re-probed (no in-place restart). */
static bool sn_link_accepts(const struct sn_link *l)
{
	return l && l->lstate != SN_LS_QUARANTINED && l->peer_nonce &&
	       sn_link_local_ready(l);
}
static bool sn_link_up(const struct sn_link *l)
{
	/* A link marked faulted is quarantined at the next pass; nothing may
	 * pick it, nor count it as the other link that lets one go. */
	return sn_link_accepts(l) && l->peer_echoed && !l->faulted;
}
/* The first up link in slot order: stable until that link goes down. */
static struct sn_link *sn_preferred_link(struct sn_device *d)
{
	unsigned int i;

	for (i = 0; i < SN_MAX_LINKS; i++)
		if (sn_link_up(d->links[i]))
			return d->links[i];
	return NULL;
}
/* want when it is up, otherwise any up link; NULL when none is. */
static struct sn_link *sn_route(struct sn_device *d, struct sn_link *want)
{
	return sn_link_up(want) ? want : sn_preferred_link(d);
}
void sn_control_clear(struct sn_device *d)
{
	unsigned int i;

	for (i = 0; i < SN_MAX_LINKS; i++)
		if (d->links[i])
			d->links[i]->control_count = 0;
}
static void sn_session_reset(struct sn_device *d);
/* Restart the active SQ operation as a new attempt, from scratch, on another
 * link (whole-attempt failover). Its old link's rings are already stopped, so
 * nothing more of the old attempt goes out or lands. The new attempt names
 * the dead link by the receiver's nonce, so a receiver still holding it
 * quarantines it before taking the new attempt. A known down is not a retry. */
static void sn_attempt_restart(struct sn_qp *q, struct sn_link *dead)
{
	if (q->attempt >= SN_ATTEMPT_MAX) {
		sn_qp_error(q, IB_WC_RETRY_EXC_ERR);
		return;
	}
	q->attempt++;
	sn_dev(q->ib.device)->attempts_restarted++;
	q->dead_nonce = dead->peer_nonce;
	q->tx_link = NULL;			/* re-picked from the up links */
	q->zc_state = SN_ZC_NONE; q->zc_offset = 0;
	q->outgoing_sent = false; q->outgoing_offset = 0; q->rnr_wait = false;
	q->stripe_offset = q->stripe_point;
	q->zc_send_fault = 0; q->zc_ready_held = false; q->send_staged = false;
	q->retries = q->rnr_retries = 0;
	q->deadline = 0;
	q->zc_tx_moved_ns = 0; q->zc_tx_stall_noted = false;
	if (q->zc_read_armed && q->zc_link == dead) {
		/* Our READ's landing died with its ring: re-armed on the new link. */
		q->zc_expect = false; q->zc_read_armed = false;
		q->zc_mr = NULL; q->zc_address = 0; q->zc_link = NULL;
	}
	q->zc_read_staged = false; q->zc_read_reply_ready = false; q->zc_read_fault = false;
	memset(&q->read_receive, 0, sizeof(q->read_receive));
	q->read_receive.expected = q->next_sequence;
}
/* Everything bound to a link that just died. */
static void sn_link_failover(struct sn_device *d, struct sn_link *l)
{
	struct sn_qp *q = d->qp;

	if (!q)
		return;
	if (q->active && q->sq_count && q->tx_link == l)
		sn_attempt_restart(q, l);
	if (q->zc_link == l) {
		/* An inbound landing on the dead link can never fill: its ring is
		 * stopped. The sender restarts the operation as a new attempt. */
		if (q->zc_expect && !q->zc_read_armed) {
			q->zc_expect = false; q->zc_mr = NULL; q->zc_address = 0;
		}
		q->zc_link = NULL;
	}
	/* A READ response on it waits for the requester's next attempt. */
	if (q->resp_link == l) q->resp_link = NULL;
	if (q->in_link == l) q->in_link = NULL;
	/* A descriptor held behind our own READ, from that link: its sender
	 * restarts the operation on a live link, where it is taken fresh. */
	if (q->zc_held && q->zc_held_link == l) {
		q->zc_held = false;
		q->zc_held_link = NULL;
	}
}
/* Announce a dead pairing until the peer acknowledges it. A full table
 * overwrites a pending notice, round robin: the superseding attempt's dead
 * nonce and silence still reach the peer. */
static void sn_down_arm_slot(struct sn_device *d, u64 n, u64 p)
{
	struct sn_down *s = NULL;
	unsigned int i;

	for (i = 0; i < SN_DOWN_SLOTS && !s; i++)
		if (!d->downs[i].pending)
			s = &d->downs[i];
	if (!s)
		s = &d->downs[d->down_evict++ % SN_DOWN_SLOTS];
	s->n = n; s->p = p; s->next = 0; s->pending = true;
}
/* Stop using a link for good (until its service is re-probed). Its rings are
 * stopped first, so nothing more of this incarnation lands anywhere. */
static void sn_link_quarantine(struct sn_device *d, struct sn_link *l)
{
	unsigned int i;

	if (l->lstate == SN_LS_QUARANTINED)
		return;
	sn_link_stop(l);
	l->lstate = SN_LS_QUARANTINED;
	l->control_count = 0;
	d->link_quarantines++;
	/* Tell the peer on every surviving link, until it acknowledges. */
	if (l->peer_nonce)
		sn_down_arm_slot(d, l->nonce, l->peer_nonce);
	sn_link_failover(d, l);
	for (i = 0; i < SN_MAX_LINKS; i++)
		if (sn_link_accepts(d->links[i]))
			return;
	/* No link left: the session ends (requirement 4). */
	sn_session_reset(d);
}
void sn_link_detach(struct sn_device *d, struct sn_link *l)
{
	struct sn_qp *q = d->qp;
	unsigned int i;

	sn_link_quarantine(d, l);
	for (i = 0; i < SN_MAX_LINKS; i++)
		if (d->links[i] == l)
			WRITE_ONCE(d->links[i], NULL);
	/* Quarantine already failed everything over; nothing may name it now. */
	if (q) {
		if (q->tx_link == l) q->tx_link = NULL;
		if (q->in_link == l) q->in_link = NULL;
		if (q->zc_link == l) q->zc_link = NULL;
		if (q->resp_link == l) q->resp_link = NULL;
		if (q->zc_held_link == l) { q->zc_held = false; q->zc_held_link = NULL; }
	}
}
/* SN_LINK_DOWN on a link that accepts: a notice naming one of our pairings
 * (in the sender's terms: its N, its P), or the acknowledgement of ours. */
static void sn_link_receive_down(struct sn_device *d, struct sn_link *m,
				 const struct sn_header *h)
{
	struct sn_header r;
	unsigned int i;

	if (!sn_link_accepts(m) ||
	    h->sequence != d->peer_token_hi || h->ack_sequence != d->peer_token_lo)
		return;
	if (h->status == SN_LINK_ACKED) {
		for (i = 0; i < SN_DOWN_SLOTS; i++) {
			struct sn_down *s = &d->downs[i];

			if (s->pending && s->n == h->src_epoch && s->p == h->dst_epoch)
				s->pending = false;
		}
		return;
	}
	for (i = 0; i < SN_MAX_LINKS; i++) {
		struct sn_link *x = d->links[i];

		if (x && x != m && x->nonce == h->dst_epoch && x->peer_nonce == h->src_epoch)
			sn_link_quarantine(d, x);
	}
	/* Acknowledge, whether or not it named a current pairing: a stale
	 * notice must stop being resent too. */
	r = *h;
	r.status = SN_LINK_ACKED;
	r.sequence = d->token_hi; r.ack_sequence = d->token_lo;
	sn_link_send(m, &r, NULL, true);
}
static void sn_link_receive_hello(struct sn_device *d, struct sn_link *l,
				  const struct sn_header *h)
{
	if (l->lstate == SN_LS_QUARANTINED || !sn_link_local_ready(l))
		return;
	if (h->sequence == d->token_hi && h->ack_sequence == d->token_lo) {
		d->bad_frames++;	/* our own token: a loop, never a peer */
		return;
	}
	if (!d->peer_token_hi && !d->peer_token_lo) {
		d->peer_token_hi = h->sequence; d->peer_token_lo = h->ack_sequence;
	} else if (h->sequence != d->peer_token_hi || h->ack_sequence != d->peer_token_lo) {
		sn_link_quarantine(d, l);	/* another peer instance */
		return;
	}
	if (!l->peer_nonce) {
		l->peer_nonce = h->src_epoch;
		l->hello_due = true;		/* echo it at once */
	} else if (h->src_epoch != l->peer_nonce) {
		sn_link_quarantine(d, l);	/* the peer re-probed, we did not */
		return;
	}
	if (h->dst_epoch) {
		if (h->dst_epoch != l->nonce) {
			sn_link_quarantine(d, l);	/* it paired with another of us */
			return;
		}
		l->peer_echoed = true;
	}
	l->peer_zdata = !!(h->total & SN_CAP_ZDATA);
	l->last_rx_ns = ktime_get_ns();
}
/* Another link than l is up. */
static bool sn_other_link_up(struct sn_device *d, const struct sn_link *l)
{
	unsigned int i;

	for (i = 0; i < SN_MAX_LINKS; i++)
		if (d->links[i] != l && sn_link_up(d->links[i]))
			return true;
	return false;
}
/* The peer took a control frame on another up link since l's TX last moved:
 * l's stall is l's own. A stalled peer poller stalls every link at once, and
 * then no link qualifies. Every up link sends a LINK_HELLO each
 * SN_LINK_HELLO_NS, so a healthy one always has something to complete. */
static bool sn_other_link_took(struct sn_device *d, const struct sn_link *l)
{
	unsigned int i;

	for (i = 0; i < SN_MAX_LINKS; i++) {
		struct sn_link *x = d->links[i];

		if (x != l && sn_link_up(x) && x->tx_done_ns > l->tx_moved_ns)
			return true;
	}
	return false;
}
/* LINK_HELLO every SN_LINK_HELLO_NS, and at once when the recorded peer
 * nonce changes. Not activity: an idle pair must go quiet. */
static void sn_link_progress(struct sn_device *d, struct sn_link *l, u64 now)
{
	struct sn_header h = {0};

	if (l->lstate == SN_LS_QUARANTINED || !sn_link_local_ready(l))
		return;
	/* Silence: no frame of this pairing for SN_LINK_SILENCE_NS of local
	 * running time; or control frames queued SN_LINK_TX_STALL_NS with none
	 * completing, so the peer takes nothing on this link. Never the last up
	 * link: the QP's own retry budget handles a dead last link, and one
	 * stall (local, or the peer's on every link at once) must not take every
	 * link down. */
	if (sn_link_up(l) && sn_other_link_up(d, l)) {
		/* Both clocks may be newer than now: frames this pass already
		 * sent or received stamp them. */
		if (now >= l->last_rx_ns + SN_LINK_SILENCE_NS) {
			d->link_silences++;
			sn_link_quarantine(d, l);
			return;
		}
		/* sn_link_tx_queued() reaps, which may move the clock. */
		if (now >= l->tx_moved_ns + SN_LINK_TX_STALL_NS && sn_link_tx_queued(l) &&
		    now >= l->tx_moved_ns + SN_LINK_TX_STALL_NS && sn_other_link_took(d, l)) {
			d->link_tx_stalls++;
			sn_link_quarantine(d, l);
			return;
		}
	}
	if (!l->hello_due && now < l->next_link_hello)
		return;
	h.opcode = SN_LINK_HELLO;
	h.sequence = d->token_hi; h.ack_sequence = d->token_lo;
	h.src_epoch = l->nonce; h.dst_epoch = l->peer_nonce; h.total = d->caps;
	if (!sn_link_send(l, &h, NULL, true)) {
		l->hello_due = false;
		l->next_link_hello = now + SN_LINK_HELLO_NS;
	}
}

/* Session handshake is wire-carried over the native rings. Static discovery
 * uses only immediate service properties (rxhop); epochs/generations in the
 * frames themselves reject stale sessions. HELLO/HELLO_ACK establish the
 * reciprocal readiness echoes; BIND/BIND_ACK pair the QP exactly like the
 * retired property snapshot did, with the generation echo rejecting stale
 * pairings. Handshake frames are best-effort: timers retransmit them. */
static void sn_session_reset(struct sn_device *d)
{
	struct sn_qp *q = d->qp;

	d->ready.peer_epoch = 0;
	d->ready.peer_ready = 0;
	d->ready.local_echo = 0;
	d->ready.peer_echo = 0;
	d->peer_zc = false;
	sn_control_clear(d);
	if (q && q->bound) sn_qp_error(q, IB_WC_GENERAL_ERR);
}
static void sn_control_queue(struct sn_link *l, const struct sn_header *h)
{
	unsigned int i;

	/* One pending entry per handshake opcode; a newer echo REPLACES a stale
	 * one. ACKs keep their identity coalescing in sn_ack(). Overflow just
	 * drops: timers retry. Each link has its own queue (v4). */
	if (!l) return;
	for (i = 0; i < l->control_count; i++) {
		struct sn_header *old = &l->control[(l->control_head + i) % SN_CONTROL_SLOTS];
		if (old->opcode == h->opcode) { *old = *h; return; }
	}
	if (l->control_count == SN_CONTROL_SLOTS) return;
	l->control[(l->control_head + l->control_count++) % SN_CONTROL_SLOTS] = *h;
}
static void sn_receive_hello(struct sn_device *d, struct sn_link *l, const struct sn_header *h)
{
	struct sn_header r = {0};

	if (!sn_local_ready(&d->ready) || !sn_link_accepts(l)) return;
	if (d->ready.peer_epoch && d->ready.peer_epoch != h->src_epoch)
		sn_session_reset(d);
	d->ready.peer_epoch = h->src_epoch;
	d->ready.local_echo = h->src_epoch;
	d->peer_zc = !!(h->total & SN_CAP_ZDATA);
	r.opcode = SN_HELLO_ACK; r.src_epoch = d->ready.local_epoch;
	r.dst_epoch = h->src_epoch; r.total = d->caps;
	sn_control_queue(l, &r);
}
static void sn_receive_hello_ack(struct sn_device *d, struct sn_link *l, const struct sn_header *h)
{
	struct sn_header r = {0};

	if (!sn_local_ready(&d->ready) || !sn_link_accepts(l)) return;
	if (h->dst_epoch != d->ready.local_epoch) return;
	/* A valid echo proves the peer's current epoch. Adopt it and refresh our
	 * own echo so a session where only one side reset still converges. */
	if (d->ready.peer_epoch != h->src_epoch) {
		if (d->ready.peer_epoch && d->ready.peer_echo) sn_session_reset(d);
		d->ready.peer_epoch = h->src_epoch;
	}
	d->peer_zc = !!(h->total & SN_CAP_ZDATA);
	if (d->ready.local_echo != h->src_epoch) {
		d->ready.local_echo = h->src_epoch;
		r.opcode = SN_HELLO_ACK; r.src_epoch = d->ready.local_epoch;
		r.dst_epoch = h->src_epoch; r.total = d->caps;
		sn_control_queue(l, &r);
	}
	d->ready.peer_echo = d->ready.local_epoch;
	d->ready.peer_ready = 1;
}
/* A QP takes part in a session from RTR: it can respond there -- ACKs, READ
 * responses, placement -- and only starting SQ work needs RTS (post_send). */
static bool sn_qp_responds(const struct sn_qp *q)
{
	return q->attr.qp_state == IB_QPS_RTR || q->attr.qp_state == IB_QPS_RTS;
}
/* A responder times its own recovery -- the READ_ACK wait, the READ probe and
 * the staged reply re-send -- with the QP's ACK timeout and retry budget. Those
 * arrive with RTS, so a QP still in RTR, a responder only, uses the timeout of
 * every client here (14: 67 ms) and the most retries. */
static u64 sn_response_timeout_ns(const struct sn_qp *q)
{
	return sn_ack_timeout_ns(q->attr.qp_state == IB_QPS_RTS ? q->attr.timeout : 14);
}
static unsigned int sn_response_retry_cnt(const struct sn_qp *q)
{
	return q->attr.qp_state == IB_QPS_RTS ? q->attr.retry_cnt : 7;
}
/* The BIND/BIND_ACK flag word for this QP's state. */
static u32 sn_bind_flags(const struct sn_qp *q)
{
	return q->attr.qp_state == IB_QPS_RTR ? SN_BIND_RTR : 0;
}
static void sn_receive_bind(struct sn_device *d, struct sn_link *l, const struct sn_header *h, bool ack)
{
	struct sn_qp *q = d->qp;
	struct sn_header r = {0};

	if (!q || q->destroying || !sn_qp_responds(q) ||
	    !sn_ready(&d->ready)) return;
	if (h->src_epoch != d->ready.peer_epoch ||
	    h->dst_epoch != d->ready.local_epoch) return;
	/* Cross-check the pairing exactly like the retired property snapshot.
	 * A side still in RTR has no SQ PSN yet, so only the direction a sender
	 * in RTS will use is checked: its SQ PSN against the responder's RQ PSN. */
	if (h->dst_qpn != q->ib.qp_num || h->src_qpn != q->attr.dest_qp_num ||
	    (!(h->total & SN_BIND_RTR) && h->sequence != q->attr.rq_psn) ||
	    (q->attr.qp_state == IB_QPS_RTS && h->ack_sequence != q->attr.sq_psn))
		return;
	if (q->bound && q->binding.peer_generation != h->src_generation) {
		/* The peer recreated its QP; never silently re-pair. */
		sn_control_clear(d);
		sn_qp_error(q, IB_WC_GENERAL_ERR);
		return;
	}
	if (ack) {
		/* Only an echo of our current generation may complete the pair. */
		if (h->dst_generation != q->binding.local_generation) return;
	} else {
		r.opcode = SN_BIND_ACK; r.src_qpn = q->ib.qp_num;
		r.dst_qpn = q->attr.dest_qp_num;
		r.src_generation = q->binding.local_generation;
		r.dst_generation = h->src_generation;
		r.src_epoch = d->ready.local_epoch; r.dst_epoch = h->src_epoch;
		r.sequence = q->attr.sq_psn; r.ack_sequence = q->attr.rq_psn;
		r.total = sn_bind_flags(q);
		sn_control_queue(l, &r);
	}
	if (!q->bound) {
		q->binding.local_epoch = d->ready.local_epoch;
		q->binding.peer_epoch = d->ready.peer_epoch;
		q->binding.peer_generation = h->src_generation;
		q->binding.peer_qpn = h->src_qpn;
		q->bound = true;
	}
}

static struct sn_header sn_out_header(struct sn_qp *q, u32 opcode)
{
	struct sn_header h = {0};

	h.opcode = opcode;
	h.src_qpn = q->binding.local_qpn; h.dst_qpn = q->binding.peer_qpn;
	h.src_generation = q->binding.local_generation; h.dst_generation = q->binding.peer_generation;
	h.src_epoch = q->binding.local_epoch; h.dst_epoch = q->binding.peer_epoch;
	return h;
}
/* Large SENDs, WRITEs and READs go header-less on the data ring when the peer
 * advertised SN_CAP_ZDATA; everything else uses the staged control-ring path.
 * A header-less frame never spans a page, so the local source must be frame
 * aligned; a WRITE must also name a frame-aligned remote destination, because
 * the responder posts that MR's pages directly, and a READ a frame-aligned
 * remote source, because the responder bursts from it directly. An unaligned
 * WRITE or READ stays on the staged path rather than being rejected. */
static bool sn_zc_eligible(struct sn_device *d, struct sn_wqe *w)
{
	/* One read: the parameter is writable at runtime. */
	u32 threshold = w->opcode == SN_READ ? SN_ZC_THRESHOLD :
			min_t(u32, READ_ONCE(sn_zc_threshold), SN_MESSAGE);

	if (!d->zdata || !d->peer_zc || w->length <= threshold ||
	    (w->address & (SN_FRAME - 1)))
		return false;
	if (w->opcode == SN_SEND)
		return true;
	/* READ honours the zc_read kill-switch, latched into d->zc_read when the data
	 * plane comes up (default on). The local address checked
	 * above is the landing zone the requester arms itself; the remote address is the
	 * source the responder bursts from, so it must be frame aligned for the same
	 * reason a WRITE's destination must be. */
	if (w->opcode == SN_READ)
		return d->zc_read && !(w->remote_address & (SN_FRAME - 1));
	/* WRITE honours the zc_write kill-switch, latched into d->zc_write when the
	 * data plane comes up. A replayed SEND is harmless because it lands in a
	 * receive WQE the peer already consumed; a replayed WRITE lands in live user
	 * memory, so the retry path waits for the data TX ring to drain before
	 * restarting a burst and an overshooting byte count fails the QP. With those
	 * two guards the placement is verified byte-for-byte on hardware. */
	return sn_write_opcode(w->opcode) && d->zc_write &&
	       !(w->remote_address & (SN_FRAME - 1));
}
/* An RDMA WRITE with immediate consumed the head receive WQE: complete it with
 * the immediate and the written length. It never carries data of its own, so
 * a receive posted with no scatter entry is enough. */
static int sn_complete_imm(struct sn_qp *q, const struct sn_header *h)
{
	struct sn_wqe *w = &q->rq[q->rq_head];
	int ret;

	w->opcode = SN_WRITE_IMM; w->imm = h->imm;
	ret = sn_complete(q, w, true, IB_WC_SUCCESS, h->total);
	sn_mr_put(w->mr); w->mr = NULL;
	q->rq_head = (q->rq_head + 1) % SN_QUEUE_DEPTH; q->rq_count--;
	return ret;
}
/* Where a zero-copy SEND or WRITE splits when striped (stripe_percent): the
 * last stripe_percent of it goes framed on the control ring, from a frame
 * boundary. 0 means not striped -- READs, GPU memory without a CPU mapping,
 * and splits that would leave either ring nothing. */
static u32 sn_stripe_point(const struct sn_wqe *w)
{
	unsigned int percent = READ_ONCE(sn_stripe_percent);
	u32 point;

	if (!percent || percent >= 100 || w->opcode == SN_READ ||
	    !sn_mr_cpu(w->mr, w->address))
		return 0;
	point = (u32)((u64)w->length * (100 - percent) / 100) & ~(SN_FRAME - 1);
	return point < w->length ? point : 0;
}
/* Queue the framed part of a striped operation on the control ring, straight
 * from the MR, at most stripe_inflight frames deep. 0 when all of it is queued
 * (or the operation is not striped), -EAGAIN when it has to wait. */
static int sn_stripe_send(struct sn_device *d, struct sn_qp *q)
{
	struct sn_wqe *w = &q->sq[q->sq_head];
	unsigned int inflight = READ_ONCE(sn_stripe_inflight);
	struct sn_header h;
	int ret;

	if (!q->stripe_point)
		return 0;
	if (!inflight)
		inflight = 1;
	while (q->stripe_offset < w->length) {
		const void *src;

		if (sn_link_tx_queued(q->tx_link) >= inflight)
			return -EAGAIN;
		src = sn_mr_cpu(w->mr, w->address + q->stripe_offset);
		if (!src)
			return -EFAULT;
		h = sn_out_header(q, SN_STRIPE);
		h.sequence = q->next_sequence; h.total = w->length;
		h.ack_sequence = q->attempt;
		h.offset = q->stripe_offset;
		h.length = min_t(u32, w->length - q->stripe_offset, SN_PAYLOAD);
		ret = sn_link_send(q->tx_link, &h, src, false);
		if (ret)
			return ret;
		q->stripe_offset += h.length;
		d->stripe_tx_bytes += h.length;
	}
	return 0;
}
/* Returns nonzero after a full control queue failed the QP; the flush has
 * already retired every SQ/RQ WQE, so callers must not touch them again. */
static int sn_ack(struct sn_qp *q, u32 opcode, u64 sequence, u32 status, u64 attempt)
{
	struct sn_device *d = sn_dev(q->ib.device);
	struct sn_header h = sn_out_header(q, opcode);
	struct sn_link *l;
	unsigned int i;

	if (opcode == SN_ACK || opcode == SN_READ_ACK) {
		/* ack_drop: lose every Nth ACK/READ_ACK as if on the wire. One read:
		 * the parameter is writable at runtime. */
		unsigned int every = READ_ONCE(sn_ack_drop);

		if (every && !(++d->ack_seen % every)) {
			d->ack_dropped++;
			return 0;
		}
	}
	h.ack_sequence = sequence; h.status = status;
	/* v4: READY and ACK echo the attempt they answer; READ_ACK has none. */
	if (opcode != SN_READ_ACK) h.offset = (u32)attempt;
	/* A reply follows the request it answers: the inbound operation's
	 * arrival link, or for READ_ACK our READ attempt's link. With no link
	 * up the session is ending; the peer's retransmit asks again. */
	l = sn_route(d, opcode == SN_READ_ACK ? q->tx_link : q->in_link);
	if (!l) return 0;
	for (i = 0; i < l->control_count; i++) {
		struct sn_header *old = &l->control[(l->control_head + i) % SN_CONTROL_SLOTS];
		if (old->opcode == opcode && old->ack_sequence == sequence) {
			*old = h;
			return 0;
		}
	}
	if (l->control_count == SN_CONTROL_SLOTS) {
		sn_qp_error(q, IB_WC_GENERAL_ERR);
		return -ENOSPC;
	}
	l->control[(l->control_head + l->control_count++) % SN_CONTROL_SLOTS] = h;
	return 0;
}
void sn_engine_reset(struct sn_qp *q)
{
	sn_mr_put(q->remote_mr); q->remote_mr = NULL;
	q->active = q->response_active = q->outgoing_sent = q->response_sent = false;
	q->have_last_read = q->rnr_wait = q->credit_sent = false;
	q->zc_state = SN_ZC_NONE; q->zc_offset = 0;
	q->zc_expect = false; q->zc_total = q->zc_received = 0;
	q->zc_mr = NULL; q->zc_address = 0;
	q->zc_read_armed = false; q->zc_held = false; q->zc_held_link = NULL;
	q->zc_read_staged = false; q->response_fallback = false;
	q->zc_read_reply_ready = false;
	q->zc_send_fault = 0; q->zc_ready_held = false; q->send_staged = false;
	q->zc_tx_moved_ns = q->zc_rx_moved_ns = 0;
	q->zc_tx_stall_noted = q->zc_rx_stall_noted = false;
	q->stripe_point = q->stripe_offset = 0; q->attempt = 0;
	q->tx_link = q->zc_link = q->resp_link = NULL;
	q->rx_stripe_point = q->rx_stripe_received = 0;
	q->rx_stripe_mr = NULL; q->rx_stripe_address = 0; q->rx_zc_landed = false;
	memset(&q->receive, 0, sizeof(q->receive));
	memset(&q->read_receive, 0, sizeof(q->read_receive));
	/* Reclaim the data rings so this aborted burst cannot leave posted RX
	 * buffers or stale TX payload behind to deadlock later bursts. */
	sn_data_abort(sn_dev(q->ib.device));
}
static void sn_send_complete(struct sn_qp *q)
{
	struct sn_wqe *w = &q->sq[q->sq_head];
	int ret;

	if (WARN_ON_ONCE(!q->sq_count || q->attr.qp_state != IB_QPS_RTS))
		return;
	ret = sn_complete(q, w, false, IB_WC_SUCCESS, w->opcode == SN_READ ? w->length : 0);
	sn_mr_put(w->mr); w->mr = NULL;
	q->sq_head = (q->sq_head + 1) % SN_QUEUE_DEPTH; q->sq_count--;
	q->next_sequence++;
	q->active = q->outgoing_sent = q->rnr_wait = false;
	q->zc_state = SN_ZC_NONE; q->zc_offset = 0;
	q->zc_tx_moved_ns = 0; q->zc_tx_stall_noted = false;
	q->stripe_point = q->stripe_offset = 0;
	q->tx_link = NULL;
	q->progress_deadline = ktime_get_ns() + 30000000000ULL;
	if (ret) sn_qp_error(q, IB_WC_GENERAL_ERR);
}
/* True while a zero-copy READ response owns the data TX ring: from the moment
 * the request is accepted until the READ_ACK, or the next operation that
 * implicitly acknowledges it, releases the retained source MR. */
static bool sn_response_zc(const struct sn_qp *q)
{
	return q->response_active && q->read_request.opcode == SN_ZC_READ;
}
/* May a zero-copy response burst start queueing now? Never while an SQ burst is
 * still queueing and never on top of frames still queued: the peer's inbound
 * byte stream is header-less, so two bursts interleaved there could not be
 * separated, and frames from a superseded attempt cannot be recalled. This is
 * the guard zero-copy WRITE needed retrofitted; a response starts behind it. */
static bool sn_response_may_burst(struct sn_qp *q)
{
	return q->zc_state != SN_ZC_SENDING && sn_data_tx_drained(q->resp_link);
}
/* Release the source MR a zero-copy READ response retains. The staged path
 * snapshots into read_snapshot and drops the reference at once; the zero-copy
 * path bursts from the MR itself, so it is held until the READ_ACK proves the
 * peer stopped reading it. Both the ACK and the next operation release it, since
 * a serial peer's next operation implicitly acknowledges the previous response. */
static void sn_response_release(struct sn_qp *q)
{
	if (q->read_request.opcode == SN_ZC_READ) {
		sn_mr_put(q->remote_mr);
		q->remote_mr = NULL;
	}
}
/* The receiver refused this zero-copy SEND (SN_STAGED): its receive buffer is not
 * frame aligned. Resend the same operation, same sequence, on the staged path.
 * Only a SEND still waiting for ZC_READY can be redirected -- nothing has been
 * burst -- so a repeated or late refusal is ignored. */
static void sn_zc_send_fallback(struct sn_qp *q)
{
	struct sn_wqe *w = &q->sq[q->sq_head];

	if (w->opcode != SN_SEND || q->send_staged || q->zc_state != SN_ZC_WAIT)
		return;
	/* Only a receive of at most SN_MESSAGE may be unaligned (post_recv), so a
	 * conforming peer never refuses a larger SEND. */
	if (w->length > SN_MESSAGE) {
		sn_qp_error(q, IB_WC_REM_INV_REQ_ERR); return;
	}
	if (sn_mr_copy(w->mr, w->address, q->outgoing, w->length, false)) {
		sn_qp_error(q, IB_WC_LOC_PROT_ERR); return;
	}
	q->send_staged = true;
	q->stripe_point = q->stripe_offset = 0;
	sn_dev(q->ib.device)->zc_send_fallback++;
	q->zc_state = SN_ZC_NONE;
	q->outgoing_sent = false; q->outgoing_offset = 0;
}
/* The peer is asking whether this host completed the READ with this serial:
 * a zero-copy READ response is never re-burst, so a lost READ_ACK can only be
 * recovered while the connection is idle by answering this. Sequences are
 * monotonic, so answer for any READ at or before the last one completed and
 * stay silent for anything newer -- an unanswered probe is bounded by the
 * responder's own retry budget, and the next operation acknowledges the
 * previous READ implicitly. */
static void sn_receive_read_probe(struct sn_qp *q, const struct sn_header *h)
{
	if (!q->have_last_read || h->sequence > q->last_read)
		return;
	sn_ack(q, SN_READ_ACK, h->sequence, SN_OK, 0);
}
static void sn_receive_ack(struct sn_qp *q, const struct sn_header *h)
{
	if (h->opcode == SN_READ_ACK) {
		if (q->response_active && h->ack_sequence == q->read_request.sequence) {
			q->response_active = false;
			sn_response_release(q);
		}
		return;
	}
	if (!q->active || !q->sq_count || h->ack_sequence != q->next_sequence)
		return;
	/* RNR and STAGED steer this attempt; one answering another is stale. */
	if ((h->status == SN_RNR || h->status == SN_STAGED) && h->offset != q->attempt)
		return;
	if (h->status == SN_RNR) {
		u32 opcode = q->sq[q->sq_head].opcode;

		if ((opcode != SN_SEND && opcode != SN_WRITE_IMM) || q->rnr_wait) return;
		if (!sn_rnr_retry_take(&q->rnr_retries, q->attr.rnr_retry)) {
			sn_qp_error(q, IB_WC_RNR_RETRY_EXC_ERR); return;
		}
		q->rnr_wait = true;
		q->outgoing_sent = true;
		q->deadline = ktime_get_ns() + sn_rnr_timeout_ns(q->attr.min_rnr_timer);
	} else if (h->status == SN_STAGED) {
		sn_zc_send_fallback(q);
	} else if (h->status != SN_OK) {
		sn_qp_error(q, h->status == SN_ACCESS ? IB_WC_REM_ACCESS_ERR : IB_WC_REM_INV_REQ_ERR);
	} else if (q->sq[q->sq_head].opcode != SN_READ) {
		sn_send_complete(q);
	}
}
/* Complete the active READ from its fully assembled staged reply. A zero-copy
 * READ that fell back gets here only once its landing zone has also filled: the
 * zone is then disarmed with every posted data RX buffer consumed, so nothing is
 * left to reclaim. The data RX ring is never restarted here. Hardware round nine
 * showed that a one-sided restart starves the peer's data TX of E2E credits: its
 * next burst sits in the TX ring against posted RX buffers and is never sent, so
 * the next zero-copy READ fails. */
static void sn_read_reply_finish(struct sn_qp *q)
{
	struct sn_wqe *w = &q->sq[q->sq_head];

	if (sn_mr_copy(w->mr, w->address, q->read_incoming, w->length, true)) {
		sn_qp_error(q, IB_WC_LOC_PROT_ERR); return;
	}
	if (q->zc_read_armed) {
		q->zc_expect = false; q->zc_read_armed = false; q->zc_read_staged = false;
		q->zc_mr = NULL; q->zc_address = 0;
	}
	q->zc_read_reply_ready = false;
	sn_dev(q->ib.device)->read_bytes += w->length;
	q->last_read = q->next_sequence; q->last_read_length = w->length;
	q->have_last_read = true;
	if (sn_ack(q, SN_READ_ACK, q->next_sequence, SN_OK, 0)) return;
	sn_send_complete(q);
}
static void sn_receive_read_reply(struct sn_qp *q, const struct sn_header *h, const u8 *payload)
{
	struct sn_wqe *w;
	enum sn_fragment_result result;

	if (q->have_last_read && h->sequence == q->last_read && h->total == q->last_read_length) {
		sn_ack(q, SN_READ_ACK, h->sequence, SN_OK, 0);
		return;
	}
	if (!q->active || !q->sq_count || h->sequence != q->next_sequence ||
	    h->ack_sequence != q->attempt) return;
	w = &q->sq[q->sq_head];
	if (w->opcode != SN_READ || h->total != w->length) {
		sn_qp_error(q, IB_WC_REM_INV_REQ_ERR); return;
	}
	result = sn_fragment(&q->read_receive, h);
	if (result == SN_FRAGMENT_INVALID) {
		sn_qp_error(q, IB_WC_REM_INV_REQ_ERR); return;
	}
	if (result != SN_FRAGMENT_START && result != SN_FRAGMENT_APPEND) return;
	memcpy(q->read_incoming + h->offset, payload, h->length);
	sn_fragment_commit(&q->read_receive, h);
	if (q->read_receive.received != h->total) return;
	if (q->zc_read_armed && q->zc_received < q->zc_total) {
		/* The staged reply of a zero-copy READ that fell back is complete, but its
		 * abandoned burst has not finished landing. The responder posts that burst
		 * in full and drains it before serving this reply, so the rest is already on
		 * its way; sn_engine_zc_bytes() finishes the READ when the last byte lands. */
		q->zc_read_reply_ready = true;
		return;
	}
	sn_read_reply_finish(q);
}
static void sn_request_error(struct sn_qp *q, const struct sn_header *h, u32 status)
{
	/* Retain the rejection, just like placement, so retry cannot change it. */
	if (!q->receive.active) sn_fragment_commit(&q->receive, h);
	sn_operation_commit(&q->receive, status);
	sn_ack(q, SN_ACK, h->sequence, status, h->ack_sequence);
	sn_mr_put(q->remote_mr); q->remote_mr = NULL;
}
/* A duplicate READ request means the requester never saw the response, so burst
 * it again -- exactly what the staged path does for a duplicate SN_READ. Unlike
 * the staged path this re-reads the live source MR instead of a snapshot, so a
 * retry may observe newer data: RC guarantees per-operation consistency, not a
 * snapshot held across retransmits. The MR is retained until the ACK, so it only
 * needs re-resolving when an ACK crossed this retransmit. */
/* Serve a zero-copy READ through the staged path instead: snapshot the source
 * MR, drop the retained reference exactly as the staged path always does, and
 * re-arm the response as SN_READ. The staged reply regains the snapshot
 * guarantee for any further retries. */
static int sn_response_to_staged(struct sn_device *d, struct sn_qp *q)
{
	const struct sn_header *r = &q->read_request;
	int ret;

	if (!q->remote_mr)
		q->remote_mr = sn_mr_get(q, r->rkey, r->address, r->total,
					 IB_ACCESS_REMOTE_READ);
	if (!q->remote_mr)
		return -EFAULT;
	ret = sn_mr_copy(q->remote_mr, r->address, q->read_snapshot, r->total, false);
	sn_mr_put(q->remote_mr); q->remote_mr = NULL;
	if (ret)
		return ret;
	q->read_request.opcode = SN_READ;
	q->response_fallback = false;
	q->response_active = true; q->response_sent = false;
	q->response_offset = q->response_retries = 0;
	q->response_deadline = ktime_get_ns() + 30000000000ULL;
	d->zc_read_fallback_served++;
	return 0;
}
static void sn_read_response_rearm(struct sn_device *d, struct sn_qp *q,
				  const struct sn_header *h)
{
	if (!q->remote_mr)
		q->remote_mr = sn_mr_get(q, h->rkey, h->address, h->total,
					   IB_ACCESS_REMOTE_READ);
	if (!q->remote_mr) {
		/* The source is gone. Reachable only when an ACK already completed the
		 * operation, so the requester is not waiting for a burst. */
		sn_ack(q, SN_ACK, h->sequence, SN_OK, h->ack_sequence);
		return;
	}
	/* A duplicate descriptor means the requester timed out and reset its landing
	 * zone. Whether this side owes a fresh burst depends on whether the previous
	 * response has actually left the ring:
	 *
	 *  - Frames still queued: leave the response alone. The requester zeroed
	 *    zc_received when it retransmitted, so those frames are counted from zero
	 *    and complete the message. Re-bursting as well would put two full messages
	 *    into one landing zone and overshoot it -- and the requester cannot guard
	 *    against that itself, because the frames sit in OUR ring and it has no
	 *    visibility into it. This is the READ-side analogue of the WRITE replay
	 *    race with the roles reversed, which is why the WRITE drain barrier did not
	 *    cover it.
	 *  - Ring drained: the frames were delivered and the READ_ACK was lost, so the
	 *    requester is waiting for data that will never arrive. Re-burst from zero.
	 */
	/* A superseding attempt whose predecessor's response link died (v4):
	 * nothing of the old burst can still go out, so answer the new one. */
	if (h->ack_sequence > q->read_request.ack_sequence && !sn_link_accepts(q->resp_link)) {
		q->read_request.ack_sequence = h->ack_sequence;
		q->read_request.opcode = SN_ZC_READ;
		q->response_fallback = false;
		q->resp_link = q->in_link;
		q->response_active = true; q->response_sent = false;
		q->response_offset = q->response_retries = 0;
		q->response_deadline = ktime_get_ns() + 30000000000ULL;
		d->zc_read_rearm++;
		return;
	}
	if (!q->response_active || (q->response_sent && sn_data_tx_drained(q->resp_link))) {
		d->zc_read_rearm++;
		q->resp_link = q->in_link;	/* reply on the link the request arrived on */
		q->response_active = true; q->response_sent = false;
		q->response_offset = 0;
		q->response_deadline = ktime_get_ns() + 30000000000ULL;
	} else {
		/* Split so a captured failure says WHERE the response is stuck:
		 * still being posted (the burst itself cannot get onto the data TX
		 * ring), or fully posted but the ring never drains (the NHI cannot
		 * transmit what is queued -- e.g. the peer has no RX buffer posted). */
		d->zc_read_dup_inflight++;
		if (!q->response_sent) d->zc_read_dup_posting++;
		else d->zc_read_dup_undrained++;
	}
}
/* Receiver: a zero-copy burst descriptor arrived on the control ring. The
 * payload of an SN_ZC_SEND lands header-less in the matched receive WQE's MR and
 * an SN_ZC_WRITE's in the requester-addressed remote MR; only accounting happens
 * here. An SN_ZC_READ is the reverse direction: it names a source MR this side
 * bursts from, so it commits at once and answers like a staged SN_READ. */
static void sn_receive_zc(struct sn_qp *q, const struct sn_header *h)
{
	struct sn_device *d = sn_dev(q->ib.device);
	u64 target_address = 0;
	struct sn_mr *target = NULL;
	struct sn_wqe *w;

	if (q->receive.have_replay && h->sequence == q->receive.replay.sequence) {
		if (!sn_same_operation(&q->receive.replay, h)) {
			sn_ack(q, SN_ACK, h->sequence, SN_PROTOCOL, h->ack_sequence);
			sn_qp_error(q, IB_WC_REM_INV_REQ_ERR); return;
		}
		if (h->opcode == SN_ZC_READ && q->receive.replay_status == SN_OK) {
			sn_read_response_rearm(d, q, h);
			return;
		}
		sn_ack(q, SN_ACK, h->sequence, q->receive.replay_status, h->ack_sequence);
		return;
	}
	if (h->sequence != q->receive.expected) {
		/* A silent drop: no ACK, no error. Stale sequences are benign late
		 * retransmits; an AHEAD sequence means this side lost track of a commit
		 * and will ignore every retransmit of that descriptor until the requester
		 * exhausts its retries. Count both so the two are distinguishable. */
		if (h->sequence > q->receive.expected) d->zc_seq_ahead++;
		else d->zc_seq_stale++;
		return;
	}
	if (q->receive.active && h->ack_sequence != q->receive.operation.ack_sequence) {
		if (h->ack_sequence < q->receive.operation.ack_sequence)
			return;		/* an earlier attempt: stale (v4) */
		/* A superseding attempt. Its predecessor's landing died with its
		 * link (quarantined above); one still live would be a sender that
		 * abandoned an attempt on a working link -- a violation. */
		if (q->zc_expect && !q->zc_read_armed) {
			sn_ack(q, SN_ACK, h->sequence, SN_PROTOCOL, h->ack_sequence);
			sn_qp_error(q, IB_WC_REM_INV_REQ_ERR); return;
		}
		if (q->receive.operation.opcode == SN_ZC_WRITE ||
		    q->receive.operation.opcode == SN_ZC_WRITE_IMM) {
			sn_mr_put(q->remote_mr); q->remote_mr = NULL;
		}
		q->receive.active = 0; q->receive.received = 0;
		q->rx_stripe_point = q->rx_stripe_received = 0;
		q->rx_stripe_mr = NULL; q->rx_zc_landed = false; q->zc_link = NULL;
		d->attempts_superseded++;
		/* ... and accepted below as a fresh one. */
	}
	if (q->receive.active) {
		/* Duplicate descriptor for the receive in progress: the sender's
		 * ZC_READY was lost or late, or it is probing for an ACK. Never restart
		 * the data RX ring here -- a one-sided restart starves the sender's data
		 * TX of E2E credits, so its burst is never sent (hardware round eleven).
		 * Nothing needs restarting: a sender bursts each operation exactly once,
		 * and only after a ZC_READY that found it waiting. With nothing landed
		 * the posted landing zone is still exactly right for that burst, so
		 * answer ZC_READY again; once bytes are landing the burst is live and
		 * completes on its own, and the ACK goes out when it does. */
		if (!sn_same_operation(&q->receive.operation, h) ||
		    h->offset != q->rx_stripe_point || (!q->zc_expect && !q->rx_zc_landed)) {
			sn_ack(q, SN_ACK, h->sequence, SN_PROTOCOL, h->ack_sequence);
			sn_qp_error(q, IB_WC_REM_INV_REQ_ERR); return;
		}
		d->zc_desc_dup++;
		/* A striped operation whose burst has landed is only waiting for
		 * framed bytes still on the control ring; its ACK follows them. */
		if (q->zc_expect && !q->zc_received)
			sn_ack(q, SN_ZC_READY, h->sequence, 0, h->ack_sequence);
		return;
	}
	if (q->zc_expect && h->opcode != SN_ZC_READ) {
		/* Only one INBOUND burst at a time: the data RX landing zone is owned by
		 * the response to our own zero-copy READ, and header-less frames from two
		 * bursts could not be told apart there. Hold the request and let
		 * sn_engine_progress re-drive it the moment the response lands; the peer's
		 * own descriptor retransmit is the backstop.
		 *
		 * SN_ZC_READ is exempt and must be: answering it bursts OUT on the data TX
		 * ring and lands nothing inbound, so it does not contend for the landing
		 * zone at all. The TX ring already serialises a response burst against our
		 * own SQ burst (see the SN_ZC_SENDING case). Holding a READ request here
		 * deadlocks simultaneous bidirectional READ -- each side arms its landing
		 * zone for its own response, then holds the peer's request until that
		 * response lands, and neither ever answers. Observed on hardware as
		 * IBV_WC_RETRY_EXC_ERR on iteration 1 with zc_bursts 0 on both hosts:
		 * descriptors exchanged, no response, no bad_frames. */
		q->zc_held = true; q->zc_held_header = *h; q->zc_held_link = q->in_link;
		return;
	}
	/* A new operation implicitly acknowledges the previous READ response, so a
	 * source MR retained for a zero-copy response is released here as well as on
	 * the READ_ACK -- before anything below reassigns q->remote_mr. */
	sn_response_release(q);
	if (h->opcode == SN_ZC_READ) {
		/* Zero-copy READ: commit at once and answer with a burst from the named
		 * source MR, so unlike the staged path the reference is retained until
		 * the READ_ACK. max_dest_rd_atomic and REMOTE_READ are enforced exactly
		 * as for a staged SN_READ; frame alignment is the requester's job
		 * (sn_zc_eligible) and is refused here so a non-conforming peer cannot
		 * make us burst unaligned frames. */
		if (!(q->attr.qp_access_flags & IB_ACCESS_REMOTE_READ) ||
		    !q->attr.max_dest_rd_atomic ||
		    (h->address & (SN_FRAME - 1))) {
			sn_request_error(q, h, SN_ACCESS); return;
		}
		q->remote_mr = sn_mr_get(q, h->rkey, h->address, h->total,
					 IB_ACCESS_REMOTE_READ);
		if (!q->remote_mr) { sn_request_error(q, h, SN_ACCESS); return; }
		q->read_request = *h; q->resp_link = q->in_link;
		q->response_active = true; q->response_sent = false;
		q->response_offset = q->response_retries = 0;
		q->response_deadline = ktime_get_ns() + 30000000000ULL;
		sn_fragment_commit(&q->receive, h);
		sn_operation_commit(&q->receive, SN_OK);
		return;
	}
	if (h->opcode == SN_ZC_WRITE || h->opcode == SN_ZC_WRITE_IMM) {
		/* A WRITE names its own landing zone, so it consumes no receive WQE
		 * and can never be RNR -- except WITH_IMM, which consumes one at
		 * completion and is refused RNR up front. Frame alignment is the requester's job
		 * (sn_zc_eligible); refuse it here so a non-conforming peer cannot
		 * make us post unaligned burst pages. Rejection keeps the retained
		 * status, exactly like the staged WRITE path. */
		if (h->opcode == SN_ZC_WRITE_IMM && !q->rq_count) {
			d->rnr_sent++; sn_ack(q, SN_ACK, h->sequence, SN_RNR, h->ack_sequence); return;
		}
		if (!(q->attr.qp_access_flags & IB_ACCESS_REMOTE_WRITE) ||
		    (h->address & (SN_FRAME - 1))) {
			sn_request_error(q, h, SN_ACCESS); return;
		}
		target = sn_mr_get(q, h->rkey, h->address, h->total,
				   IB_ACCESS_REMOTE_WRITE);
		if (!target) { sn_request_error(q, h, SN_ACCESS); return; }
		/* Owned until the burst lands or the QP is reset; the data ring may
		 * still be writing into it, so it must outlive this call. */
		q->remote_mr = target;
		target_address = h->address;
	} else {
		if (!q->rq_count) { d->rnr_sent++; sn_ack(q, SN_ACK, h->sequence, SN_RNR, h->ack_sequence); return; }
		w = &q->rq[q->rq_head];
		if (w->address & (SN_FRAME - 1) && h->total <= w->length) {
			/* Legal in verbs, but header-less frames cannot land in a receive
			 * buffer that is not frame aligned, and only the receiver knows
			 * where its buffer is. Ask the sender to resend this operation on
			 * the staged path; nothing is committed and the receive stays
			 * posted for it. A repeated descriptor is refused again. */
			d->zc_send_refused++;
			sn_ack(q, SN_ACK, h->sequence, SN_STAGED, h->ack_sequence);
			return;
		}
		if (h->total > w->length) {
			sn_complete(q, w, true, IB_WC_LOC_LEN_ERR, 0);
			sn_mr_put(w->mr); w->mr = NULL;
			q->rq_head = (q->rq_head + 1) % SN_QUEUE_DEPTH; q->rq_count--;
			sn_request_error(q, h, SN_LENGTH);
			sn_qp_error(q, IB_WC_REM_INV_REQ_ERR); return;
		}
		target = w->mr;
		target_address = w->address;
	}
	q->assembly_deadline = ktime_get_ns() + 30000000000ULL;
	q->response_active = false;
	q->receive.operation = *h; q->receive.received = 0; q->receive.active = 1;
	/* A striped operation bursts only up to its split point; the framed rest
	 * (SN_STRIPE) places into the same target as it arrives. */
	q->zc_expect = true; q->zc_total = h->offset ? h->offset : h->total; q->zc_received = 0;
	q->zc_mr = target; q->zc_address = target_address; q->zc_link = q->in_link;
	q->rx_stripe_point = h->offset; q->rx_stripe_received = 0; q->rx_zc_landed = false;
	q->rx_stripe_mr = target; q->rx_stripe_address = target_address;
	q->zc_rx_moved_ns = ktime_get_ns(); q->zc_rx_stall_noted = false;
	if (sn_data_recv_start(q->zc_link, q)) {
		q->receive.active = 0; q->zc_expect = false;
		sn_qp_error(q, IB_WC_GENERAL_ERR); return;
	}
	sn_ack(q, SN_ZC_READY, h->sequence, 0, h->ack_sequence);
}
/* Sender: the receiver posted its MR pages; the burst may start. */
static void sn_receive_zc_ready(struct sn_qp *q, const struct sn_header *h)
{
	if (q->zc_state != SN_ZC_WAIT || h->ack_sequence != q->next_sequence ||
	    h->offset != q->attempt) return;
	if (q->zc_send_fault) {
		/* zc_send_fault: this READY is lost, or held and applied right after
		 * the descriptor retransmit (the late case). */
		sn_dev(q->ib.device)->zc_send_fault_injected++;
		q->zc_ready_held = q->zc_send_fault == SN_FAULT_READY_LATE;
		q->zc_send_fault = 0;
		return;
	}
	q->zc_state = SN_ZC_SENDING;
}
static void sn_zc_inbound_finish(struct sn_qp *q);
/* Data-ring drain hook: header-less payload bytes landed for the expected
 * burst. Called by the platform receive path under d->lock. */
void sn_engine_zc_bytes(struct sn_qp *q, u32 bytes)
{
	struct sn_device *d = sn_dev(q->ib.device);
	bool read = q->zc_read_armed;

	if (!q->zc_expect) return;
	q->zc_received += bytes;
	q->zc_rx_moved_ns = ktime_get_ns(); q->zc_rx_stall_noted = false;
	if (q->zc_received > q->zc_total) { sn_qp_error(q, IB_WC_GENERAL_ERR); return; }
	if (q->zc_received < q->zc_total) {
		/* Bytes still landing are progress. A READ response is delivered by the
		 * peer's burst rather than by a frame we can time against, so measure the
		 * retransmit window from the last frame: without this a burst slower than
		 * one window would be restarted on top of frames still in flight. */
		if (read) {
			/* After a fallback too: the abandoned burst must land in full
			 * before the zone can be disarmed, so its frames are progress. */
			if (q->zc_read_fault && !q->zc_read_staged &&
			    q->zc_total - q->zc_received <= 32 * SN_FRAME) {
				/* zc_read_fault: time out now, with the tail of the burst
				 * still queued in the responder's data TX ring. */
				q->zc_read_fault = false;
				d->zc_read_fault_injected++;
				q->deadline = 0;
			} else {
				q->deadline = ktime_get_ns() + sn_ack_timeout_ns(q->attr.timeout);
			}
		}
		return;
	}
	/* The burst landed. Drop the landing zone first: either completion path can
	 * re-enter the data ring, and a retired WQE or MR must never be posted
	 * again. A WRITE placement retires the requester's remote MR and consumes
	 * no receive WQE, so it produces no receive CQE. */
	q->zc_mr = NULL; q->zc_address = 0;
	if (read && q->zc_read_staged) {
		/* Late frames of the abandoned zero-copy attempt finished landing. The
		 * staged reply owns completion; keep the zone armed so any further frame
		 * trips the overshoot check rather than completing anything. If the
		 * staged reply is already assembled, the READ completes now. */
		if (q->zc_read_reply_ready)
			sn_read_reply_finish(q);
		return;
	}
	if (read) {
		/* The landing zone is the READ WQE's own MR, synced for the CPU by the
		 * receive path just before the completing byte count, so the SQ operation
		 * completes here. The READ_ACK is what releases the responder's retained
		 * source MR; q->receive never saw this operation, so there is nothing to
		 * commit and no receive CQE. */
		q->zc_expect = false; q->zc_read_armed = false;
		d->read_bytes += q->zc_total;
		d->zc_bursts++;
		/* Record the completion the way the staged path does, so that a peer
		 * probing for this READ (its READ_ACK was lost) and a duplicate reply
		 * behind it can both be answered from here. */
		q->last_read = q->next_sequence; q->last_read_length = q->zc_total;
		q->have_last_read = true;
		if (sn_ack(q, SN_READ_ACK, q->next_sequence, SN_OK, 0)) return;
		sn_send_complete(q);
		return;
	}
	/* The data RX ring is free again; a striped operation may still be
	 * waiting for framed bytes on the control ring. */
	q->zc_expect = false;
	if (q->rx_stripe_point &&
	    q->rx_stripe_received < q->receive.operation.total - q->rx_stripe_point) {
		q->rx_zc_landed = true;
		return;
	}
	sn_zc_inbound_finish(q);
}
/* An inbound zero-copy SEND or WRITE has every byte: its burst and, when
 * striped, its framed part. Retire the target, complete, commit and ACK. */
static void sn_zc_inbound_finish(struct sn_qp *q)
{
	struct sn_device *d = sn_dev(q->ib.device);
	const struct sn_header *op = &q->receive.operation;
	struct sn_wqe *w;
	int ret;

	q->rx_stripe_point = q->rx_stripe_received = 0;
	q->rx_stripe_mr = NULL; q->rx_zc_landed = false;
	if (op->opcode != SN_ZC_SEND) {
		sn_mr_put(q->remote_mr); q->remote_mr = NULL;
		if (op->opcode == SN_ZC_WRITE_IMM && sn_complete_imm(q, op)) {
			sn_request_error(q, op, SN_ACCESS);
			sn_qp_error(q, IB_WC_LOC_PROT_ERR); return;
		}
		d->write_bytes += op->total;
	} else {
		w = &q->rq[q->rq_head];
		ret = sn_complete(q, w, true, IB_WC_SUCCESS, op->total);
		sn_mr_put(w->mr); w->mr = NULL;
		q->rq_head = (q->rq_head + 1) % SN_QUEUE_DEPTH; q->rq_count--;
		if (ret) {
			sn_request_error(q, op, SN_ACCESS);
			sn_qp_error(q, IB_WC_LOC_PROT_ERR); return;
		}
		d->send_bytes += op->total;
	}
	d->zc_bursts++;
	sn_operation_commit(&q->receive, SN_OK);
	sn_ack(q, SN_ACK, q->receive.replay.sequence, SN_OK, q->receive.replay.ack_sequence);
}
/* Framed bytes of the inbound striped operation. The control ring is lossless
 * and in order, and a sender frames each operation once, after the READY that
 * armed it, so anything but the next expected fragment of the active
 * operation is a protocol violation. */
static void sn_receive_stripe(struct sn_qp *q, const struct sn_header *h, const u8 *payload)
{
	struct sn_device *d = sn_dev(q->ib.device);
	const struct sn_header *op = &q->receive.operation;

	/* A stripe of another attempt of this operation is stale, not a violation. */
	if (q->receive.active && h->sequence == op->sequence &&
	    h->ack_sequence != op->ack_sequence)
		return;
	if (!q->receive.active || !q->rx_stripe_point || h->sequence != op->sequence ||
	    h->total != op->total ||
	    h->offset != q->rx_stripe_point + q->rx_stripe_received) {
		sn_ack(q, SN_ACK, h->sequence, SN_PROTOCOL, h->ack_sequence);
		sn_qp_error(q, IB_WC_REM_INV_REQ_ERR); return;
	}
	if (sn_mr_copy(q->rx_stripe_mr, q->rx_stripe_address + h->offset,
		       (void *)payload, h->length, true)) {
		sn_request_error(q, op, SN_ACCESS);
		sn_qp_error(q, IB_WC_LOC_PROT_ERR); return;
	}
	q->rx_stripe_received += h->length;
	d->stripe_rx_bytes += h->length;
	q->assembly_deadline = ktime_get_ns() + 30000000000ULL;
	if (q->rx_stripe_received == op->total - q->rx_stripe_point && q->rx_zc_landed)
		sn_zc_inbound_finish(q);
}
static void sn_receive_request(struct sn_qp *q, const struct sn_header *h, const u8 *payload)
{
	enum sn_fragment_result result;

	/* A fragment of an earlier attempt of the operation being assembled is
	 * stale (v4): it must not append to this attempt's bytes. A later
	 * attempt restarts the assembly: staged bytes collect in a kernel buffer,
	 * never by DMA into user memory, so nothing of the old one can land. A
	 * zero-copy predecessor's landing died with its link. */
	if (q->receive.active && h->sequence == q->receive.operation.sequence &&
	    h->ack_sequence != q->receive.operation.ack_sequence) {
		if (h->ack_sequence < q->receive.operation.ack_sequence)
			return;
		if (q->zc_expect && !q->zc_read_armed) {
			sn_ack(q, SN_ACK, h->sequence, SN_PROTOCOL, h->ack_sequence);
			sn_qp_error(q, IB_WC_REM_INV_REQ_ERR); return;
		}
		if (q->receive.operation.opcode == SN_ZC_WRITE ||
		    q->receive.operation.opcode == SN_ZC_WRITE_IMM) {
			sn_mr_put(q->remote_mr); q->remote_mr = NULL;
		}
		q->receive.active = 0; q->receive.received = 0;
		q->rx_stripe_point = q->rx_stripe_received = 0;
		q->rx_stripe_mr = NULL; q->rx_zc_landed = false; q->zc_link = NULL;
		sn_dev(q->ib.device)->attempts_superseded++;
	}
	result = sn_fragment(&q->receive, h);

	if (h->opcode == SN_READ && result == SN_FRAGMENT_DROP)
		sn_dev(q->ib.device)->zc_read_req_drop++;
	struct sn_wqe *w;
	int ret;

	if (result == SN_FRAGMENT_REPLAY) {
		if (h->opcode == SN_READ && q->receive.replay_status == SN_OK) {
			if (h->ack_sequence > q->read_request.ack_sequence &&
			    !sn_link_accepts(q->resp_link)) {
				/* A superseding staged READ after its predecessor's
				 * response link died: serve it on the new link, from
				 * the start (v4). A zero-copy response turns staged at
				 * once: its stopped ring holds nothing more. */
				struct sn_device *d = sn_dev(q->ib.device);

				q->read_request.ack_sequence = h->ack_sequence;
				q->resp_link = q->in_link;
				if (q->read_request.opcode == SN_ZC_READ &&
				    sn_response_to_staged(d, q)) {
					sn_qp_error(q, IB_WC_GENERAL_ERR); return;
				}
				q->response_active = true; q->response_sent = false;
				q->response_offset = 0;
				return;
			}
			if (q->read_request.opcode == SN_ZC_READ) {
				/* The requester abandoned the zero-copy reply and fell back to a
				 * staged SN_READ for the same operation. The response block
				 * switches it to staged once any queued burst has drained. */
				q->response_fallback = true; q->response_active = true;
				return;
			}
			sn_dev(q->ib.device)->zc_fb_reserve++;
			/* Never resample a live MR for a duplicate READ. */
			if (!q->response_active || q->response_sent) {
				q->response_active = true; q->response_sent = false;
				q->response_offset = 0;
			}
		} else sn_ack(q, SN_ACK, h->sequence, q->receive.replay_status, h->ack_sequence);
		return;
	}
	if (result == SN_FRAGMENT_INVALID) {
		sn_ack(q, SN_ACK, h->sequence, SN_PROTOCOL, h->ack_sequence);
		sn_qp_error(q, IB_WC_REM_INV_REQ_ERR); return;
	}
	if (result != SN_FRAGMENT_START && result != SN_FRAGMENT_APPEND) return;
	if (result == SN_FRAGMENT_START) {
		q->assembly_deadline = ktime_get_ns() + 30000000000ULL;
		/* A serial peer's next operation implicitly acknowledges its previous
		 * READ response, allowing the single retained snapshot to advance. */
		q->response_active = false;
		sn_response_release(q);
		if ((h->opcode == SN_SEND || h->opcode == SN_WRITE_IMM) && !q->rq_count) {
			sn_dev(q->ib.device)->rnr_sent++; sn_ack(q, SN_ACK, h->sequence, SN_RNR, h->ack_sequence); return;
		}
		if (h->opcode == SN_SEND) {
			w = &q->rq[q->rq_head];
			if (h->total > w->length) {
				sn_complete(q, w, true, IB_WC_LOC_LEN_ERR, 0);
				sn_mr_put(w->mr); w->mr = NULL;
				q->rq_head = (q->rq_head + 1) % SN_QUEUE_DEPTH; q->rq_count--;
				sn_request_error(q, h, SN_LENGTH);
				sn_qp_error(q, IB_WC_REM_INV_REQ_ERR); return;
			}
		} else {
			u32 access = h->opcode == SN_READ ? IB_ACCESS_REMOTE_READ : IB_ACCESS_REMOTE_WRITE;
			if (!(q->attr.qp_access_flags & access) ||
			    (h->opcode == SN_READ && !q->attr.max_dest_rd_atomic)) {
				sn_request_error(q, h, SN_ACCESS); return;
			}
			q->remote_mr = sn_mr_get(q, h->rkey, h->address, h->total, access);
			if (!q->remote_mr) { sn_request_error(q, h, SN_ACCESS); return; }
		}
		if (h->opcode == SN_READ) {
			ret = sn_mr_copy(q->remote_mr, h->address, q->read_snapshot, h->total, false);
			sn_mr_put(q->remote_mr); q->remote_mr = NULL;
			if (ret) { sn_request_error(q, h, SN_ACCESS); return; }
			q->read_request = *h; q->resp_link = q->in_link;
			q->response_active = true; q->response_sent = false;
			q->response_offset = q->response_retries = 0;
			q->response_deadline = ktime_get_ns() + 30000000000ULL;
			sn_fragment_commit(&q->receive, h);
			sn_operation_commit(&q->receive, SN_OK);
			return;
		}
	}
	memcpy(q->incoming + h->offset, payload, h->length);
	sn_fragment_commit(&q->receive, h);
	if (q->receive.received != h->total) return;
	if (h->opcode == SN_SEND) {
		w = &q->rq[q->rq_head];
		ret = sn_mr_copy(w->mr, w->address, q->incoming, h->total, true);
		if (!ret) ret = sn_complete(q, w, true, IB_WC_SUCCESS, h->total);
		sn_mr_put(w->mr); w->mr = NULL;
		q->rq_head = (q->rq_head + 1) % SN_QUEUE_DEPTH; q->rq_count--;
	} else {
		ret = sn_mr_copy(q->remote_mr, h->address, q->incoming, h->total, true);
		sn_mr_put(q->remote_mr); q->remote_mr = NULL;
		if (!ret && h->opcode == SN_WRITE_IMM) ret = sn_complete_imm(q, h);
	}
	if (ret) {
		sn_request_error(q, h, SN_ACCESS);
		sn_qp_error(q, IB_WC_LOC_PROT_ERR); return;
	}
	if (h->opcode == SN_SEND) sn_dev(q->ib.device)->send_bytes += h->total;
	else sn_dev(q->ib.device)->write_bytes += h->total;
	sn_operation_commit(&q->receive, SN_OK);
	sn_ack(q, SN_ACK, h->sequence, SN_OK, h->ack_sequence);
}
void sn_engine_receive(struct sn_device *d, struct sn_link *l, const void *frame, size_t bytes)
{
	struct sn_qp *q = d->qp;
	struct sn_header h;

	if (sn_decode(&h, frame, bytes)) {
		/* A frame that fails to decode is normally corruption. It is worth
		 * telling apart from a peer whose wire version differs -- that one is
		 * not damage, it is two builds that cannot talk -- so report it in the
		 * open instead of leaving a trail of bad_frames. */
		const sn_u8 *raw = frame;

		if (bytes >= SN_HEADER && sn_get32(raw) == SN_MAGIC &&
		    raw[4] != SN_VERSION) {
			d->version_mismatch++;
			sn_peer_version_mismatch(d, raw[4]);
		} else {
			d->bad_frames++;
		}
		return;
	}
	switch (h.opcode) {
	case SN_LINK_HELLO: sn_link_receive_hello(d, l, &h); return;
	case SN_LINK_DOWN: sn_link_receive_down(d, l, &h); return;
	}
	/* Everything else needs a link that has recorded the peer's incarnation;
	 * frames of any other incarnation never get this far. */
	if (!sn_link_accepts(l)) return;
	l->last_rx_ns = ktime_get_ns();
	switch (h.opcode) {
	case SN_HELLO: sn_receive_hello(d, l, &h); return;
	case SN_HELLO_ACK: sn_receive_hello_ack(d, l, &h); return;
	case SN_BIND: sn_receive_bind(d, l, &h, false); return;
	case SN_BIND_ACK: sn_receive_bind(d, l, &h, true); return;
	}
	if (!q || !q->bound || !sn_qp_responds(q) || !sn_ready(&d->ready)) return;
	if (!sn_admit(&q->binding, &h)) {
		d->bad_frames++;
		return;
	}
	/* Replies to the peer's requests go back on the link they arrived on. */
	switch (h.opcode) {
	case SN_SEND: case SN_WRITE: case SN_WRITE_IMM: case SN_READ:
	case SN_ZC_SEND: case SN_ZC_WRITE: case SN_ZC_WRITE_IMM: case SN_ZC_READ:
	case SN_STRIPE: case SN_READ_PROBE:
		q->in_link = l;
	}
	/* A superseding attempt names the link its predecessor died on, by our
	 * nonce for it. The sender's word is authoritative: quarantine it here
	 * first, so a landing on it can never fill after the new attempt is
	 * accepted (whatever order the two links delivered in). */
	if (h.length == SN_DEAD_NONCE_BYTES && h.ack_sequence > 1 &&
	    (h.opcode == SN_ZC_SEND || h.opcode == SN_ZC_WRITE || h.opcode == SN_ZC_WRITE_IMM ||
	     h.opcode == SN_ZC_READ || h.opcode == SN_READ)) {
		u64 dead = sn_get64((const sn_u8 *)frame + SN_HEADER);
		unsigned int i;

		for (i = 0; i < SN_MAX_LINKS; i++) {
			struct sn_link *x = d->links[i];

			if (x && x != l && x->nonce == dead)
				sn_link_quarantine(d, x);
		}
		if (!q->bound) return;	/* that was the session's last other link */
	}
	/* Real traffic keeps the keepalive window open; the peer's keepalives
	 * (SN_CREDIT) must not, or two idle hosts would keep each other warm. */
	if (h.opcode != SN_CREDIT)
		WRITE_ONCE(d->last_activity_ns, ktime_get_ns());
	switch (h.opcode) {
	case SN_ACK: case SN_READ_ACK: sn_receive_ack(q, &h); break;
	case SN_READ_PROBE: sn_receive_read_probe(q, &h); break;
	case SN_ZC_READY: sn_receive_zc_ready(q, &h); break;
	case SN_ZC_SEND: case SN_ZC_WRITE: case SN_ZC_WRITE_IMM: case SN_ZC_READ:
		sn_receive_zc(q, &h); break;
	case SN_READ_REPLY: sn_receive_read_reply(q, &h, frame + SN_HEADER); break;
	case SN_STRIPE: sn_receive_stripe(q, &h, frame + SN_HEADER); break;
	case SN_SEND: case SN_WRITE: case SN_WRITE_IMM: case SN_READ:
		sn_receive_request(q, &h, frame + SN_HEADER); break;
	case SN_CREDIT:
		/* Credits are only hints; RQ ownership is checked on actual SEND. */
		break;
	}
}
static int sn_fragments_send(struct sn_link *l, struct sn_header *h, const u8 *data,
			     u32 *offset, bool reply)
{
	int ret;

	do {
		h->offset = *offset;
		h->length = min_t(u32, h->total - *offset, SN_PAYLOAD);
		ret = sn_link_send(l, h, data + *offset, reply);
		if (ret) return ret;
		*offset += h->length;
	} while (*offset < h->total);
	return 0;
}
/* The zero-copy burst descriptor for an SQ SEND or WRITE. A ZC SEND lands in a
 * buffer the peer posted, so it names no remote MR; a ZC WRITE keeps address and
 * rkey so the responder places the header-less payload in the requester's MR. */
/* A superseding attempt's descriptor or READ request names the dead link by
 * the receiver's nonce for it: an 8-byte payload (v4). */
static const void *sn_dead_payload(struct sn_qp *q, struct sn_header *h, u8 *buf)
{
	if (q->attempt <= 1 || !q->dead_nonce)
		return NULL;
	sn_put64(buf, q->dead_nonce);
	h->length = SN_DEAD_NONCE_BYTES;
	return buf;
}
static struct sn_header sn_zc_descriptor(struct sn_qp *q, const struct sn_wqe *w)
{
	struct sn_header h = sn_out_header(q, w->opcode == SN_WRITE ? SN_ZC_WRITE :
					   w->opcode == SN_WRITE_IMM ? SN_ZC_WRITE_IMM : SN_ZC_SEND);

	h.sequence = q->next_sequence; h.total = w->length; h.offset = q->stripe_point;
	h.ack_sequence = q->attempt;
	if (h.opcode != SN_ZC_SEND) { h.address = w->remote_address; h.rkey = w->rkey; }
	h.imm = w->imm;
	return h;
}
void sn_engine_progress(struct sn_device *d)
{
	struct sn_qp *q = d->qp;
	struct sn_header h;
	struct sn_wqe *w;
	u64 now = ktime_get_ns();
	u8 dead[SN_DEAD_NONCE_BYTES];
	const void *dead_payload;
	unsigned int i;
	int ret;

	/* Per link: its incarnation handshake, then its control queue. Handshake
	 * control (HELLO_ACK/BIND) must drain before full readiness; data ACKs
	 * that cannot send yet stay queued. */
	/* A long gap between passes (a local stall) is no evidence of a silent
	 * peer: restart every link's silence measurement. */
	if (d->last_engine_ns && now - d->last_engine_ns >= SN_PASS_GAP_NS)
		for (i = 0; i < SN_MAX_LINKS; i++)
			if (d->links[i])
				d->links[i]->last_rx_ns = d->links[i]->tx_moved_ns = now;
	d->last_engine_ns = now;
	/* Links the platform saw fail (grouped only) are quarantined here,
	 * between engine steps, where the offline suite kills links. */
	for (i = 0; i < SN_MAX_LINKS && !d->dead; i++) {
		struct sn_link *x = d->links[i];

		if (x && x->faulted && x->lstate != SN_LS_QUARANTINED) {
			d->link_faults++;
			sn_link_quarantine(d, x);
		}
	}
	/* Notices of our quarantined pairings, on every up link, until
	 * acknowledged; also those of links since detached. */
	for (i = 0; i < SN_DOWN_SLOTS; i++) {
		struct sn_down *s = &d->downs[i];
		unsigned int j;

		if (!s->pending || now < s->next) continue;
		for (j = 0; j < SN_MAX_LINKS; j++) {
			struct sn_header n = {0};

			if (!sn_link_up(d->links[j])) continue;
			n.opcode = SN_LINK_DOWN;
			n.sequence = d->token_hi; n.ack_sequence = d->token_lo;
			n.src_epoch = s->n; n.dst_epoch = s->p;
			n.status = SN_LINK_NOTICE;
			sn_link_send(d->links[j], &n, NULL, true);
		}
		s->next = now + SN_LINK_HELLO_NS;
	}
	for (i = 0; i < SN_MAX_LINKS; i++) {
		struct sn_link *l = d->links[i];

		if (!l || d->dead) continue;
		sn_link_progress(d, l, now);
		/* Session frames go out only once the peer has echoed us; until
		 * then they wait here (the link already accepts the peer's). */
		if (!sn_link_up(l)) continue;
		while (l->control_count) {
			h = l->control[l->control_head];
			ret = sn_link_send(l, &h, NULL, true);
			if (ret) break;
			l->control_head = (l->control_head + 1) % SN_CONTROL_SLOTS;
			l->control_count--;
		}
	}
	/* Retransmit HELLO, on every up link, until the reciprocal echoes
	 * complete the session. */
	if (!d->dead && sn_local_ready(&d->ready) && !sn_ready(&d->ready) &&
	    sn_preferred_link(d) && now >= d->next_hello) {
		h = (struct sn_header){0};
		h.opcode = SN_HELLO; h.src_epoch = d->ready.local_epoch;
		h.dst_epoch = d->ready.peer_epoch; h.total = d->caps;
		for (i = 0; i < SN_MAX_LINKS; i++)
			if (sn_link_up(d->links[i]))
				sn_link_send(d->links[i], &h, NULL, true);
		d->next_hello = now + SN_HELLO_INTERVAL_NS;
	}
	if (!sn_ready(&d->ready) || d->dead) goto watchdog;
	/* Retransmit BIND while the QP waits to pair; sn_ready is required. */
	if (q && !q->bound && !q->destroying && sn_qp_responds(q) &&
	    now >= q->next_bind) {
		h = (struct sn_header){0};
		h.opcode = SN_BIND; h.src_qpn = q->ib.qp_num;
		h.dst_qpn = q->attr.dest_qp_num;
		h.src_generation = q->binding.local_generation;
		h.src_epoch = d->ready.local_epoch; h.dst_epoch = d->ready.peer_epoch;
		h.sequence = q->attr.sq_psn; h.ack_sequence = q->attr.rq_psn;
		h.total = sn_bind_flags(q);
		sn_control_queue(sn_preferred_link(d), &h);
		q->next_bind = now + SN_BIND_INTERVAL_NS;
	}
	if (!q || !q->bound || !sn_qp_responds(q)) goto watchdog;
	if (q->receive.active && now >= q->assembly_deadline) {
		sn_qp_error(q, IB_WC_RETRY_EXC_ERR); return;
	}
	if (q->zc_expect && !q->zc_rx_stall_noted &&
	    now - q->zc_rx_moved_ns >= SN_BURST_STALL_NS) {
		q->zc_rx_stall_noted = true;
		d->zc_burst_stalls++;
		sn_stall_snapshot(d, q, SN_SNAP_BURST);
	}
	/* No receiver acts on SN_CREDIT (every wire version ignores it), so it
	 * goes out once per binding, not on every RQ change: one per post_recv
	 * cost a frame ahead of the data it raced (round nineteen). keepalive_us
	 * reuses it as a frame the peer is guaranteed to ignore. */
	if (!q->credit_sent || READ_ONCE(d->keepalive_due)) {
		WRITE_ONCE(d->keepalive_due, false);
		if (q->credit_revision == U64_MAX) {
			sn_qp_error(q, IB_WC_GENERAL_ERR); return;
		}
		h = sn_out_header(q, SN_CREDIT);
		h.sequence = q->credit_revision + 1; h.total = q->rq_count;
		if (!sn_link_send(sn_preferred_link(d), &h, NULL, true)) {
			q->credit_revision++; q->last_credit = q->rq_count;
			q->credit_sent = true;
		}
	}
	/* An inbound burst descriptor held because the data RX landing zone was busy
	 * with our own zero-copy READ response: re-drive it as soon as the zone frees,
	 * instead of making the peer retransmit and spend its retry budget. */
	if (q->zc_held && !q->zc_expect) {
		h = q->zc_held_header;
		q->zc_held = false;
		/* Its ZC_READY goes back where it came from, not where the
		 * peer's latest request (perhaps a READ_PROBE) arrived. */
		q->in_link = q->zc_held_link;
		q->zc_held_link = NULL;
		sn_receive_zc(q, &h);
	}
	/* A response whose link died waits for the requester's next attempt. */
	if (q->response_active && sn_link_up(q->resp_link)) {
		if (q->response_fallback) {
			/* The requester keeps its landing zone armed until every byte of
			 * the zero-copy reply has landed, because the only other way to
			 * reclaim posted data RX buffers is a one-sided ring restart, which
			 * starves this side's TX of E2E credits (hardware round nine). So the
			 * reply is always posted in full -- started if it never was, finished
			 * if it was mid-post, by the posting path below -- and drained before
			 * the staged reply goes out. Until then the zero-copy deadline below
			 * keeps running. */
			if (!q->response_sent)
				d->zc_fb_wait_midpost++;
			else if (!sn_data_tx_drained(q->resp_link)) {
				d->zc_fb_wait_drain++;
				sn_stall_snapshot(d, q, 0);
			}
			else if (sn_response_to_staged(d, q)) {
				sn_qp_error(q, IB_WC_GENERAL_ERR); return;
			}
		}
		if (q->response_sent && now >= q->response_deadline) {
			/* No READ_ACK: send the whole response again. A zero-copy response
			 * re-bursts from the live source MR, so it must not restart while
			 * frames from the superseded attempt are still queued or an SQ burst
			 * is still queueing -- the peer counts everything that arrives into
			 * one header-less byte stream. Defer instead, bounded by the same
			 * retry budget as the SQ path, so a ring that never drains fails the
			 * QP rather than deferring forever. */
			/* A zero-copy response is never re-burst on this side's own timer.
			 * Recovery is requester-driven: the requester keeps its landing zone
			 * armed and asks again with a staged SN_READ, so a second burst here
			 * would overshoot that zone. Wait, bounded by the retry budget. */
			bool defer = sn_response_zc(q);

			if (!sn_retry_take(&q->response_retries, sn_response_retry_cnt(q))) {
				d->zc_resp_retry_exc++;
				sn_qp_error(q, IB_WC_RETRY_EXC_ERR); return;
			}
			if (defer) {
				/* Zero-copy: the reply is never re-burst, so ask whether the
				 * READ completed instead of only waiting. A peer that has not
				 * completed it yet ignores the probe; the retry budget taken
				 * above still bounds the wait. */
				struct sn_header p = sn_out_header(q, SN_READ_PROBE);

				p.sequence = q->read_request.sequence;
				p.ack_sequence = q->read_request.ack_sequence;
				p.total = q->read_request.total;
				if (!sn_link_send(sn_route(d, q->resp_link), &p, NULL, false))
					d->zc_read_probe++;
				q->response_deadline = now + sn_response_timeout_ns(q);
			} else {
				q->response_sent = false; q->response_offset = 0;
				q->response_deadline = now + 30000000000ULL;
			}
		}
		if (!q->response_sent) {
			if (sn_response_zc(q) && !sn_response_may_burst(q)) {
				/* A response that cannot even start within its budget fails the
				 * QP rather than deferring forever. */
				if (now >= q->response_deadline) {
					d->zc_resp_start_exc++;
					sn_qp_error(q, IB_WC_RETRY_EXC_ERR); return;
				}
			} else {
				if (sn_response_zc(q)) {
					ret = sn_data_response_burst(q->resp_link, q);
				} else {
					h = sn_out_header(q, SN_READ_REPLY);
					h.sequence = q->read_request.sequence;
					h.ack_sequence = q->read_request.ack_sequence;
					h.total = q->read_request.total;
					ret = sn_fragments_send(q->resp_link, &h, q->read_snapshot,
								&q->response_offset, true);
				}
				if (!ret) {
					q->response_sent = true;
					q->response_deadline = ktime_get_ns() + sn_response_timeout_ns(q);
				} else if (ret != -EAGAIN || now >= q->response_deadline) {
					sn_qp_error(q, IB_WC_GENERAL_ERR); return;
				}
			}
		}
	}
	if (!q->sq_count) return;
	w = &q->sq[q->sq_head];
	/* A restarted attempt (its link died) takes the first up link. */
	if (q->active && !q->tx_link) {
		q->tx_link = sn_preferred_link(d);
		if (!q->tx_link) goto watchdog;
	}
	if (!q->active) {
		if (q->next_sequence == U64_MAX) { sn_qp_error(q, IB_WC_GENERAL_ERR); return; }
		/* v4: the attempt's frames, burst and landing all use one link. */
		q->tx_link = sn_preferred_link(d);
		if (!q->tx_link) goto watchdog;
		/* post_send checked alignment; the data plane itself may be absent
		 * (thunderbolt-net holds the second ring pair) or switched off. */
		q->zc_op = sn_zc_eligible(d, w);
		q->stripe_point = q->zc_op ? sn_stripe_point(w) : 0;
		q->stripe_offset = q->stripe_point;
		if (q->stripe_point) d->stripe_ops++;
		if (w->length > SN_MESSAGE && !q->zc_op) {
			sn_qp_error(q, IB_WC_LOC_LEN_ERR); return;
		}
		if (w->opcode != SN_READ && !q->zc_op && sn_mr_copy(w->mr, w->address, q->outgoing, w->length, false)) {
			sn_qp_error(q, IB_WC_LOC_PROT_ERR); return;
		}
		q->active = true; q->outgoing_sent = false;
		q->attempt = 1;
		q->outgoing_offset = q->retries = q->rnr_retries = 0;
		q->zc_send_fault = 0; q->zc_ready_held = false; q->send_staged = false;
		if (w->opcode != SN_READ && q->zc_op) {
			/* One read: the parameter is writable at runtime. */
			unsigned int every = READ_ONCE(sn_zc_send_fault);

			d->zc_send_ops++;
			if (every && !(d->zc_send_ops % every))
				q->zc_send_fault = (d->zc_send_ops / every) % 2 ?
					SN_FAULT_READY_LOST : SN_FAULT_READY_LATE;
		}
		memset(&q->read_receive, 0, sizeof(q->read_receive));
		q->read_receive.expected = q->next_sequence;
	}
	if (q->outgoing_sent) {
		/* The whole burst is queued but the NHI has not sent all of it:
		 * round twelve's withheld final frame. The drain deferral below
		 * waits it out silently, so record it here. */
		if (q->zc_state == SN_ZC_SENT && !q->zc_tx_stall_noted &&
		    now - q->zc_tx_moved_ns >= SN_BURST_STALL_NS && !sn_data_tx_drained(q->tx_link)) {
			q->zc_tx_stall_noted = true;
			d->zc_burst_stalls++;
			sn_stall_snapshot(d, q, SN_SNAP_BURST);
		}
		if (now < q->deadline) return;
		/* Restarting a zero-copy burst re-sends the descriptor and reposts payload
		 * from offset zero, and the peer zeroes zc_received when that duplicate
		 * descriptor lands. Frames from the previous attempt still queued on the
		 * data TX ring cannot be recalled, so they arrive after the reset and get
		 * counted into the new attempt: the byte count overshoots, the
		 * exact-equality for-CPU sync is skipped, and a buffer assembled from two
		 * attempts completes as IBV_WC_SUCCESS. Wait for the ring to drain first.
		 * Bounded by the normal retry budget, so a ring that never drains fails
		 * the QP instead of deferring forever. A descriptor retransmit from
		 * SN_ZC_WAIT needs no such barrier -- nothing has been posted yet. */
		if (q->zc_state == SN_ZC_SENT && !sn_data_tx_drained(q->tx_link)) {
			if (!sn_retry_take(&q->retries, q->attr.retry_cnt)) {
				sn_qp_error(q, IB_WC_RETRY_EXC_ERR); return;
			}
			q->deadline = now + sn_ack_timeout_ns(q->attr.timeout);
			return;
		}
		if (q->zc_state == SN_ZC_SENT) {
			/* The burst has drained, and E2E only transmits into posted
			 * receive buffers, so every frame of it reached the peer: it is
			 * never sent again. Only the ACK is missing, so re-send the
			 * descriptor as a probe and stay SENT, where a ZC_READY is ignored.
			 * The peer answers with the retained ACK once the burst has been
			 * counted, or ignores the probe while it is still counting. A burst
			 * the peer never counts fails with RETRY_EXC rather than re-bursting
			 * into a landing zone that would need a ring restart. */
			struct sn_header p = sn_zc_descriptor(q, w);
			u8 dead[SN_DEAD_NONCE_BYTES];
			const void *dp = sn_dead_payload(q, &p, dead);

			sn_stall_snapshot(d, q, SN_SNAP_TIMEOUT);
			if (!sn_retry_take(&q->retries, q->attr.retry_cnt)) {
				sn_qp_error(q, IB_WC_RETRY_EXC_ERR); return;
			}
			ret = sn_link_send(q->tx_link, &p, dp, false);
			if (ret && ret != -EAGAIN) { sn_qp_error(q, IB_WC_GENERAL_ERR); return; }
			d->zc_retries++; d->zc_ack_probe++;
			q->deadline = now + sn_ack_timeout_ns(q->attr.timeout);
			return;
		}
		if (!q->rnr_wait && !sn_retry_take(&q->retries, q->attr.retry_cnt)) {
			sn_qp_error(q, IB_WC_RETRY_EXC_ERR); return;
		}
		q->rnr_wait = q->outgoing_sent = false;
		q->outgoing_offset = 0;
		/* Counts ZC send retries of BOTH kinds, since this path is shared:
		 * RNR (peer had no receive armed; min_rnr_timer=12 -> 320 us) and
		 * ACK timeout (attr.timeout=14 -> 67 ms). Do not read it as a stall
		 * count -- a run can show thousands of these at wire rate, dominated
		 * by cheap 320 us RNR retries. */
		if (q->zc_state != SN_ZC_NONE) d->zc_retries++;
		q->zc_state = SN_ZC_NONE;
		if (q->zc_read_armed) {
			/* Counted here because zc_retries above cannot see it: a zero-copy READ
			 * requester queues no payload, so its zc_state stays SN_ZC_NONE. */
			d->zc_read_retx++;
			sn_stall_snapshot(d, q, SN_SNAP_TIMEOUT);
			/* Never stop/start the data RX ring here. Hardware showed that doing so
			 * under a live peer burst strands that burst in the responder's TX ring
			 * for the rest of the boot, and then zero-copy SEND fails too. Keep the
			 * landing zone armed and complete the same operation through a staged
			 * SN_READ; the zone is reclaimed only once that reply proves no burst is
			 * still live. */
			if (!q->zc_read_staged) {
				q->zc_read_staged = true;
				d->zc_read_fallback++;
			}
		}
	}
	if (q->zc_state == SN_ZC_WAIT) {
		if (now < q->deadline) return;
		sn_stall_snapshot(d, q, SN_SNAP_TIMEOUT);
		if (!sn_retry_take(&q->retries, q->attr.retry_cnt)) {
			sn_qp_error(q, IB_WC_RETRY_EXC_ERR); return;
		}
		q->zc_state = SN_ZC_NONE;
	}
	h = sn_out_header(q, w->opcode);
	h.sequence = q->next_sequence; h.total = w->length;
	h.ack_sequence = q->attempt;
	dead_payload = NULL;
	h.address = w->remote_address; h.rkey = w->rkey; h.imm = w->imm;
	if (q->zc_op && !(w->opcode == SN_READ && q->zc_read_staged) &&
	    !(w->opcode == SN_SEND && q->send_staged)) {
		switch (q->zc_state) {
		case SN_ZC_NONE:
			if (w->opcode == SN_READ) {
				/* A READ requester already knows its landing zone -- the local MR
				 * it posted -- so it arms its own data RX ring before the
				 * descriptor goes out and needs no SN_ZC_READY round trip. Only
				 * one inbound burst at a time, so wait while a peer-initiated
				 * burst is still landing. zc_state stays NONE: this side queues
				 * no payload, so the retransmit path below is the whole state
				 * machine and q->zc_read_armed marks the landing zone as ours. */
				if (!q->zc_read_armed) {
					unsigned int every;

					if (q->zc_expect) { ret = 0; break; }
					q->zc_mr = w->mr; q->zc_address = w->address; q->zc_link = q->tx_link;
					q->zc_total = w->length; q->zc_received = 0;
					q->zc_expect = true; q->zc_read_armed = true;
					q->zc_rx_moved_ns = now; q->zc_rx_stall_noted = false;
					/* One read: the parameter is writable at runtime. */
					every = READ_ONCE(sn_zc_read_fault);
					d->zc_read_ops++;
					q->zc_read_fault = every && !(d->zc_read_ops % every);
					if (sn_data_recv_start(q->zc_link, q)) {
						q->zc_expect = q->zc_read_armed = false;
						q->zc_mr = NULL; q->zc_address = 0;
						sn_qp_error(q, IB_WC_GENERAL_ERR); return;
					}
				}
				/* The descriptor names the responder's source MR; the reply
				 * itself is header-less payload on the data ring. */
				h.opcode = SN_ZC_READ;
				dead_payload = sn_dead_payload(q, &h, dead);
				ret = sn_link_send(q->tx_link, &h, dead_payload, false);
				if (!ret) {
					q->outgoing_sent = true;
					q->deadline = ktime_get_ns() + sn_ack_timeout_ns(q->attr.timeout);
				}
				break;
			}
			h = sn_zc_descriptor(q, w);
			dead_payload = sn_dead_payload(q, &h, dead);
			ret = sn_link_send(q->tx_link, &h, dead_payload, false);
			if (!ret) {
				q->zc_state = SN_ZC_WAIT; q->zc_offset = 0;
				q->deadline = ktime_get_ns() + sn_ack_timeout_ns(q->attr.timeout);
				if (q->zc_ready_held) {
					/* zc_send_fault: the first ZC_READY arrives only now,
					 * after the retransmit is on the wire. */
					q->zc_ready_held = false;
					q->zc_state = SN_ZC_SENDING;
				}
			}
			break;
		case SN_ZC_SENDING:
			/* One outbound burst at a time: a zero-copy READ response owns the
			 * data TX ring until its READ_ACK. A burst that has already started
			 * queueing always finishes, so neither side can wait on the other.
			 * A response whose link died holds nothing on any live ring and
			 * waits for the requester's next attempt, which may itself wait
			 * for this burst to land: it does not hold the ring. */
			if (!q->zc_offset && sn_response_zc(q) && q->resp_link) { ret = 0; break; }
			{
				u32 queued = q->zc_offset, framed = q->stripe_offset;

				if (!q->zc_tx_moved_ns) q->zc_tx_moved_ns = now;
				/* A striped operation feeds both rings in the same pass;
				 * it is sent once both parts are queued. */
				ret = sn_data_send_burst(q->tx_link, q);
				if (!ret || ret == -EAGAIN) {
					int stripe = sn_stripe_send(d, q);

					if (stripe && (stripe != -EAGAIN || !ret))
						ret = stripe;
				}
				if (q->zc_offset != queued || q->stripe_offset != framed) {
					q->zc_tx_moved_ns = now; q->zc_tx_stall_noted = false;
				} else if (ret == -EAGAIN && !q->zc_tx_stall_noted &&
					   now - q->zc_tx_moved_ns >= SN_BURST_STALL_NS) {
					q->zc_tx_stall_noted = true;
					d->zc_burst_stalls++;
					sn_stall_snapshot(d, q, SN_SNAP_BURST);
				}
			}
			if (!ret) {
				q->zc_state = SN_ZC_SENT; q->outgoing_sent = true;
				q->deadline = ktime_get_ns() + sn_ack_timeout_ns(q->attr.timeout);
			}
			break;
		default:
			ret = 0; break;
		}
		if (ret && ret != -EAGAIN) sn_qp_error(q, IB_WC_GENERAL_ERR);
		goto watchdog;
	}
	if (w->opcode == SN_READ) {
		dead_payload = sn_dead_payload(q, &h, dead);
		ret = sn_link_send(q->tx_link, &h, dead_payload, false);
	} else {
		ret = sn_fragments_send(q->tx_link, &h, q->outgoing, &q->outgoing_offset, false);
	}
	if (!ret) {
		q->outgoing_sent = true;
		q->deadline = ktime_get_ns() + sn_ack_timeout_ns(q->attr.timeout);
	} else if (ret != -EAGAIN) sn_qp_error(q, IB_WC_GENERAL_ERR);
watchdog:
	if (q && ((q->sq_count && now >= q->progress_deadline) ||
	    (q->receive.active && now >= q->assembly_deadline) ||
	    (q->response_active && !sn_ready(&d->ready) && now >= q->response_deadline)))
		sn_qp_error(q, IB_WC_RETRY_EXC_ERR);
}
