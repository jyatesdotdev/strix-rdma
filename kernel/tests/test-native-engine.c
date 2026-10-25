/* SPDX-License-Identifier: GPL-2.0-only */
/* Executes the production protocol.c with an in-memory transport and explicit
 * MR/CQ/time adapters. This is NOT a kernel, uverbs, DMA or lifetime test. The
 * independent real target-kernel build remains mandatory. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "../verbs/native_order.h"
#define STRIX_NHI_H
#define SN_RING_SIZE 64
#define SN_CONTROL_RESERVE 8
#define SN_CONTROL_BYTES 112
#define SN_HELLO_INTERVAL_NS 100000000ULL
#define SN_BIND_INTERVAL_NS 100000000ULL
#define SN_SNAP_TIMEOUT (-1)
#define SN_SNAP_BURST (-2)
#define SN_BURST_STALL_NS 10000000ULL
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define U64_MAX UINT64_MAX
#define IB_ACCESS_LOCAL_WRITE 1
#define IB_ACCESS_REMOTE_WRITE 2
#define IB_ACCESS_REMOTE_READ 4
#define IB_QPS_RTR 2
#define IB_QPS_RTS 3
#define IB_QPS_ERR 6
#define IB_SEND_SIGNALED 2
#define lockdep_assert_held(x) ((void)(x))
static unsigned int warnings;
#define WARN_ON_ONCE(x) ((x) ? (warnings++, 1) : 0)
typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
enum ib_wc_status { IB_WC_SUCCESS, IB_WC_GENERAL_ERR, IB_WC_RNR_RETRY_EXC_ERR,
	IB_WC_REM_ACCESS_ERR, IB_WC_REM_INV_REQ_ERR, IB_WC_LOC_PROT_ERR,
	IB_WC_LOC_LEN_ERR, IB_WC_RETRY_EXC_ERR };
struct sn_device;
struct sn_link;
struct sn_mr { u8 *data; u64 base; u32 size, key, access, users; };
struct sn_wqe { struct sn_mr *mr; u64 id, address, remote_address; u32 length, rkey, opcode, flags, imm; };
/* Room for the largest zero-copy message; calloc keeps untouched pages free. */
#define TEST_MR_BYTES SN_MAX_MESSAGE
struct sn_qp {
	struct { struct sn_device *device; u32 qp_num; } ib;
	struct { u32 qp_state, qp_access_flags, max_dest_rd_atomic, min_rnr_timer,
		rnr_retry, retry_cnt, timeout, dest_qp_num, sq_psn, rq_psn; } attr;
	struct sn_binding binding;
	struct sn_wqe sq[SN_QUEUE_DEPTH], rq[SN_QUEUE_DEPTH];
	unsigned int sq_head, sq_count, rq_head, rq_count;
	u8 *outgoing, *incoming, *read_snapshot, *read_incoming;
	struct sn_assembly receive, read_receive;
	struct sn_header read_request;
	struct sn_mr *remote_mr;
	u64 next_sequence, last_read, deadline, progress_deadline;
	u64 response_deadline, assembly_deadline, credit_revision;
	u32 last_credit, outgoing_offset, response_offset, last_read_length;
	unsigned int retries, rnr_retries, response_retries;
	bool active, outgoing_sent, response_active, response_sent, have_last_read, rnr_wait;
	bool bound, credit_sent, destroying;
	u64 next_bind;
	unsigned int zc_state;
	u32 zc_offset;
	bool zc_expect;
	u32 zc_total, zc_received;
	struct sn_mr *zc_mr;
	u64 zc_address;
	bool zc_read_armed, zc_held, zc_read_staged, response_fallback, zc_read_fault;
	bool zc_read_reply_ready;
	bool send_staged, zc_op;
	u32 attempt;
	struct sn_link *tx_link, *in_link, *zc_link, *resp_link;
	u64 dead_nonce;
	u32 stripe_point, stripe_offset, rx_stripe_point, rx_stripe_received;
	struct sn_mr *rx_stripe_mr;
	u64 rx_stripe_address;
	bool rx_zc_landed;
	u8 zc_send_fault;
	bool zc_ready_held;
	struct sn_header zc_held_header;
	struct sn_link *zc_held_link;
	u64 zc_tx_moved_ns, zc_rx_moved_ns;
	bool zc_tx_stall_noted, zc_rx_stall_noted;
};
struct packet { u8 data[SN_FRAME]; size_t bytes; };
union ib_gid { u8 raw[16]; };
struct sn_link {
	struct sn_device *device;
	unsigned int idx;
	/* v4 link state, as in strix_nhi.h (protocol.c reads and writes these). */
	u64 nonce, peer_nonce;
	bool peer_echoed, hello_due, peer_zdata;
	u8 lstate;
	u64 next_link_hello, last_rx_ns;
	struct sn_header control[SN_CONTROL_SLOTS];
	unsigned int control_head, control_count;
	bool faulted;		/* the platform saw it fail (grouped) */
	bool fault_on_send;	/* model: the next send on it fails, as ring.c marks it */
	u64 tx_moved_ns;	/* last TX completion, or empty -> queued */
	u64 tx_stall_at;	/* the stall already counted */
	/* Model: rings up, rings stopped (quarantine), its TX packet queue. */
	bool ready, stopped;
	struct packet *packets;
	unsigned int *head, *count;
	struct packet own_packets[SN_RING_SIZE];
	unsigned int own_head, own_count;
};
struct sn_down { u64 n, p, next; bool pending; };
struct sn_device {
	struct sn_qp *qp;
	struct sn_readiness ready;
	bool keepalive_due; /* keepalive_us request (main.c) */
	u64 last_activity_ns; /* bounds the keepalive window */
	union ib_gid peer_gid;
	u64 next_hello;
	bool dead;
	struct sn_link *links[SN_MAX_LINKS];
	struct sn_link link_storage[SN_MAX_LINKS];
	bool grouped;		/* rail_group (two-link tests) */
	u64 token_hi, token_lo, peer_token_hi, peer_token_lo, link_quarantines;
	u64 link_silences, attempts_superseded, last_engine_ns, link_faults, link_tx_stalls;
	u64 attempts_restarted;
	struct sn_down downs[SN_DOWN_SLOTS];
	unsigned int down_evict;
	struct sn_mr mr[2];
	struct packet packets[SN_RING_SIZE];
	unsigned int head, count, sends, recvs, errors, placements, read_samples;
	enum ib_wc_status last_error;
	/* Receive completions an RDMA WRITE with immediate produced, in order. */
	u32 imms[64], imm_lens[64]; unsigned int imm_recvs;
	u64 bad_frames, send_bytes, write_bytes, read_bytes;
	u64 zc_bursts, zc_retries, zc_aborts, zc_tx_bursts;
	u64 zc_read_retx, zc_read_dup_inflight, zc_read_rearm, zc_seq_ahead, zc_seq_stale;
	u64 zc_read_dup_posting, zc_read_dup_undrained;
	u64 zc_read_fallback, zc_read_fallback_served;
	u64 zc_fb_wait_midpost, zc_fb_wait_drain, zc_fb_reserve, zc_read_req_drop, zc_resp_retry_exc, zc_resp_start_exc;
	u64 zc_read_ops, zc_read_fault_injected;
	u64 zc_send_ops, zc_send_fault_injected, zc_desc_dup, zc_ack_probe;
	u64 ack_seen, ack_dropped;
	u64 version_mismatch, zc_read_probe;
	u64 zc_send_refused, zc_send_fallback;
	u64 zc_burst_stalls;
	u64 stripe_ops, stripe_tx_bytes, stripe_rx_bytes;
	/* Set when this side's queued burst was stranded by the peer stopping and
	 * restarting its data RX ring underneath it. Observed on hardware: the ring
	 * then never drains and its frames never land, for the rest of the boot. */
	bool zc_tx_stranded;
	/* Round nine (hardware): a one-sided restart of this side's data RX ring
	 * starves the peer's data TX of E2E credits, so nothing it posts afterwards
	 * is ever sent. Opt-in so the SEND/WRITE retry models stay as they were. */
	bool e2e_model, zc_tx_starved;
	unsigned int rx_restarts;
	u64 sched_calls, rnr_sent;
	bool check_ids;
	bool lose_link_down;	/* deliver() drops every SN_LINK_DOWN from this device */
	u32 caps;
	/* Zero-copy model state: peer link, expected-burst landing zone, drop knob.
	 * The landing zone mirrors what the real data ring posts from q->zc_mr. */
	bool peer_zc, zdata, zc_write, zc_read, zc_drop;
	/* Models a data TX ring whose posted burst frames have not been consumed,
	 * so sn_data_tx_drained() reports false and the retry path must defer. */
	bool zc_tx_stuck;
	/* Truncates a burst to this many bytes: the sender believes it queued the whole
	 * message while only part of it lands, which is what makes a receiver's
	 * restart-on-retransmit observable. 0 lands everything. */
	u32 zc_stall_after;
	/* In-flight model. With zc_defer set to a chunk size, sn_data_burst() queues
	 * that many bytes here instead of landing them, so a test can interleave a
	 * descriptor retransmit between posting and arrival. That overlap is the one
	 * thing the atomic model cannot represent, and it is what corrupted zero-copy
	 * WRITE on hardware: a real 2 MiB burst is 512 frames against a 64-slot ring,
	 * so posting is partial and delivery is asynchronous. Payload is copied at
	 * flush time, as the NHI DMAs from the MR when it transmits. 0 = atomic. */
	u32 zc_defer;
	struct {
		struct sn_device *dst;
		struct sn_mr *src;
		u64 src_addr;
		u32 len;
		unsigned int link;	/* sender link index */
	} inflight[64];
	unsigned inflight_count;
	struct sn_device *zc_peer;
	struct sn_mr *zc_land_mr;
	u64 zc_land_addr;
	u32 zc_land_len, zc_land_landed;
	unsigned int zc_land_link;	/* link whose data RX holds the landing */
};
static u64 now;
static u64 ktime_get_ns(void) { return now; }
static struct sn_device *sn_dev(struct sn_device *d) { return d; }
static void sn_qp_error(struct sn_qp *, enum ib_wc_status);
static void sn_engine_reset(struct sn_qp *);
static struct sn_mr *sn_mr_get(struct sn_qp *q, u32 key, u64 address, u32 length, u32 access)
{
	unsigned int i;
	for (i = 0; i < 2; i++) {
		struct sn_mr *m = &q->ib.device->mr[i];
		if (m->key == key && (m->access & access) == access && sn_range(m->base, m->size, address, length)) {
			m->users++; return m;
		}
	}
	return NULL;
}
static void sn_mr_put(struct sn_mr *m) { if (m) { assert(m->users); m->users--; } }
static int sn_mr_copy(struct sn_mr *m, u64 address, void *data, u32 length, bool to_mr)
{
	if (!m) return length ? -EFAULT : 0;	/* a receive with no scatter entry */
	assert(m->users && sn_range(m->base, m->size, address, length));
	if (to_mr) memcpy(m->data + address - m->base, data, length);
	else memcpy(data, m->data + address - m->base, length);
	return 0;
}
static int sn_complete(struct sn_qp *q, struct sn_wqe *w, bool receive, enum ib_wc_status status, u32 length)
{
	struct sn_device *d = q->ib.device;
	(void)length;
	if (d->check_ids && !status)
		assert(w->id == (receive ? d->recvs : d->sends) + 1);
	if (status) { d->last_error = status; d->errors++; }
	else if (receive) {
		d->recvs++;
		if (w->opcode == SN_WRITE_IMM) {
			assert(d->imm_recvs < 64);
			d->imms[d->imm_recvs] = w->imm; d->imm_lens[d->imm_recvs++] = length;
		} else assert(!w->imm);
	}
	else d->sends++;
	return 0;
}
static bool sn_link_local_ready(const struct sn_link *l)
{
	/* One link per device in the kernel today: its readiness is the device's
	 * local readiness (rings, paths, carrier), plus not stopped. */
	return l && l->ready && !l->stopped && !l->device->dead &&
	       sn_local_ready(&l->device->ready);
}
static int sn_link_send(struct sn_link *l, struct sn_header *h, const void *payload, bool control)
{
	struct sn_device *d;
	struct packet *p;
	unsigned int limit = SN_RING_SIZE - 1 - (control ? 0 : SN_CONTROL_RESERVE);
	bool link = h->opcode == SN_LINK_HELLO || h->opcode == SN_LINK_DOWN;
	bool hs = h->opcode >= SN_HELLO && h->opcode <= SN_BIND_ACK;

	if (!sn_link_local_ready(l)) return -ENOLINK;
	if (l->faulted) return -EAGAIN;	/* as ring.c: quarantined at the next pass */
	if (l->fault_on_send) { l->fault_on_send = false; l->faulted = true; return -EAGAIN; }
	d = l->device;
	if (!link && (hs ? !sn_local_ready(&d->ready) : !sn_ready(&d->ready))) return -ENOLINK;
	if (*l->count >= limit) return -EAGAIN;
	if (!*l->count) l->tx_moved_ns = now;	/* the stall clock starts */
	p = &l->packets[(*l->head + *l->count) % SN_RING_SIZE];
	if (h->length) memcpy(p->data + SN_HEADER, payload, h->length);
	assert(!sn_encode(p->data, sizeof(p->data), h));
	p->bytes = SN_HEADER + h->length;
	(*l->count)++;
	return 0; /* Local TX ownership is returned, never peer placement. */
}
/* Quarantine stops the link's rings: its queued frames never go out. */
static void sn_link_stop(struct sn_link *l)
{
	struct sn_device *d = l->device;
	unsigned int i, kept = 0;

	l->stopped = true; *l->count = 0;
	for (i = 0; i < d->inflight_count; i++)		/* TX stop cancels them */
		if (d->inflight[i].link != l->idx) d->inflight[kept++] = d->inflight[i];
	d->inflight_count = kept;
}
static unsigned int sn_link_tx_queued(struct sn_link *l) { return *l->count; }
/* Zero-copy data-plane models; defined after the engine include. */
int sn_data_send_burst(struct sn_link *l, struct sn_qp *q);
int sn_data_response_burst(struct sn_link *l, struct sn_qp *q);
int sn_data_recv_start(struct sn_link *l, struct sn_qp *q);
int sn_data_recv_restart(struct sn_device *d, struct sn_qp *q);
void sn_data_abort(struct sn_device *d);
void sn_stall_snapshot(struct sn_device *d, struct sn_qp *q, int status);
bool sn_data_tx_drained(struct sn_link *l);
void sn_peer_version_mismatch(struct sn_device *d, unsigned int version);
unsigned int sn_zc_read_fault;
unsigned int sn_zc_send_fault;
unsigned int sn_ack_drop;
unsigned int sn_zc_threshold = SN_ZC_SEND_THRESHOLD;
unsigned int sn_stripe_percent, sn_stripe_inflight = 16;
/* Every MR has CPU bytes. */
static const void *sn_mr_cpu(struct sn_mr *m, u64 address) { return m->data + (address - m->base); }
#define READ_ONCE(x) (*(volatile __typeof__(x) *)&(x))
#define WRITE_ONCE(x, v) (*(volatile __typeof__(x) *)&(x) = (v))
#include "../verbs/protocol.c"
/* Modeled zero-copy data plane: one burst copies payload from an explicit source
 * MR straight into the peer's expected-burst landing zone and feeds the engine's
 * byte counter. zc_drop simulates a burst lost on the wire, and frames arriving
 * with no burst armed are dropped, exactly as a data RX ring with nothing posted
 * drops them. The SQ path bursts from the active WQE; a READ response has no WQE
 * and bursts from the source MR the request named. */
/* A frame lands only on a running link pair whose receiving end holds the
 * landing: otherwise it is lost, as on a stopped ring or a ring with nothing
 * posted. */
/* A link's idx is its cable: the two hosts may hold their cables in
 * different slots, as rendezvous order decides on hardware. */
static struct sn_link *by_cable(struct sn_device *d, unsigned int cable)
{
	unsigned int i;

	for (i = 0; i < SN_MAX_LINKS; i++)
		if (d->links[i] && d->links[i]->idx == cable) return d->links[i];
	return NULL;
}
static bool land_ok(struct sn_device *p, unsigned int link)
{
	struct sn_link *pl = by_cable(p, link);

	return p->qp->zc_expect && pl && !pl->stopped && p->zc_land_link == link;
}
static int sn_data_burst(struct sn_device *d, unsigned int link, struct sn_mr *mr, u64 address,
			 u32 total, u32 *offset)
{
	struct sn_device *p = d->zc_peer;
	u32 n = total - *offset;

	assert(p && mr && n <= total);
	d->zc_tx_bursts++;
	if (d->zc_drop) { *offset = total; return 0; }
	/* A starved TX ring accepts the frames and never sends them: the ring reads as
	 * drained until the first post after the starving restart, then never again. */
	if (d->zc_tx_starved || d->zc_tx_stranded) {
		d->zc_tx_stranded = true; *offset = total; return 0;
	}
	if (d->zc_stall_after && n > d->zc_stall_after) n = d->zc_stall_after;
	if (by_cable(d, link)->stopped) return -ENOLINK;
	if (!land_ok(p, link)) { *offset = total; return 0; }
	if (d->zc_defer) {
		unsigned idx = d->inflight_count;

		if (n > d->zc_defer) n = d->zc_defer;
		assert(idx < 64);
		d->inflight[idx].dst = p;
		d->inflight[idx].src = mr;
		d->inflight[idx].src_addr = address + *offset;
		d->inflight[idx].len = n;
		d->inflight[idx].link = link;
		d->inflight_count = idx + 1;
		*offset += n;
		/* Mirrors ring.c: a partial post returns -EAGAIN and the engine stays in
		 * SN_ZC_SENDING to resume from zc_offset on a later pass. */
		return *offset >= total ? 0 : -EAGAIN;
	}
	assert(p->zc_land_mr && n <= p->zc_land_len - p->zc_land_landed);
	memcpy(p->zc_land_mr->data + (p->zc_land_addr - p->zc_land_mr->base) + p->zc_land_landed,
	       mr->data + (address - mr->base) + *offset, n);
	p->zc_land_landed += n;
	sn_engine_zc_bytes(p->qp, n);
	*offset = total;
	return 0;
}
int sn_data_send_burst(struct sn_link *l, struct sn_qp *q)
{
	struct sn_device *d = l->device;
	struct sn_wqe *w = &q->sq[q->sq_head];

	return sn_data_burst(d, l->idx, w->mr, w->address,
			     q->stripe_point ? q->stripe_point : w->length, &q->zc_offset);
}
int sn_data_response_burst(struct sn_link *l, struct sn_qp *q)
{
	struct sn_device *d = l->device;
	return sn_data_burst(d, l->idx, q->remote_mr, q->read_request.address,
			     q->read_request.total, &q->response_offset);
}
int sn_data_recv_start(struct sn_link *l, struct sn_qp *q)
{
	struct sn_device *d;
	assert(l && q->zc_mr);		/* the kernel returns -EINVAL and fails the QP */
	d = l->device;
	d->zc_land_mr = q->zc_mr; d->zc_land_addr = q->zc_address;
	d->zc_land_len = q->zc_total; d->zc_land_landed = 0;
	d->zc_land_link = l->idx;
	return 0;
}
int sn_data_recv_restart(struct sn_device *d, struct sn_qp *q)
{
	(void)q;
	d->rx_restarts++;
	/* Restarting the RX ring under a live peer burst strands it (round 4), and
	 * under the E2E model any one-sided restart starves the peer (round 9). */
	if (d->zc_peer && d->zc_peer->inflight_count) d->zc_peer->zc_tx_stranded = true;
	if (d->zc_peer && d->e2e_model) d->zc_peer->zc_tx_starved = true;
	d->zc_land_landed = 0;
	return 0;
}
void sn_data_abort(struct sn_device *d) { (void)d; }
void sn_stall_snapshot(struct sn_device *d, struct sn_qp *q, int status) { (void)d; (void)q; (void)status; }
/* The version a mismatched frame reported, or 0. */
static unsigned int peer_version_seen;
void sn_peer_version_mismatch(struct sn_device *d, unsigned int version)
{ (void)d; peer_version_seen = version; }
/* Deliver everything a device has queued, in order, into each frame's destination
 * landing zone. A frame whose destination no longer expects a burst is dropped,
 * exactly as a data RX ring with nothing posted drops it. The landing-zone assert
 * is the overshoot the real ring.c harvest loop guards against: if it fires, a
 * superseded attempt's frames were counted into the new one. */
static void flush_inflight(struct sn_device *d)
{
	unsigned i;

	if (d->zc_tx_stranded) { d->inflight_count = 0; return; }

	for (i = 0; i < d->inflight_count; i++) {
		struct sn_device *p = d->inflight[i].dst;
		u32 n = d->inflight[i].len;

		if (!land_ok(p, d->inflight[i].link)) continue;
		assert(p->zc_land_mr && n <= p->zc_land_len - p->zc_land_landed);
		memcpy(p->zc_land_mr->data + (p->zc_land_addr - p->zc_land_mr->base) + p->zc_land_landed,
		       d->inflight[i].src->data + (d->inflight[i].src_addr - d->inflight[i].src->base), n);
		p->zc_land_landed += n;
		sn_engine_zc_bytes(p->qp, n);
	}
	d->inflight_count = 0;
}
bool sn_data_tx_drained(struct sn_link *l)
{
	struct sn_device *d;
	unsigned int i;

	if (!l || l->stopped) return true;	/* a stopped ring holds nothing that can go out */
	d = l->device;
	for (i = 0; i < d->inflight_count; i++)
		if (d->inflight[i].link == l->idx) return false;
	return !d->zc_tx_stuck && !d->zc_tx_stranded;
}
static void sn_qp_error(struct sn_qp *q, enum ib_wc_status status)
{
	struct sn_device *d = q->ib.device;
	d->errors++; d->last_error = status;
	q->attr.qp_state = IB_QPS_ERR; q->bound = false;
	while (q->sq_count) {
		sn_mr_put(q->sq[q->sq_head].mr);
		q->sq_head = (q->sq_head + 1) % SN_QUEUE_DEPTH; q->sq_count--;
	}
	while (q->rq_count) {
		sn_mr_put(q->rq[q->rq_head].mr);
		q->rq_head = (q->rq_head + 1) % SN_QUEUE_DEPTH; q->rq_count--;
	}
	sn_engine_reset(q);
}
static struct sn_device *endpoint(u32 qpn, u32 peer_qpn, u64 sequence, u64 peer_sequence)
{
	struct sn_device *d = calloc(1, sizeof(*d));
	struct sn_qp *q = calloc(1, sizeof(*q));
	unsigned int i;
	assert(d && q);
	d->qp = q; q->ib.device = d;
	q->ib.qp_num = qpn;
	d->ready = (struct sn_readiness){qpn, peer_qpn, peer_qpn, qpn, 1, 1, 1, 1, 1};
	q->binding = (struct sn_binding){qpn, peer_qpn, qpn, peer_qpn, qpn, peer_qpn};
	q->attr.qp_state = IB_QPS_RTS; q->bound = true;
	q->attr.qp_access_flags = 7; q->attr.max_dest_rd_atomic = 1;
	q->attr.min_rnr_timer = 12; q->attr.rnr_retry = q->attr.retry_cnt = 3; q->attr.timeout = 14;
	q->attr.dest_qp_num = peer_qpn; q->attr.sq_psn = sequence; q->attr.rq_psn = peer_sequence;
	d->caps = SN_CAPS_V1;
	d->token_hi = qpn; d->peer_token_hi = peer_qpn;
	{
		struct sn_link *l = &d->link_storage[0];

		l->device = d; l->idx = 0; l->ready = true;
		l->nonce = qpn * 1000 + 1; l->peer_nonce = peer_qpn * 1000 + 1;
		l->peer_echoed = true; l->last_rx_ns = now;
		l->packets = d->packets; l->head = &d->head; l->count = &d->count;
		d->links[0] = l;
	}
	q->outgoing = calloc(1, SN_MESSAGE); q->incoming = calloc(1, SN_MESSAGE);
	q->read_snapshot = calloc(1, SN_MESSAGE); q->read_incoming = calloc(1, SN_MESSAGE);
	assert(q->outgoing && q->incoming && q->read_snapshot && q->read_incoming);
	q->next_sequence = sequence; q->receive.expected = peer_sequence;
	for (i = 0; i < 2; i++) {
		d->mr[i] = (struct sn_mr){calloc(1, TEST_MR_BYTES), (u64)(i + 1) * TEST_MR_BYTES,
			TEST_MR_BYTES, i + 1, 7, 0};
		assert(d->mr[i].data);
	}
	return d;
}
static void release(struct sn_device *d)
{
	unsigned int i;
	sn_qp_error(d->qp, IB_WC_GENERAL_ERR);
	for (i = 0; i < 2; i++) { assert(!d->mr[i].users); free(d->mr[i].data); }
	free(d->qp->outgoing); free(d->qp->incoming); free(d->qp->read_snapshot);
	free(d->qp->read_incoming); free(d->qp); free(d);
}
static void post(struct sn_device *d, u32 opcode, u32 length)
{
	struct sn_qp *q = d->qp;
	struct sn_wqe *w;
	assert(q->sq_count < SN_QUEUE_DEPTH);
	w = &q->sq[(q->sq_head + q->sq_count++) % SN_QUEUE_DEPTH];
	*w = (struct sn_wqe){&d->mr[0], q->sq_count, d->mr[0].base + (q->sq_count - 1) * SN_MESSAGE,
		opcode == SN_SEND ? 0 : d->mr[1].base, length, opcode == SN_SEND ? 0 : 2, opcode, IB_SEND_SIGNALED, 0};
	w->mr->users++;
	q->progress_deadline = now + 30000000000ULL;
}
static void receive(struct sn_device *d, u32 length)
{
	struct sn_qp *q = d->qp;
	struct sn_wqe *w;
	assert(q->rq_count < SN_QUEUE_DEPTH);
	w = &q->rq[(q->rq_head + q->rq_count++) % SN_QUEUE_DEPTH];
	*w = (struct sn_wqe){.mr = &d->mr[1], .id = q->rq_count,
		.address = d->mr[1].base + (q->rq_count - 1) * SN_MESSAGE, .length = length};
	w->mr->users++;
}
/* Fault injection acts on encoded production packets, after local completion. */
static void deliver(struct sn_device *from, struct sn_device *to, int *drop_opcode)
{
	unsigned int i;

	for (i = 0; i < SN_MAX_LINKS; i++) {
		struct sn_link *fl = from->links[i], *tl;

		if (!fl) continue;
		tl = by_cable(to, fl->idx);
		while (*fl->count) {
			struct packet *p = &fl->packets[*fl->head];
			if (drop_opcode && *drop_opcode == p->data[8]) *drop_opcode = 0;
			else if (from->lose_link_down && p->data[8] == SN_LINK_DOWN) ;
			/* A stopped receiving link takes nothing; a faulted one is
			 * no longer harvested and its ring stops at quarantine. */
			else if (tl && !tl->stopped && !tl->faulted) sn_engine_receive(to, tl, p->data, p->bytes);
			*fl->head = (*fl->head + 1) % SN_RING_SIZE; (*fl->count)--;
			fl->tx_moved_ns = now;		/* TX completion */
		}
	}
}
static void step(struct sn_device *a, struct sn_device *b, int *drop_a, int *drop_b)
{
	now += 1000000;
	sn_engine_progress(a); sn_engine_progress(b);
	deliver(a, b, drop_a); deliver(b, a, drop_b);
}
static void test_send(void)
{
	struct sn_device *a = endpoint(10, 20, 100, 200), *b = endpoint(20, 10, 200, 100);
	unsigned int i;
	int drop_ack = SN_ACK;
	memset(a->mr[0].data, 0x5a, SN_MESSAGE);
	receive(b, SN_MESSAGE); post(a, SN_SEND, SN_MESSAGE);
	sn_engine_progress(a);
	assert(a->count && !a->sends && !b->recvs && a->mr[0].users == 1);
	for (i = 0; i < 1000 && !a->sends; i++) step(a, b, NULL, &drop_ack);
	assert(a->sends == 1 && b->recvs == 1 && !a->errors && !b->errors);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
	assert(!a->mr[0].users && !b->mr[1].users);
	assert(b->send_bytes == SN_MESSAGE);
	release(a); release(b);
	puts("ok 1 - actual protocol SEND: local TX is not success; lost ACK replays once");
}
static void test_write_read(void)
{
	struct sn_device *a = endpoint(10, 20, 100, 200), *b = endpoint(20, 10, 200, 100);
	unsigned int i;
	int drop_ack = SN_ACK;
	bool changed = false;
	memset(a->mr[0].data, 0x37, SN_MESSAGE);
	post(a, SN_WRITE, SN_MESSAGE);
	for (i = 0; i < 1000 && !a->sends; i++) {
		step(a, b, NULL, &drop_ack);
		if (!changed && b->qp->receive.have_replay) {
			memset(b->mr[1].data, 0x68, SN_MESSAGE); changed = true;
		}
	}
	assert(changed && !a->errors && !b->errors && a->sends == 1 && !b->recvs);
	for (i = 0; i < SN_MESSAGE; i++) assert(b->mr[1].data[i] == 0x68);
	/* The READ must retain its first snapshot even when source memory changes
	 * and the first READ response fragment is lost. */
	changed = false; drop_ack = SN_READ_REPLY;
	post(a, SN_READ, SN_MESSAGE);
	for (i = 0; i < 1000 && a->sends < 2; i++) {
		step(a, b, NULL, &drop_ack);
		if (!changed && b->qp->read_request.opcode == SN_READ) {
			memset(b->mr[1].data, 0x91, SN_MESSAGE); changed = true;
		}
	}
	assert(a->sends == 2 && changed && !a->errors && !b->errors);
	for (i = 0; i < SN_MESSAGE; i++) assert(a->mr[0].data[i] == 0x68);
	for (i = 0; i < 5; i++) step(a, b, NULL, NULL);
	assert(!b->qp->response_active && a->sends == 2);
	assert(b->write_bytes == SN_MESSAGE && a->read_bytes == SN_MESSAGE);
	release(a); release(b);
	puts("ok 2 - actual WRITE replay does not rewrite; READ retry returns original snapshot");
}
static void test_failures(void)
{
	struct sn_device *a = endpoint(10, 20, 100, 200), *b = endpoint(20, 10, 200, 100);
	unsigned int i;
	post(a, SN_SEND, 1);
	for (i = 0; i < 100 && !a->errors; i++) step(a, b, NULL, NULL);
	assert(a->last_error == IB_WC_RNR_RETRY_EXC_ERR && !a->sends && !b->recvs);
	release(a); release(b);
	a = endpoint(10, 20, 100, 200); b = endpoint(20, 10, 200, 100);
	b->qp->attr.qp_access_flags = 0;
	post(a, SN_READ, 1);
	for (i = 0; i < 100 && !a->errors; i++) step(a, b, NULL, NULL);
	assert(a->last_error == IB_WC_REM_ACCESS_ERR && !a->sends);
	release(a); release(b);
	a = endpoint(10, 20, 100, 200); b = endpoint(20, 10, 200, 100);
	post(a, SN_SEND, 1); receive(b, 1);
	b->qp->binding.peer_generation++;
	for (i = 0; i < 1000 && !a->errors; i++) step(a, b, NULL, NULL);
	assert(a->last_error == IB_WC_RETRY_EXC_ERR && !a->sends && !b->recvs);
	release(a); release(b);
	puts("ok 3 - actual RNR exhaustion, disabled READ permission and stale-generation timeout");
}
static void test_gating_window(void)
{
	struct sn_device *a = endpoint(10, 20, 100, 200), *b = endpoint(20, 10, 200, 100);
	unsigned int i;
	a->check_ids = b->check_ids = true;
	for (i = 0; i < 4; i++) {
		memset(a->mr[0].data + i * SN_MESSAGE, 0x30 + i, SN_MESSAGE);
		memset(b->mr[0].data + i * SN_MESSAGE, 0x40 + i, SN_MESSAGE);
		receive(a, SN_MESSAGE); receive(b, SN_MESSAGE);
		post(a, SN_SEND, SN_MESSAGE); post(b, SN_SEND, SN_MESSAGE);
	}
	a->ready.paths_active = 0;
	sn_engine_progress(a); assert(!a->count);
	a->ready.paths_active = 1;
	for (i = 0; i < 1000 && (a->sends < 4 || b->sends < 4); i++) step(a, b, NULL, NULL);
	assert(a->sends == 4 && b->sends == 4 && a->recvs == 4 && b->recvs == 4);
	assert(!memcmp(a->mr[1].data, b->mr[0].data, TEST_MR_BYTES));
	assert(!memcmp(b->mr[1].data, a->mr[0].data, TEST_MR_BYTES));
	assert(!a->errors && !b->errors);
	release(a); release(b);
	puts("ok 4 - no TX before activated readiness; bidirectional four by 2 MiB queue progress");
}
/* v4: a scripted request without an attempt is attempt 1, and a scripted
 * READY answers attempt 1 (tests that exercise attempts set them). */
static void v4_attempt(struct sn_header *h)
{
	switch (h->opcode) {
	case SN_SEND: case SN_WRITE: case SN_WRITE_IMM: case SN_READ_REPLY: case SN_READ:
	case SN_ZC_SEND: case SN_ZC_WRITE: case SN_ZC_WRITE_IMM: case SN_ZC_READ:
	case SN_STRIPE: case SN_READ_PROBE:
		if (!h->ack_sequence) h->ack_sequence = 1;
		break;
	case SN_ZC_READY:
		if (!h->offset) h->offset = 1;
		break;
	}
}
/* Peer-scripted frames for the QP created by endpoint(10, 20, ...). */
static void inject(struct sn_device *to, struct sn_header h, const u8 *payload)
{
	u8 frame[SN_FRAME];
	h.src_qpn = 20; h.dst_qpn = 10; h.src_generation = 20; h.dst_generation = 10;
	h.src_epoch = 20; h.dst_epoch = 10;
	v4_attempt(&h);
	if (h.length) memcpy(frame + SN_HEADER, payload, h.length);
	assert(!sn_encode(frame, sizeof(frame), &h));
	sn_engine_receive(to, to->links[0], frame, SN_HEADER + h.length);
}
static void test_control_overflow(void)
{
	struct sn_device *a = endpoint(10, 20, 100, 200);
	struct sn_qp *q = a->qp;
	struct sn_header h;
	u8 byte = 0x42;
	unsigned int i;
	q->attr.qp_access_flags = 0; /* SEND-only INIT access flags */
	post(a, SN_READ, 1);
	sn_engine_progress(a);
	assert(q->active && q->sq_count == 1 && q->next_sequence == 100);
	a->count = 0;
	/* One receive batch, no progress drain: 16 distinct rejected WRITEs fill
	 * the control queue before the matching READ reply arrives. */
	for (i = 0; i < 16; i++) {
		memset(&h, 0, sizeof(h));
		h.opcode = SN_WRITE; h.sequence = 200 + i; h.total = h.length = 1; h.rkey = 99;
		inject(a, h, &byte);
	}
	assert(a->links[0]->control_count == 16 && q->attr.qp_state == IB_QPS_RTS && !a->errors);
	memset(&h, 0, sizeof(h));
	h.opcode = SN_READ_REPLY; h.sequence = 100; h.total = h.length = 1;
	inject(a, h, &byte);
	assert(q->attr.qp_state == IB_QPS_ERR && a->errors == 1);
	assert(!q->sq_count && !a->sends && q->next_sequence == 100 && !warnings);
	assert(a->links[0]->control_count == 16 && !a->mr[0].users);
	/* Defense in depth: completing a flushed SQ is refused, not underflowed. */
	sn_send_complete(q);
	assert(warnings == 1 && !q->sq_count && !a->sends && q->next_sequence == 100);
	warnings = 0;
	release(a);
	puts("ok 5 - full control queue fails the READ requester once; no post-flush completion or SQ underflow");
}
static void raw_inject(struct sn_device *to, struct sn_header h)
{
	u8 frame[SN_FRAME];
	v4_attempt(&h);
	assert(!sn_encode(frame, sizeof(frame), &h));
	sn_engine_receive(to, to->links[0], frame, SN_HEADER);
}
static void test_handshake(void)
{
	struct sn_device *a = endpoint(10, 20, 100, 200), *b = endpoint(20, 10, 200, 100);
	struct sn_header h;
	unsigned int i;

	/* Both sides start with local-only readiness: no session, QP unbound. */
	a->ready = (struct sn_readiness){7, 0, 0, 0, 1, 1, 1, 0, 1};
	b->ready = (struct sn_readiness){9, 0, 0, 0, 1, 1, 1, 0, 1};
	a->qp->bound = b->qp->bound = false;
	a->qp->binding.local_generation = 0xaa; b->qp->binding.local_generation = 0xbb;
	a->qp->binding.peer_generation = b->qp->binding.peer_generation = 0;
	a->qp->binding.peer_qpn = b->qp->binding.peer_qpn = 0;
	a->qp->binding.peer_epoch = b->qp->binding.peer_epoch = 0;

	/* No handshake traffic until local paths are up. */
	a->ready.paths_active = 0;
	sn_engine_progress(a);
	assert(!a->count);
	a->ready.paths_active = 1;

	/* The full exchange completes on its own: HELLO, ACKs, BIND, ACKs. */
	for (i = 0; i < 64 && !(sn_ready(&a->ready) && sn_ready(&b->ready) &&
	     a->qp->bound && b->qp->bound); i++) step(a, b, NULL, NULL);
	assert(sn_ready(&a->ready) && sn_ready(&b->ready));
	assert(a->qp->bound && b->qp->bound);
	assert(a->qp->binding.peer_epoch == 9 && b->qp->binding.peer_epoch == 7);
	assert(a->qp->binding.peer_generation == 0xbb &&
	       b->qp->binding.peer_generation == 0xaa);
	assert(a->qp->binding.peer_qpn == 20 && b->qp->binding.peer_qpn == 10);

	/* A stale BIND_ACK echo never re-pairs an already bound QP. */
	h = (struct sn_header){0};
	h.opcode = SN_BIND_ACK; h.src_qpn = 20; h.dst_qpn = 10;
	h.src_generation = 0xbb; h.dst_generation = 0xdead;
	h.src_epoch = 9; h.dst_epoch = 7; h.sequence = 200; h.ack_sequence = 100;
	raw_inject(a, h);
	assert(a->qp->binding.peer_generation == 0xbb && !a->errors);

	/* A peer restart (new epoch) resets reciprocal readiness and fails the
	 * bound QP; the new epoch is adopted so the session can re-form. */
	h = (struct sn_header){0};
	h.opcode = SN_HELLO; h.src_epoch = 0x55; h.total = SN_CAPS_V1;
	raw_inject(a, h);
	assert(!a->ready.peer_ready && !a->ready.peer_echo);
	assert(a->ready.peer_epoch == 0x55);
	assert(a->qp->attr.qp_state == IB_QPS_ERR);

	/* The session re-forms with the new epoch; the errored QP cannot re-pair. */
	for (i = 0; i < 200 && !sn_ready(&a->ready); i++) step(a, b, NULL, NULL);
	assert(sn_ready(&a->ready) && a->qp->attr.qp_state == IB_QPS_ERR);
	release(a); release(b);
	puts("ok 6 - wire handshake: HELLO readiness, BIND pairing, stale rejection, epoch reset");
}
static struct sn_device *zc_pair(struct sn_device **b)
{
	struct sn_device *a = endpoint(10, 20, 100, 200);
	*b = endpoint(20, 10, 200, 100);
	a->peer_zc = (*b)->peer_zc = true;
	a->zdata = (*b)->zdata = true;
	/* Zero-copy WRITE has a kill-switch in the driver (module param zc_write,
	 * latched into sn_device::zc_write when the data plane comes up). The suite
	 * exercises the enabled path; the switched-off case is asserted separately. */
	a->zc_write = (*b)->zc_write = true;
	/* Zero-copy READ has the same kill-switch (module param zc_read); the
	 * switched-off case is asserted too. */
	a->zc_read = (*b)->zc_read = true;
	a->caps = (*b)->caps = SN_CAPS_V2;
	a->zc_peer = *b; (*b)->zc_peer = a;
	return a;
}
static void test_zc(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int i;

	memset(a->mr[0].data, 0x5a, SN_MESSAGE);
	receive(b, SN_MESSAGE); post(a, SN_SEND, SN_MESSAGE);
	sn_engine_progress(a);
	assert(a->count && !a->sends && !b->recvs && a->mr[0].users == 1 && a->qp->zc_state == SN_ZC_WAIT);
	for (i = 0; i < 1000 && !a->sends; i++) step(a, b, NULL, NULL);
	assert(a->sends == 1 && b->recvs == 1 && !a->errors && !b->errors);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
	assert(!a->mr[0].users && !b->mr[1].users);
	assert(b->send_bytes == SN_MESSAGE);
	release(a); release(b);
	puts("ok 7 - zero-copy burst: descriptor, ZC_READY, header-less payload, single ACK");
}
static void test_zc_rnr(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int i;

	memset(a->mr[0].data, 0x6b, SN_MESSAGE);
	post(a, SN_SEND, SN_MESSAGE);
	step(a, b, NULL, NULL); /* descriptor out; b queues RNR (no WQE yet) */
	receive(b, SN_MESSAGE);
	for (i = 0; i < 100 && !a->sends; i++) step(a, b, NULL, NULL);
	assert(a->sends == 1 && b->recvs == 1 && !a->errors && !b->errors);
	assert(a->qp->rnr_retries == 1);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
	release(a); release(b);
	puts("ok 8 - zero-copy RNR: descriptor waits, burst follows the posted receive");
}
static void test_zc_retry_ready(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	int drop_ready = SN_ZC_READY;
	unsigned int i;

	memset(a->mr[0].data, 0x7c, SN_MESSAGE);
	receive(b, SN_MESSAGE); post(a, SN_SEND, SN_MESSAGE);
	for (i = 0; i < 2000 && !a->sends; i++) step(a, b, NULL, &drop_ready);
	assert(a->sends == 1 && b->recvs == 1 && !a->errors && !b->errors);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
	assert(b->zc_desc_dup == 1 && !b->rx_restarts && a->zc_tx_bursts == 1);
	release(a); release(b);
	puts("ok 9 - lost ZC_READY: descriptor retransmit answered again, no ring restart, completes");
}
/* Lose the zero-copy burst of one SEND or WRITE outright: the sender reaches
 * SENT with every frame gone. E2E hardware cannot do this -- it transmits only into
 * posted receive buffers -- and recovering would need the receiver's landing zone
 * re-posted, i.e. the one-sided ring restart that starves the peer. So the sender
 * never re-bursts: it probes for the ACK, the receiver never counts the burst, and
 * the operation fails loudly instead of completing. */
static void zc_lost_burst(u32 opcode)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int i;

	memset(a->mr[0].data, 0x8d, SN_MESSAGE);
	if (opcode == SN_SEND) receive(b, SN_MESSAGE);
	post(a, opcode, SN_MESSAGE);
	sn_engine_progress(a);			/* descriptor */
	deliver(a, b, NULL);
	sn_engine_progress(b);			/* ZC_READY */
	deliver(b, a, NULL);
	assert(a->qp->zc_state == SN_ZC_SENDING);
	a->zc_drop = true;
	sn_engine_progress(a);			/* the burst, lost */
	a->zc_drop = false;
	assert(a->qp->zc_state == SN_ZC_SENT && a->zc_tx_bursts == 1 && !b->qp->zc_received);
	for (i = 0; i < 2000 && !a->sends && !a->errors; i++) step(a, b, NULL, NULL);
	assert(!a->sends && a->errors == 1 && a->last_error == IB_WC_RETRY_EXC_ERR);
	assert(a->zc_tx_bursts == 1 && a->zc_ack_probe && !b->rx_restarts);
	assert(!b->errors && !b->recvs && !b->send_bytes && !b->write_bytes);
	release(a); release(b);
}
static void test_zc_retry_burst(void)
{
	zc_lost_burst(SN_SEND);
	puts("ok 10 - lost SEND burst: ACK probes, no second burst, no ring restart, fails loudly");
}
static void test_zc_fallback(void)
{
	struct sn_device *a = endpoint(10, 20, 100, 200), *b = endpoint(20, 10, 200, 100);
	unsigned int i;

	memset(a->mr[0].data, 0x5a, SN_MESSAGE);
	receive(b, SN_MESSAGE); post(a, SN_SEND, SN_MESSAGE);
	for (i = 0; i < 1000 && !a->sends; i++) step(a, b, NULL, NULL);
	assert(a->sends == 1 && b->recvs == 1 && !a->errors && !b->errors);
	assert(!b->zc_land_mr);
	release(a); release(b);
	puts("ok 11 - no ZDATA capability: large SEND stays on the staged path");
}
static void test_zc_write(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	const struct packet *desc;
	struct sn_header got;
	unsigned int i;

	memset(a->mr[0].data, 0x5a, SN_MESSAGE);
	post(a, SN_WRITE, SN_MESSAGE);
	sn_engine_progress(a);
	assert(a->count && !a->sends && !b->recvs && a->mr[0].users == 1 && a->qp->zc_state == SN_ZC_WAIT);
	/* The descriptor must name the responder MR: unlike a ZC SEND it carries
	 * address+rkey, and it carries no payload of its own. It is the last frame
	 * queued by this pass, after the credit hint. */
	desc = &a->packets[(a->head + a->count - 1) % SN_RING_SIZE];
	assert(!sn_decode(&got, desc->data, desc->bytes));
	assert(got.opcode == SN_ZC_WRITE && got.total == SN_MESSAGE && got.sequence == 100 &&
	       !got.length && !got.offset && !got.status && got.ack_sequence == 1 &&
	       got.rkey == 2 && got.address == a->mr[1].base);
	for (i = 0; i < 1000 && !a->sends; i++) step(a, b, NULL, NULL);
	assert(a->sends == 1 && !b->recvs && !a->errors && !b->errors);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
	/* One landed burst, so exactly one ACK; the remote MR reference is retired
	 * and the receive queue was never touched. */
	assert(b->zc_bursts == 1 && b->write_bytes == SN_MESSAGE && !b->send_bytes);
	assert(!a->mr[0].users && !b->mr[1].users && !b->qp->rq_count && !b->qp->remote_mr);
	assert(b->qp->receive.have_replay && b->qp->receive.replay.opcode == SN_ZC_WRITE &&
	       b->qp->receive.replay_status == SN_OK);
	release(a); release(b);
	puts("ok 12 - zero-copy WRITE burst: descriptor rkey/address, ZC_READY, payload at the remote address, single ACK");
}
static void test_zc_write_retry_ready(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	int drop_ready = SN_ZC_READY;
	unsigned int i;

	memset(a->mr[0].data, 0x7c, SN_MESSAGE);
	post(a, SN_WRITE, SN_MESSAGE);
	for (i = 0; i < 2000 && !a->sends; i++) step(a, b, NULL, &drop_ready);
	assert(a->sends == 1 && !b->recvs && !a->errors && !b->errors);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
	assert(b->zc_bursts == 1 && b->write_bytes == SN_MESSAGE && !b->mr[1].users);
	assert(b->zc_desc_dup == 1 && !b->rx_restarts && a->zc_tx_bursts == 1);
	release(a); release(b);
	puts("ok 13 - lost ZC_WRITE READY: descriptor retransmit answered again, no ring restart, completes");
}
static void test_zc_write_retry_burst(void)
{
	zc_lost_burst(SN_WRITE);
	puts("ok 14 - lost WRITE burst: ACK probes, no second burst, no ring restart, fails loudly");
}
/* The retry that restarts a burst must not fire while burst frames are still
 * queued on the data TX ring. The peer zeroes zc_received when the retransmitted
 * descriptor lands, so frames from the superseded attempt would be counted into
 * the new one: the byte count overshoots and a buffer assembled from two attempts
 * completes as IBV_WC_SUCCESS. The guard defers instead, bounded by the retry
 * budget so a ring that never drains fails the QP rather than spinning. */
static void test_zc_retry_waits_for_drain(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int i;

	memset(a->mr[0].data, 0x9e, SN_MESSAGE);
	post(a, SN_WRITE, SN_MESSAGE);
	sn_engine_progress(a);
	deliver(a, b, NULL);
	/* sn_ack() queues into the control queue, which only reaches the packet ring
	 * on the responder's next progress -- so b must be stepped before its
	 * ZC_READY can be delivered. The step()-driven tests self-correct here. */
	sn_engine_progress(b);
	deliver(b, a, NULL);			/* ZC_READY -> requester goes SENDING */
	sn_engine_progress(a);			/* burst posted: requester now in SENT */
	sn_engine_progress(b);			/* responder counts bytes, retires the MR */
	/* step() would complete the whole exchange in one pass, so drive the states
	 * by hand to observe the transient SN_ZC_SENT the guard keys on. */
	assert(a->qp->zc_state == SN_ZC_SENT && a->qp->outgoing_sent);
	assert(b->write_bytes == SN_MESSAGE && b->zc_bursts == 1);

	/* Drop the completion ACK so the requester keeps waiting, and refuse to drain.
	 * The engine must keep deferring: no descriptor retransmit, no second burst,
	 * and the payload that already landed must never be counted twice. */
	{ int drop_ack = SN_ACK; deliver(b, a, &drop_ack); }
	a->zc_tx_stuck = true;
	for (i = 0; i < 500 && !a->errors; i++) {
		now += 1000000;
		sn_engine_progress(a);
		assert(b->write_bytes == SN_MESSAGE);
	}
	assert(a->errors == 1 && a->last_error == IB_WC_RETRY_EXC_ERR);
	assert(!a->sends && a->zc_retries == 0);
	release(a); release(b);
	puts("ok 17 - a timed-out burst waits for the data TX ring to drain; a ring that never drains fails the QP");
}
static void test_zc_read(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	const struct packet *desc;
	struct sn_header got;
	unsigned int i;

	memset(b->mr[1].data, 0x5a, SN_MESSAGE);
	post(a, SN_READ, SN_MESSAGE);
	sn_engine_progress(a);
	/* A READ requester already knows its landing zone, so it arms its own data RX
	 * before the descriptor goes out: no SN_ZC_READY round trip, and no burst state
	 * of its own because this side queues no payload. */
	assert(a->zc_land_mr == &a->mr[0] && a->zc_land_addr == a->mr[0].base &&
	       a->zc_land_len == SN_MESSAGE && !a->zc_land_landed);
	assert(a->qp->zc_expect && a->qp->zc_read_armed && a->qp->zc_state == SN_ZC_NONE);
	assert(a->count && !a->sends && a->mr[0].users == 1 && !b->zc_tx_bursts);
	/* The descriptor names the responder's source MR, exactly as a staged SN_READ
	 * does, and carries no payload of its own. It is the last frame this pass
	 * queued, after the credit hint. */
	desc = &a->packets[(a->head + a->count - 1) % SN_RING_SIZE];
	assert(!sn_decode(&got, desc->data, desc->bytes));
	assert(got.opcode == SN_ZC_READ && got.total == SN_MESSAGE && got.sequence == 100 &&
	       !got.length && !got.offset && !got.status && got.ack_sequence == 1 &&
	       got.rkey == 2 && got.address == b->mr[1].base);
	for (i = 0; i < 1000 && !a->sends; i++) step(a, b, NULL, NULL);
	assert(a->sends == 1 && !a->recvs && !b->recvs && !a->errors && !b->errors);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
	assert(a->zc_bursts == 1 && a->read_bytes == SN_MESSAGE && !a->write_bytes);
	/* The requester disarms its landing zone at the completing count. */
	assert(!a->qp->zc_expect && !a->qp->zc_read_armed && !a->qp->zc_mr);
	/* The READ_ACK is what releases the responder: until it lands the responder
	 * still owes a response and still holds the source MR. */
	assert(b->zc_tx_bursts == 1 && b->qp->response_active && b->qp->remote_mr == &b->mr[1]);
	for (i = 0; i < 5; i++) step(a, b, NULL, NULL);
	assert(!b->qp->remote_mr && !b->qp->response_active && !b->mr[1].users);
	assert(!a->mr[0].users && a->sends == 1 && !a->errors && !b->errors);
	release(a); release(b);
	puts("ok 18 - zero-copy READ: descriptor names the source, no ZC_READY, payload lands in the requester's MR");
}
static void test_zc_read_retry_burst(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int i;

	memset(b->mr[1].data, 0x8d, SN_MESSAGE);
	post(a, SN_READ, SN_MESSAGE);
	sn_engine_progress(a);
	deliver(a, b, NULL);
	/* The responder commits the request at once and retains the source MR: it
	 * bursts from it, so unlike the staged path it cannot copy and drop. */
	assert(b->qp->response_active && !b->qp->response_sent &&
	       b->qp->remote_mr == &b->mr[1] && b->mr[1].users == 1);
	assert(b->qp->receive.have_replay && b->qp->receive.replay.opcode == SN_ZC_READ &&
	       b->qp->receive.replay_status == SN_OK);
	b->zc_drop = true;
	sn_engine_progress(b);
	b->zc_drop = false;
	assert(b->qp->response_sent && b->zc_tx_bursts == 1 && !a->zc_bursts);
	/* The requester never sees the completing count. A burst lost on the wire
	 * cannot happen on E2E hardware -- the data hop is lossless -- and the only
	 * way to reclaim the posted landing zone it leaves behind is a one-sided RX
	 * ring restart, which starves the peer's TX (hardware round nine). So the
	 * requester falls back, the responder serves the staged reply, never bursting
	 * again, and the READ then fails loudly: no completion, no ring restart, and
	 * the half-assembled zone is never handed back as success. */
	for (i = 0; i < 2000 && !a->sends && !a->errors; i++) step(a, b, NULL, NULL);
	assert(!a->sends && a->errors == 1 && a->last_error == IB_WC_RETRY_EXC_ERR);
	assert(!a->recvs && !b->recvs && !b->errors && !a->rx_restarts);
	assert(!a->zc_bursts && !a->read_bytes && b->zc_tx_bursts == 1);
	assert(a->zc_read_fallback == 1 && b->zc_read_fallback_served == 1);
	release(a); release(b);

	/* A response truncated on the wire: half of it landed. The old recovery flushed
	 * the landing zone and re-burst from zero, which needs the RX ring restarted
	 * under a possibly live burst. Nothing bursts again and nothing restarts: the
	 * half that never lands keeps the zone from being disarmed, so the READ fails
	 * loudly rather than reclaim the zone one-sided. */
	a = zc_pair(&b);
	memset(b->mr[1].data, 0x9e, SN_MESSAGE);
	post(a, SN_READ, SN_MESSAGE);
	sn_engine_progress(a);
	deliver(a, b, NULL);
	b->zc_stall_after = SN_MESSAGE / 2;
	sn_engine_progress(b);
	b->zc_stall_after = 0;
	assert(b->qp->response_sent && a->zc_land_landed == SN_MESSAGE / 2 && !a->sends);
	for (i = 0; i < 2000 && !a->sends && !a->errors; i++) step(a, b, NULL, NULL);
	assert(!a->sends && a->errors == 1 && a->last_error == IB_WC_RETRY_EXC_ERR);
	assert(!b->errors && !a->zc_bursts && !a->rx_restarts);
	assert(!a->read_bytes && b->zc_tx_bursts == 1);
	assert(a->zc_read_fallback == 1 && b->zc_read_fallback_served == 1);
	release(a); release(b);
	puts("ok 19 - lost zero-copy READ response: staged fallback, no second burst, no ring restart, fails loudly");
}
/* The response retry is the zero-copy READ's exposed replay path: the responder is
 * the burst sender, so it must not restart a burst while frames from the
 * superseded attempt are still queued. The requester cannot recall them and would
 * count them into the new attempt. Same guard as the SQ path, same bounded budget. */
static void test_zc_read_retry_waits_for_drain(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	int drop_ack = SN_READ_ACK;
	unsigned int i;

	memset(b->mr[1].data, 0x9e, SN_MESSAGE);
	post(a, SN_READ, SN_MESSAGE);
	for (i = 0; i < 1000 && !a->sends; i++) step(a, b, &drop_ack, NULL);
	assert(a->sends == 1 && a->zc_bursts == 1 && !a->errors && !b->errors);
	/* The READ_ACK was dropped, so the responder still owes a response and still
	 * holds the source MR. Refuse to drain its data TX ring: it must defer the
	 * re-burst rather than queue it on top of the frames already posted. */
	assert(b->qp->response_active && b->qp->response_sent &&
	       b->qp->remote_mr == &b->mr[1] && b->zc_tx_bursts == 1);
	b->zc_tx_stuck = true;
	for (i = 0; i < 500 && !b->errors; i++) {
		now += 1000000;
		sn_engine_progress(b);
		assert(b->zc_tx_bursts == 1 && a->zc_bursts == 1 && a->read_bytes == SN_MESSAGE);
	}
	assert(b->errors == 1 && b->last_error == IB_WC_RETRY_EXC_ERR);
	assert(b->qp->response_retries == 3 && !b->qp->response_active && !b->qp->remote_mr);
	assert(!a->errors && a->sends == 1 && a->qp->attr.qp_state == IB_QPS_RTS);
	release(a); release(b);
	puts("ok 20 - READ response re-burst waits for the data TX ring to drain; a ring that never drains fails the QP");
}
static void test_zc_read_fallback(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int i;

	/* At the threshold a READ stays on the staged control-ring path, and so keeps
	 * the read_snapshot guarantee that a zero-copy retry gives up. */
	memset(b->mr[1].data, 0x5a, SN_ZC_THRESHOLD);
	post(a, SN_READ, SN_ZC_THRESHOLD);
	for (i = 0; i < 1000 && !a->sends; i++) step(a, b, NULL, NULL);
	assert(a->sends == 1 && !a->errors && !b->errors);
	assert(!a->zc_land_mr && !a->zc_bursts && !b->zc_tx_bursts &&
	       a->read_bytes == SN_ZC_THRESHOLD);
	for (i = 0; i < SN_ZC_THRESHOLD; i++) assert(a->mr[0].data[i] == 0x5a);
	release(a); release(b);

	/* Above it, a frame-unaligned local landing zone still stays staged: the
	 * requester would have to post unaligned burst pages to its own data RX. */
	a = zc_pair(&b);
	memset(b->mr[1].data, 0x6b, SN_MESSAGE);
	post(a, SN_READ, SN_MESSAGE);
	a->qp->sq[a->qp->sq_head].address += SN_HEADER;
	for (i = 0; i < 1000 && !a->sends; i++) step(a, b, NULL, NULL);
	assert(a->sends == 1 && !a->errors && !b->errors);
	assert(!a->zc_land_mr && !a->zc_bursts && !b->zc_tx_bursts &&
	       a->read_bytes == SN_MESSAGE);
	for (i = 0; i < SN_MESSAGE; i++) assert(a->mr[0].data[SN_HEADER + i] == 0x6b);
	release(a); release(b);

	/* A frame-unaligned remote source stays staged too: the responder bursts from
	 * it directly, and a header-less frame never spans a page. */
	a = zc_pair(&b);
	memset(b->mr[1].data, 0x7c, SN_MESSAGE);
	post(a, SN_READ, SN_MESSAGE);
	a->qp->sq[a->qp->sq_head].remote_address += SN_HEADER;
	for (i = 0; i < 1000 && !a->sends; i++) step(a, b, NULL, NULL);
	assert(a->sends == 1 && !a->errors && !b->errors);
	assert(!a->zc_land_mr && !a->zc_bursts && !b->zc_tx_bursts &&
	       a->read_bytes == SN_MESSAGE);
	for (i = 0; i < SN_MESSAGE; i++)
		assert(a->mr[0].data[i] == b->mr[1].data[SN_HEADER + i]);
	release(a); release(b);

	/* Kill-switch off (zc_read=0): a READ that is otherwise
	 * fully eligible -- above the threshold, frame-aligned locally and remotely,
	 * peer advertising ZDATA -- still stays staged and never reaches the data
	 * ring. */
	a = zc_pair(&b);
	a->zc_read = b->zc_read = false;
	memset(b->mr[1].data, 0x8d, SN_MESSAGE);
	post(a, SN_READ, SN_MESSAGE);
	for (i = 0; i < 1000 && !a->sends; i++) step(a, b, NULL, NULL);
	assert(a->sends == 1 && !a->errors && !b->errors);
	assert(!a->zc_land_mr && !a->zc_bursts && !b->zc_tx_bursts &&
	       a->read_bytes == SN_MESSAGE);
	for (i = 0; i < SN_MESSAGE; i++) assert(a->mr[0].data[i] == 0x8d);
	release(a); release(b);
	puts("ok 21 - zero-copy READ fallback: threshold, both alignments and the opt-in gate keep a READ staged");
}
static void test_zc_read_refusal(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	struct sn_header h;
	unsigned int i;

	/* Without REMOTE_READ the request is refused before anything is retained or
	 * burst; the responder stays in RTS and the requester fails remotely. */
	memset(b->mr[1].data, 0x5a, SN_MESSAGE);
	b->qp->attr.qp_access_flags = IB_ACCESS_LOCAL_WRITE | IB_ACCESS_REMOTE_WRITE;
	post(a, SN_READ, SN_MESSAGE);
	for (i = 0; i < 100 && !a->errors; i++) step(a, b, NULL, NULL);
	assert(a->last_error == IB_WC_REM_ACCESS_ERR && !a->sends);
	assert(!b->qp->response_active && !b->qp->remote_mr && !b->zc_tx_bursts &&
	       !b->mr[1].users && b->qp->attr.qp_state == IB_QPS_RTS && !b->errors);
	release(a); release(b);

	/* max_dest_rd_atomic is enforced exactly as for a staged SN_READ. */
	a = zc_pair(&b);
	memset(b->mr[1].data, 0x6b, SN_MESSAGE);
	b->qp->attr.max_dest_rd_atomic = 0;
	post(a, SN_READ, SN_MESSAGE);
	for (i = 0; i < 100 && !a->errors; i++) step(a, b, NULL, NULL);
	assert(a->last_error == IB_WC_REM_ACCESS_ERR && !a->sends);
	assert(!b->qp->response_active && !b->qp->remote_mr && !b->zc_tx_bursts &&
	       !b->mr[1].users && b->qp->attr.qp_state == IB_QPS_RTS && !b->errors);
	release(a); release(b);

	/* Defense in depth: a non-conforming peer's unaligned ZC_READ descriptor is
	 * refused the same way, and the refusal survives a retry. */
	a = zc_pair(&b);
	h = (struct sn_header){0};
	h.opcode = SN_ZC_READ; h.sequence = 200; h.total = SN_MESSAGE;
	h.rkey = 2; h.address = a->mr[1].base + SN_HEADER;
	inject(a, h, NULL);
	assert(a->qp->receive.have_replay && a->qp->receive.replay_status == SN_ACCESS);
	assert(!a->qp->response_active && !a->qp->remote_mr && !a->zc_tx_bursts &&
	       !a->mr[1].users && !a->errors && a->qp->attr.qp_state == IB_QPS_RTS);
	inject(a, h, NULL);
	assert(a->qp->receive.have_replay && a->qp->receive.replay_status == SN_ACCESS);
	assert(!a->qp->response_active && !a->zc_tx_bursts && !a->errors &&
	       a->qp->attr.qp_state == IB_QPS_RTS);
	release(a); release(b);
	puts("ok 22 - zero-copy READ refusal: no REMOTE_READ, no max_dest_rd_atomic, an unaligned source");
}
/* One inbound burst at a time: the data RX landing zone is a single header-less
 * byte stream, so a peer-initiated burst descriptor that crosses our own READ
 * request must be held until the response lands, and the peer must not queue its
 * two bursts into each other. Without this the two payloads would be counted into
 * whichever zone was armed first. */
static void test_zc_read_serializes_inbound_bursts(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int i;

	memset(b->mr[1].data, 0xa1, SN_MESSAGE);	/* source of a's READ */
	memset(b->mr[0].data, 0xb2, SN_MESSAGE);	/* source of b's WRITE */
	post(a, SN_READ, SN_MESSAGE);
	sn_engine_progress(a);			/* a arms its landing zone, descriptor queued */
	post(b, SN_WRITE, SN_MESSAGE);
	sn_engine_progress(b);			/* b queues a descriptor that crosses it */
	deliver(b, a, NULL);
	/* Held, not armed on top of the READ response that owns a's landing zone. */
	assert(a->qp->zc_held && a->qp->zc_read_armed && !a->qp->receive.active);
	assert(a->zc_land_mr == &a->mr[0] && !a->zc_land_landed && !a->zc_bursts);
	deliver(a, b, NULL);			/* b accepts the READ and retains its source */
	assert(b->qp->response_active && b->qp->remote_mr == &b->mr[1] && b->qp->zc_state == SN_ZC_WAIT);
	for (i = 0; i < 1000 && (a->sends < 1 || b->sends < 1); i++) step(a, b, NULL, NULL);
	assert(a->sends == 1 && b->sends == 1 && !a->recvs && !b->recvs);
	assert(!a->errors && !b->errors && !a->qp->zc_held);
	/* Both landed, each in its own zone: the READ in a->mr[0], the WRITE that was
	 * held behind it in a->mr[1]. Neither burst was interleaved with the other. */
	for (i = 0; i < SN_MESSAGE; i++) assert(a->mr[0].data[i] == 0xa1);
	for (i = 0; i < SN_MESSAGE; i++) assert(a->mr[1].data[i] == 0xb2);
	assert(a->zc_bursts == 2 && b->zc_tx_bursts == 2);
	assert(a->read_bytes == SN_MESSAGE && a->write_bytes == SN_MESSAGE);
	assert(!b->qp->remote_mr && !a->qp->remote_mr && !a->qp->response_active);
	release(a); release(b);
	puts("ok 23 - one inbound burst at a time: a crossing WRITE descriptor is held behind the READ response");
}
/* The staged path recovers a lost READ_ACK: the requester recognises the duplicate
 * SN_READ_REPLY and acks it again. A zero-copy response retransmit is payload only,
 * so a requester that already completed has nothing armed to catch it. If it has
 * also moved on to its own zero-copy operation, the two sides must not queue bursts
 * into each other: the SQ burst waits for the response to retire and the response
 * waits for the SQ burst to stop queueing, and the bounded retry budget fails the
 * QP instead of letting two payloads share one header-less byte stream. */
/* A lost READ_ACK used to leave the responder owing a zero-copy response until
 * its retry budget failed the QP, which also stranded the peer's crossing WRITE
 * (nothing may burst into the zone while that response is owed). The probe
 * recovers it: the requester answers from its recorded completion, the response
 * is released, and the held WRITE proceeds. */
static void test_zc_read_lost_ack_is_recovered(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	int drop_ack = SN_READ_ACK;
	unsigned int i;

	memset(b->mr[1].data, 0xc3, SN_MESSAGE);
	memset(b->mr[0].data, 0xd4, SN_MESSAGE);
	post(a, SN_READ, SN_MESSAGE);
	sn_engine_progress(a);
	post(b, SN_WRITE, SN_MESSAGE);
	sn_engine_progress(b);
	deliver(b, a, NULL);
	deliver(a, b, NULL);
	for (i = 0; i < 1000 && !a->sends; i++) step(a, b, &drop_ack, NULL);
	step(a, b, &drop_ack, NULL);		/* the queued READ_ACK is dropped */
	assert(!drop_ack && a->sends == 1 && a->zc_bursts == 1 && !a->errors && !b->errors);
	assert(b->qp->response_active && b->qp->remote_mr == &b->mr[1]);
	for (i = 0; i < 4000 && !b->sends && !a->errors && !b->errors; i++)
		step(a, b, NULL, NULL);
	assert(!a->errors && !b->errors && b->zc_read_probe >= 1);
	assert(b->sends == 1 && !a->recvs);
	assert(!memcmp(b->mr[0].data, a->mr[1].data, SN_MESSAGE));
	assert(!b->qp->response_active && !b->qp->remote_mr);
	assert(!b->mr[1].users && !b->mr[0].users && !a->mr[1].users);
	release(a); release(b);
	puts("ok 24 - a lost READ_ACK is recovered by the probe, and the crossing WRITE is released");
}
static void test_zc_write_fallback(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int i;

	/* At the threshold a WRITE stays on the staged control-ring path. */
	memset(a->mr[0].data, 0x5a, SN_ZC_THRESHOLD);
	post(a, SN_WRITE, SN_ZC_THRESHOLD);
	for (i = 0; i < 1000 && !a->sends; i++) step(a, b, NULL, NULL);
	assert(a->sends == 1 && !b->recvs && !a->errors && !b->errors);
	assert(!b->zc_land_mr && !b->zc_bursts && b->write_bytes == SN_ZC_THRESHOLD);
	for (i = 0; i < SN_ZC_THRESHOLD; i++) assert(b->mr[1].data[i] == 0x5a);
	release(a); release(b);

	/* Above it, a frame-unaligned remote destination still stays staged. */
	a = zc_pair(&b);
	memset(a->mr[0].data, 0x6b, SN_MESSAGE);
	post(a, SN_WRITE, SN_MESSAGE);
	a->qp->sq[a->qp->sq_head].remote_address += SN_HEADER;
	for (i = 0; i < 1000 && !a->sends; i++) step(a, b, NULL, NULL);
	assert(a->sends == 1 && !b->recvs && !a->errors && !b->errors);
	assert(!b->zc_land_mr && !b->zc_bursts && b->write_bytes == SN_MESSAGE);
	for (i = 0; i < SN_MESSAGE; i++) assert(b->mr[1].data[SN_HEADER + i] == 0x6b);
	release(a); release(b);
	/* Opt-in gate off, which is the shipped default: a WRITE that is otherwise
	 * fully eligible -- above the threshold, frame-aligned locally and remotely,
	 * peer advertising ZDATA -- still stays staged and never reaches the data
	 * ring. This is the assertion that keeps the replay-ordering bug unreachable
	 * by default. */
	a = zc_pair(&b);
	a->zc_write = b->zc_write = false;
	memset(a->mr[0].data, 0x7c, SN_MESSAGE);
	post(a, SN_WRITE, SN_MESSAGE);
	for (i = 0; i < 1000 && !a->sends; i++) step(a, b, NULL, NULL);
	assert(a->sends == 1 && !b->recvs && !a->errors && !b->errors);
	assert(!b->zc_land_mr && !b->zc_bursts && b->write_bytes == SN_MESSAGE);
	for (i = 0; i < SN_MESSAGE; i++) assert(b->mr[1].data[i] == 0x7c);
	release(a); release(b);
	puts("ok 15 - zero-copy WRITE fallback: threshold, remote alignment and the opt-in gate keep a WRITE staged");
}
static void test_zc_write_refusal(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	struct sn_header h;
	unsigned int i;

	/* Without REMOTE_WRITE the descriptor is refused before any burst page is
	 * posted; the responder stays in RTS and the requester fails remotely. */
	memset(a->mr[0].data, 0x5a, SN_MESSAGE);
	b->qp->attr.qp_access_flags = IB_ACCESS_LOCAL_WRITE | IB_ACCESS_REMOTE_READ;
	post(a, SN_WRITE, SN_MESSAGE);
	for (i = 0; i < 100 && !a->errors; i++) step(a, b, NULL, NULL);
	assert(a->last_error == IB_WC_REM_ACCESS_ERR && !a->sends && !b->recvs);
	assert(!b->zc_land_mr && !b->zc_bursts && !b->write_bytes && !b->mr[1].users);
	assert(b->qp->attr.qp_state == IB_QPS_RTS && !b->errors);
	release(a); release(b);

	/* Defense in depth: a non-conforming peer's unaligned ZC_WRITE descriptor is
	 * refused the same way, and the refusal survives a retry. */
	a = zc_pair(&b);
	h = (struct sn_header){0};
	h.opcode = SN_ZC_WRITE; h.sequence = 200; h.total = SN_MESSAGE;
	h.rkey = 2; h.address = a->mr[1].base + SN_HEADER;
	inject(a, h, NULL);
	assert(a->qp->receive.have_replay && a->qp->receive.replay_status == SN_ACCESS);
	assert(!a->zc_land_mr && !a->zc_land_landed && !a->write_bytes && !a->errors);
	assert(a->qp->attr.qp_state == IB_QPS_RTS && !a->qp->rq_count && !a->qp->remote_mr);
	inject(a, h, NULL);
	assert(a->qp->receive.have_replay && a->qp->receive.replay_status == SN_ACCESS);
	assert(!a->zc_land_mr && !a->errors && a->qp->attr.qp_state == IB_QPS_RTS);
	release(a); release(b);
	puts("ok 16 - zero-copy WRITE refusal: no REMOTE_WRITE and an unaligned destination stay off the data ring");
}
/* Both sides post a zero-copy READ at once. Each arms its own data RX landing
 * zone for the response it is owed, so q->zc_expect is set on both. A responder
 * that held an inbound READ request until its own response landed would deadlock
 * here: neither side ever answers. Answering a READ bursts OUT on the data TX ring
 * and lands nothing inbound, so it must not be held. The unidirectional tests
 * cannot reach this; on hardware it appeared as IBV_WC_RETRY_EXC_ERR on iteration
 * 1 with zc_bursts 0 on both hosts -- descriptors exchanged, no response, no
 * bad_frames. */
static void test_zc_read_bidirectional(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int i;

	memset(a->mr[1].data, 0xa5, SN_MESSAGE);
	memset(b->mr[1].data, 0x5a, SN_MESSAGE);
	post(a, SN_READ, SN_MESSAGE);
	post(b, SN_READ, SN_MESSAGE);
	for (i = 0; i < 2000 && (a->sends < 1 || b->sends < 1); i++) step(a, b, NULL, NULL);
	assert(a->sends == 1 && b->sends == 1 && !a->errors && !b->errors);
	/* Each side landed the other's source bytes into its own local MR. */
	assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
	assert(!memcmp(b->mr[0].data, a->mr[1].data, SN_MESSAGE));
	assert(a->read_bytes == SN_MESSAGE && b->read_bytes == SN_MESSAGE);
	assert(a->zc_bursts == 1 && b->zc_bursts == 1);
	assert(a->zc_tx_bursts == 1 && b->zc_tx_bursts == 1);
	for (i = 0; i < 20; i++) step(a, b, NULL, NULL);
	assert(!a->qp->remote_mr && !b->qp->remote_mr);
	assert(!a->qp->response_active && !b->qp->response_active);
	assert(!a->errors && !b->errors);
	release(a); release(b);
	puts("ok 25 - simultaneous bidirectional zero-copy READ: neither side holds the other's request");
}
/* The overlap the atomic model could not represent, and that corrupted zero-copy
 * WRITE on hardware. A burst is posted in bounded chunks, so frames are still
 * queued in the data TX ring when the ACK deadline passes. Retransmitting the
 * descriptor at that moment makes the receiver zero zc_received for the duplicate
 * and then count the superseded attempt's frames into the new one, overshooting
 * the landing zone. The drain barrier must defer the restart instead. */
static void test_zc_burst_inflight_overlap(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int i;

	memset(a->mr[0].data, 0xc3, SN_MESSAGE);
	post(a, SN_WRITE, SN_MESSAGE);
	/* 128 KiB per pass, so a 2 MiB burst queues as 16 chunks -- more than the
	 * 64-slot ring holds at once on real hardware, and none of it has landed. */
	a->zc_defer = SN_MESSAGE / 16;

	sn_engine_progress(a);			/* descriptor */
	deliver(a, b, NULL);
	sn_engine_progress(b);			/* flush ZC_READY into packets */
	deliver(b, a, NULL);
	for (i = 0; i < 100 && a->qp->zc_state != SN_ZC_SENT; i++) sn_engine_progress(a);
	/* Fully queued, nothing delivered: the exact state a real ring is in mid-burst,
	 * and the state the atomic model jumped straight over. */
	assert(a->qp->zc_state == SN_ZC_SENT && a->inflight_count == 16);
	assert(!b->zc_land_landed && !b->write_bytes);
	assert(!sn_data_tx_drained(a->links[0]));

	/* No READ_ACK/ACK can exist yet because nothing has landed, so the deadline
	 * passes with frames still outstanding. retry_cnt is 3, so defer twice: the
	 * restart must be held off, not taken, and nothing may land or error. */
	for (i = 0; i < 2; i++) { now += 1000000000ULL; sn_engine_progress(a); }
	assert(a->qp->zc_state == SN_ZC_SENT && !a->errors && !b->errors);
	assert(!b->zc_land_landed && a->inflight_count == 16);

	/* Now the queued frames arrive. They must land exactly once into the still-armed
	 * zone and complete the message; the flush assert is the overshoot check. */
	flush_inflight(a);
	assert(sn_data_tx_drained(a->links[0]));
	assert(b->zc_land_landed == SN_MESSAGE && b->write_bytes == SN_MESSAGE);
	sn_engine_progress(b);
	deliver(b, a, NULL);
	sn_engine_progress(a);
	assert(a->sends == 1 && !a->errors && !b->errors);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
	assert(!b->mr[1].users && !a->mr[0].users);
	release(a); release(b);
	puts("ok 26 - in-flight burst frames survive an ACK timeout: the probe defers until the ring drains, no second burst");
}
static void inject_header(struct sn_device *to, const struct sn_header *in)
{
	u8 buf[SN_FRAME];
	struct sn_header h = *in;

	v4_attempt(&h);
	assert(!sn_encode(buf, sizeof(buf), &h));
	sn_engine_receive(to, to->links[0], buf, SN_HEADER);
}
/* A zero-copy READ times out while its reply is still queued in the responder's
 * data TX ring. Restarting the requester's RX ring under that burst strands it
 * (hardware round 4: the ring never drains, the duplicate is ignored forever, the
 * requester exhausts its retries). The requester must instead keep its landing zone
 * armed and fall back to a staged SN_READ; the queued frames then drain, the
 * staged reply completes the READ exactly once and byte-for-byte. */
static void test_zc_read_timeout_staged_fallback(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int i;

	memset(b->mr[1].data, 0x77, SN_MESSAGE);
	post(a, SN_READ, SN_MESSAGE);
	b->zc_defer = SN_MESSAGE;
	sn_engine_progress(a);
	deliver(a, b, NULL);
	for (i = 0; i < 100 && !b->qp->response_sent; i++) sn_engine_progress(b);
	assert(b->qp->response_sent && b->inflight_count == 1 && !a->zc_land_landed);
	now += 1000000000ULL;
	sn_engine_progress(a);			/* the zero-copy READ times out */
	for (i = 0; i < 400 && !a->sends && !a->errors; i++) {
		flush_inflight(b);
		step(a, b, NULL, NULL);
	}
	assert(!b->zc_tx_stranded);		/* no RX restart under a live burst */
	assert(a->sends == 1 && !a->errors && !b->errors);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
	assert(a->zc_read_fallback == 1 && b->zc_read_fallback_served == 1);
	for (i = 0; i < 20; i++) step(a, b, NULL, NULL);
	assert(a->sends == 1 && !a->errors && !b->errors);	/* exactly one completion */
	release(a); release(b);
	puts("ok 27 - zero-copy READ timeout with the reply queued falls back to staged, no ring restart, one completion");
}
/* A staged SN_READ reusing the sequence of a committed SN_ZC_READ is the same
 * operation, not a protocol violation. sn_same_operation() compares opcode, so
 * today the responder rejects it with IB_WC_REM_INV_REQ_ERR. */
static void test_zc_read_cross_path_identity(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	const struct packet *desc;
	struct sn_header got;

	memset(b->mr[1].data, 0x3c, SN_MESSAGE);
	post(a, SN_READ, SN_MESSAGE);
	sn_engine_progress(a);
	desc = &a->packets[(a->head + a->count - 1) % SN_RING_SIZE];
	assert(!sn_decode(&got, desc->data, desc->bytes) && got.opcode == SN_ZC_READ);
	deliver(a, b, NULL);			/* b commits the zero-copy READ */
	assert(b->qp->response_active && b->qp->read_request.opcode == SN_ZC_READ);
	got.opcode = SN_READ;			/* the requester's staged fallback */
	inject_header(b, &got);
	assert(!b->errors && b->qp->response_fallback);
	/* Nothing had been queued. The requester's landing zone is still armed, so
	 * the zero-copy reply is posted in full first; only once it has drained is
	 * the same operation served staged. */
	sn_engine_progress(b);
	assert(!b->errors && b->qp->response_sent && b->zc_tx_bursts == 1);
	assert(b->qp->read_request.opcode == SN_ZC_READ && !b->zc_read_fallback_served);
	sn_engine_progress(b);
	assert(!b->errors);
	assert(b->qp->response_active && b->qp->read_request.opcode == SN_READ);
	assert(b->zc_read_fallback_served == 1);
	release(a); release(b);
	puts("ok 28 - a staged SN_READ under a committed SN_ZC_READ sequence is the same operation");
}
/* The zero-copy reply never lands at all -- lost on the wire every time, which E2E
 * hardware cannot do. Re-bursting cannot recover, and completing through the
 * staged reply would leave the posted landing zone to a one-sided RX ring restart,
 * which starves the peer's TX (hardware round nine). The READ fails loudly. */
static void test_zc_read_never_lands(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int i;

	memset(b->mr[1].data, 0xe1, SN_MESSAGE);
	b->zc_drop = true;
	post(a, SN_READ, SN_MESSAGE);
	for (i = 0; i < 400 && !a->sends && !a->errors; i++) step(a, b, NULL, NULL);
	assert(!a->sends && a->errors == 1 && a->last_error == IB_WC_RETRY_EXC_ERR);
	assert(!b->errors && !a->rx_restarts && !a->read_bytes);
	assert(a->zc_read_fallback == 1 && b->zc_read_fallback_served == 1);
	release(a); release(b);
	puts("ok 29 - a zero-copy READ reply that never lands fails loudly: no completion, no ring restart");
}
/* A fallback that arrives while the zero-copy reply is still being POSTED. 7977ae2
 * truncated the reply there, which left posted landing-zone buffers that only a
 * one-sided RX ring restart could reclaim -- the restart that starves the peer's TX
 * (hardware round nine; the mid-post stalls of round six were that starvation,
 * not the finishing itself). The reply is posted and drained in full, the zone
 * fills exactly, and the staged reply then completes the READ once. */
static void test_zc_read_fallback_midpost_finishes(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int i;

	memset(b->mr[1].data, 0x5c, SN_MESSAGE);
	post(a, SN_READ, SN_MESSAGE);
	b->zc_defer = SN_MESSAGE / 16;
	sn_engine_progress(a);
	deliver(a, b, NULL);
	sn_engine_progress(b);			/* one chunk queued, then gated on drain */
	assert(b->qp->response_offset == SN_MESSAGE / 16 && !b->qp->response_sent);
	now += 100000000ULL;
	sn_engine_progress(a);			/* a times out and falls back */
	assert(a->zc_read_fallback == 1);
	deliver(a, b, NULL);			/* the staged SN_READ meets a mid-post reply */
	sn_engine_progress(b);
	/* Not truncated, and not served staged while the reply is incomplete. */
	assert(!b->qp->response_sent && b->qp->response_fallback);
	assert(!b->zc_read_fallback_served && b->zc_fb_wait_midpost);
	for (i = 0; i < 400 && !a->sends && !a->errors; i++) {
		flush_inflight(b);
		step(a, b, NULL, NULL);
	}
	assert(a->sends == 1 && !a->errors && !b->errors);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
	assert(a->zc_land_landed == SN_MESSAGE && b->zc_read_fallback_served == 1);
	assert(!a->rx_restarts && !a->qp->zc_read_armed && !a->qp->zc_expect);
	release(a); release(b);
	puts("ok 30 - a fallback arriving mid-post finishes the zero-copy reply, the zone fills, then it is served staged");
}
/* zc_read_fault (diagnostic) forces every Nth zero-copy READ to time out with the
 * tail of its reply still live -- the precondition of every hardware stall. Only
 * the selected operation is faulted; it must still complete exactly once,
 * byte-for-byte, through the staged fallback. */
static void read_until(struct sn_device *a, struct sn_device *b, unsigned int sends)
{
	unsigned int i;

	for (i = 0; i < 400 && a->sends < sends && !a->errors; i++) {
		flush_inflight(b);
		step(a, b, NULL, NULL);
	}
	if (a->sends != sends || a->errors || b->errors)
		fprintf(stderr, "read_until(%u): sends=%u a.err=%u(last %d) b.err=%u fb=%llu served=%llu wait_drain=%llu stranded=%d\n", sends, a->sends, a->errors, a->last_error, b->errors, (unsigned long long)a->zc_read_fallback, (unsigned long long)b->zc_read_fallback_served, (unsigned long long)b->zc_fb_wait_drain, b->zc_tx_stranded);
	assert(a->sends == sends && !a->errors && !b->errors);
}
static void test_zc_read_fault_injection(void)
{
	struct sn_device *b, *a = zc_pair(&b);

	sn_zc_read_fault = 2;
	b->zc_defer = SN_MESSAGE / 16;
	memset(b->mr[1].data, 0x9e, SN_MESSAGE);
	post(a, SN_READ, SN_MESSAGE);
	read_until(a, b, 1);			/* first READ: not selected */
	assert(!a->zc_read_fault_injected && !a->zc_read_fallback);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
	memset(b->mr[1].data, 0x4b, SN_MESSAGE);
	post(a, SN_READ, SN_MESSAGE);
	read_until(a, b, 2);			/* second READ: faulted near its tail */
	sn_zc_read_fault = 0;
	assert(a->zc_read_fault_injected == 1 && a->zc_read_fallback == 1);
	assert(b->zc_read_fallback_served == 1);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
	release(a); release(b);
	puts("ok 31 - zc_read_fault forces a READ timeout with its tail live; the staged fallback completes it once");
}
/* Round nine on hardware: after a served fallback the requester's staged completion
 * restarted its data RX ring alone, and the responder's next burst then sat in its
 * TX ring -- 63 frames posted against 63 posted RX buffers, never sent -- until
 * both ends were restarted. Under e2e_model that restart starves the peer the same
 * way. The requester must never need it: the zero-copy READ after a fallback
 * completes, and no data RX ring is ever restarted. */
static void test_zc_read_fallback_keeps_ring_usable(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int i;

	a->e2e_model = b->e2e_model = true;
	sn_zc_read_fault = 2;
	b->zc_defer = SN_MESSAGE / 16;
	for (i = 1; i <= 3; i++) {
		memset(b->mr[1].data, 0x20 + i, SN_MESSAGE);
		post(a, SN_READ, SN_MESSAGE);
		read_until(a, b, i);	/* READ 2 is faulted near its tail */
		assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
		if (i == 2) sn_zc_read_fault = 0;
	}
	assert(a->zc_read_fault_injected == 1 && a->zc_read_fallback == 1);
	assert(b->zc_read_fallback_served == 1);
	assert(!a->rx_restarts && !b->rx_restarts && !b->zc_tx_starved);
	release(a); release(b);
	puts("ok 32 - after a served fallback the next zero-copy READ completes: no data RX ring restart");
}
/* Post one zero-copy SEND or WRITE from a to b and step until it completes. */
static void zc_op(struct sn_device *a, struct sn_device *b, u32 opcode, u8 fill, unsigned int sends)
{
	unsigned int i;

	memset(a->mr[0].data, fill, SN_MESSAGE);
	if (opcode == SN_SEND) receive(b, SN_MESSAGE);
	post(a, opcode, SN_MESSAGE);
	for (i = 0; i < 2000 && a->sends < sends && !a->errors; i++) {
		flush_inflight(a);
		step(a, b, NULL, NULL);
	}
	assert(a->sends == sends && !a->errors && !b->errors);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
}
/* A lost ZC_READY makes the sender retransmit its descriptor, and the receiver
 * meets that duplicate with its landing zone posted and nothing landed. Restarting
 * its data RX ring there is the one-sided restart hardware round nine showed
 * starves the peer's data TX. The posted zone is still exactly right for a burst
 * from offset zero, so the receiver must answer ZC_READY again without touching
 * the ring, and the next burst must still flow. */
static void test_zc_lost_ready_keeps_ring_usable(void)
{
	static const u32 ops[] = { SN_SEND, SN_WRITE };
	unsigned int k;

	for (k = 0; k < 2; k++) {
		struct sn_device *b, *a = zc_pair(&b);
		int drop_ready = SN_ZC_READY;
		unsigned int i;

		a->e2e_model = b->e2e_model = true;
		memset(a->mr[0].data, 0x61 + k, SN_MESSAGE);
		if (ops[k] == SN_SEND) receive(b, SN_MESSAGE);
		post(a, ops[k], SN_MESSAGE);
		for (i = 0; i < 2000 && !a->sends && !a->errors; i++) step(a, b, NULL, &drop_ready);
		assert(!drop_ready && a->sends == 1 && !a->errors && !b->errors);
		assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
		zc_op(a, b, ops[k], 0x71 + k, 2);	/* the next burst still flows */
		assert(!b->rx_restarts && !a->zc_tx_starved);
		release(a); release(b);
	}
	puts("ok 33 - a lost ZC_READY is answered again without a data RX ring restart; the next burst flows");
}
/* A late ZC_READY: it reaches the sender only after the descriptor retransmit, so
 * the sender bursts and the duplicate descriptor reaches the receiver while that
 * burst is landing. Restarting there zeroes the count under a live burst. The
 * receiver must ignore the duplicate; the burst completes exactly once. */
static void test_zc_late_ready_mid_burst(void)
{
	static const u32 ops[] = { SN_SEND, SN_WRITE };
	unsigned int k;

	for (k = 0; k < 2; k++) {
		struct sn_device *b, *a = zc_pair(&b);
		unsigned int i;

		a->e2e_model = b->e2e_model = true;
		a->zc_defer = SN_MESSAGE / 16;
		memset(a->mr[0].data, 0x41 + k, SN_MESSAGE);
		if (ops[k] == SN_SEND) receive(b, SN_MESSAGE);
		post(a, ops[k], SN_MESSAGE);
		sn_engine_progress(a);			/* descriptor */
		deliver(a, b, NULL);
		sn_engine_progress(b);			/* ZC_READY queued, held back */
		now += 1000000000ULL;
		sn_engine_progress(a);			/* WAIT times out: descriptor again */
		deliver(b, a, NULL);			/* the late READY: a starts bursting */
		sn_engine_progress(a);
		assert(a->qp->zc_state == SN_ZC_SENDING || a->qp->zc_state == SN_ZC_SENT);
		flush_inflight(a);			/* part of the burst has landed */
		assert(b->qp->zc_received && b->qp->zc_received < SN_MESSAGE);
		deliver(a, b, NULL);			/* the duplicate meets a live burst */
		for (i = 0; i < 2000 && !a->sends && !a->errors; i++) {
			flush_inflight(a);
			step(a, b, NULL, NULL);
		}
		assert(a->sends == 1 && !a->errors && !b->errors);
		assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
		zc_op(a, b, ops[k], 0x51 + k, 2);
		assert(!b->rx_restarts && !a->zc_tx_starved);
		release(a); release(b);
	}
	puts("ok 34 - a late ZC_READY: the duplicate descriptor meets a live burst and is ignored, no restart");
}
/* zc_send_fault (diagnostic) loses the first ZC_READY of every Nth zero-copy
 * SEND/WRITE on odd selections and delivers it late, right after the descriptor
 * retransmit, on even ones. Every selected operation must still complete exactly
 * once, byte-for-byte. */
static void test_zc_send_fault_injection(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int i;

	sn_zc_send_fault = 2;
	a->zc_defer = SN_MESSAGE / 16;
	for (i = 1; i <= 4; i++)
		zc_op(a, b, i % 2 ? SN_SEND : SN_WRITE, 0x10 + i, i);
	sn_zc_send_fault = 0;
	assert(a->zc_send_ops == 4 && a->zc_send_fault_injected == 2);
	assert(b->zc_desc_dup == 2);
	release(a); release(b);
	puts("ok 35 - zc_send_fault loses or delays a ZC_READY; every selected SEND/WRITE completes once");
}
/* ack_drop (diagnostic) loses every Nth ACK/READ_ACK. Zero-copy SEND and WRITE
 * recover through the sender's ACK probe and the receiver's retained re-ACK; a
 * zero-copy READ's lost READ_ACK is covered by the next request, which
 * acknowledges the previous READ implicitly. Every operation completes once. */
static void test_ack_drop(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int i, sends = 0;

	sn_ack_drop = 3;
	for (i = 0; i < 9; i++) {
		if (i % 3 == 2) {
			memset(b->mr[1].data, 0x30 + i, SN_MESSAGE);
			post(a, SN_READ, SN_MESSAGE);
			read_until(a, b, ++sends);
		} else {
			zc_op(a, b, i % 3 ? SN_WRITE : SN_SEND, 0x30 + i, ++sends);
		}
	}
	sn_ack_drop = 0;
	assert(b->ack_dropped >= 2 && a->zc_ack_probe >= 1);
	assert(!a->errors && !b->errors);
	release(a); release(b);
	puts("ok 36 - ack_drop: every lost ACK/READ_ACK is recovered, every operation completes once");
}
/* A zero-copy SEND matched to a receive buffer that is not frame aligned --
 * legal in verbs, and what malloc returns for large buffers. Header-less frames
 * cannot land there, so the receiver asks for the staged path (ACK status
 * SN_STAGED) without consuming the receive, and the sender resends the same
 * operation staged. Also: the refusal ACK lost (the descriptor is refused again),
 * and a late duplicate zero-copy descriptor after the staged SEND committed
 * (replays as the same operation instead of failing the QP). */
static void post_receive_at(struct sn_device *d, u64 address, u32 length)
{
	struct sn_qp *q = d->qp;
	struct sn_wqe *w = &q->rq[(q->rq_head + q->rq_count++) % SN_QUEUE_DEPTH];

	*w = (struct sn_wqe){ .mr = &d->mr[1], .id = 100 + q->rq_count, .address = address,
			      .length = length };
	w->mr->users++;
}
static void test_zc_send_unaligned_receive(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	int drop_ack = SN_ACK;
	struct sn_header desc;
	const struct packet *p;
	unsigned int i;

	memset(a->mr[0].data, 0x6d, SN_MESSAGE);
	post_receive_at(b, b->mr[1].base + 16, SN_MESSAGE);
	post(a, SN_SEND, SN_MESSAGE);
	sn_engine_progress(a);
	p = &a->packets[(a->head + a->count - 1) % SN_RING_SIZE];
	assert(!sn_decode(&desc, p->data, p->bytes) && desc.opcode == SN_ZC_SEND);
	for (i = 0; i < 2000 && !a->sends && !a->errors; i++) step(a, b, NULL, NULL);
	assert(a->sends == 1 && b->recvs == 1 && !a->errors && !b->errors);
	assert(!memcmp(a->mr[0].data, b->mr[1].data + 16, SN_MESSAGE));
	assert(!a->zc_tx_bursts && b->zc_send_refused == 1 && a->zc_send_fallback == 1);
	/* The late duplicate descriptor replays; nothing fails. */
	inject_header(b, &desc);
	for (i = 0; i < 5; i++) step(a, b, NULL, NULL);
	assert(!a->errors && !b->errors && b->recvs == 1);
	/* An aligned receive still takes the zero-copy path afterwards. */
	zc_op(a, b, SN_SEND, 0x7e, 2);
	assert(a->zc_tx_bursts == 1);
	release(a); release(b);

	/* The refusal is lost: the descriptor is retransmitted and refused again. */
	a = zc_pair(&b);
	memset(a->mr[0].data, 0x3a, SN_MESSAGE);
	post_receive_at(b, b->mr[1].base + 16, SN_MESSAGE);
	post(a, SN_SEND, SN_MESSAGE);
	for (i = 0; i < 2000 && !a->sends && !a->errors; i++) step(a, b, NULL, &drop_ack);
	assert(!drop_ack && a->sends == 1 && b->recvs == 1 && !a->errors && !b->errors);
	assert(!memcmp(a->mr[0].data, b->mr[1].data + 16, SN_MESSAGE));
	assert(b->zc_send_refused == 2 && a->zc_send_fallback == 1 && !a->zc_tx_bursts);
	release(a); release(b);
	puts("ok 37 - zero-copy SEND into an unaligned receive buffer falls back to staged; lost refusal and late duplicate are safe");
}
/* A zero-copy READ response is never re-burst, so a lost READ_ACK used to leave
 * the responder waiting until its retry budget failed the QP. While the
 * connection is idle, a probe now asks whether the READ completed and the
 * requester answers with the retained READ_ACK. */
static void test_read_ack_probe(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	int drop_ack = SN_READ_ACK;
	unsigned int i;

	memset(b->mr[1].data, 0x9b, SN_MESSAGE);
	post(a, SN_READ, SN_MESSAGE);
	for (i = 0; i < 400 && a->sends < 1; i++)
		step(a, b, &drop_ack, NULL);		/* the READ_ACK never lands */
	step(a, b, &drop_ack, NULL);			/* the queued READ_ACK is dropped */
	assert(!drop_ack && a->sends == 1 && !a->errors && !b->errors);
	assert(b->qp->response_active && b->qp->remote_mr == &b->mr[1]);
	for (i = 0; i < 2000 && b->qp->response_active && !b->errors; i++)
		step(a, b, NULL, NULL);
	assert(!b->errors && !a->errors && b->zc_read_probe >= 1);
	assert(!b->qp->response_active && !b->qp->remote_mr && !b->mr[1].users);
	release(a); release(b);
	puts("ok 38 - a lost READ_ACK is recovered by the responder's probe once the connection is idle");
}
/* A frame for another wire version is refused -- counted and reported as a
 * version mismatch, never as corruption -- and the current version still
 * decodes. */
static void test_wire_version_mismatch(void)
{
	struct sn_device *a = endpoint(10, 20, 100, 200);
	struct sn_header h = {0};
	sn_u8 buf[SN_FRAME];

	h.opcode = SN_HELLO; h.src_epoch = 100; h.total = SN_CAPS_V1;
	assert(!sn_encode(buf, sizeof(buf), &h));
	sn_engine_receive(a, a->links[0], buf, SN_HEADER);
	assert(!a->version_mismatch && !a->bad_frames);
	assert(!peer_version_seen);
	buf[4] = SN_VERSION + 1;			/* the peer's version */
	sn_engine_receive(a, a->links[0], buf, SN_HEADER);
	assert(a->version_mismatch == 1 && !a->bad_frames && peer_version_seen == SN_VERSION + 1);
	sn_engine_receive(a, a->links[0], buf, SN_HEADER);
	assert(a->version_mismatch == 2 && !a->bad_frames);
	assert(peer_version_seen == SN_VERSION + 1);
	buf[4] = SN_VERSION; buf[0] ^= 0xff;		/* corruption stays corruption */
	sn_engine_receive(a, a->links[0], buf, SN_HEADER);
	assert(a->version_mismatch == 2 && a->bad_frames == 1);
	release(a);
	puts("ok 39 - a peer speaking another wire version is refused and reported, not counted as corruption");
}
static void test_keepalive_is_not_activity(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	struct sn_header h;
	sn_u8 buf[SN_FRAME];

	now += 1000;
	a->last_activity_ns = b->last_activity_ns = 0;
	h = sn_out_header(b->qp, SN_CREDIT);
	h.sequence = b->qp->credit_revision + 1; h.total = b->qp->rq_count;
	assert(!sn_encode(buf, sizeof(buf), &h));
	sn_engine_receive(a, a->links[0], buf, SN_HEADER);
	assert(!a->last_activity_ns && !a->bad_frames);
	zc_op(a, b, SN_SEND, 0x41, 1);
	assert(a->last_activity_ns && b->last_activity_ns);
	assert(!a->errors && !b->errors);
	release(a); release(b);
	puts("ok 40 - a received SN_CREDIT (the keepalive) is not activity; a real operation is");
}
/* v3: an RDMA WRITE with immediate as gufo's TP2 posts it. */
static void post_imm(struct sn_device *d, u32 length, u32 imm)
{
	post(d, SN_WRITE_IMM, length);
	d->qp->sq[(d->qp->sq_head + d->qp->sq_count - 1) % SN_QUEUE_DEPTH].imm = imm;
}
/* A receive posted with no scatter entry: what a WRITE with immediate consumes. */
static void receive_none(struct sn_device *d)
{
	struct sn_qp *q = d->qp;

	assert(q->rq_count < SN_QUEUE_DEPTH);
	q->rq[(q->rq_head + q->rq_count++) % SN_QUEUE_DEPTH] = (struct sn_wqe){ .id = q->rq_count };
}
static void run_until(struct sn_device *a, struct sn_device *b, unsigned int sends, int *drop_b)
{
	unsigned int i;

	for (i = 0; i < 5000 && a->sends < sends && !a->errors && !b->errors; i++) {
		flush_inflight(a);
		step(a, b, NULL, drop_b);
	}
}
static struct sn_device *psn_pair(struct sn_device **b, u64 psn)
{
	struct sn_device *a = zc_pair(b);

	a->qp->next_sequence = (*b)->qp->receive.expected = psn;
	(*b)->qp->next_sequence = a->qp->receive.expected = psn;
	return a;
}
static void test_write_imm_staged(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	int drop_ack = SN_ACK;
	unsigned int i;

	memset(a->mr[0].data, 0x2c, 10240);
	post_imm(a, 10240, 0x11223344);
	for (i = 0; i < 5; i++) step(a, b, NULL, NULL);	/* nothing posted: RNR */
	assert(!a->sends && !b->recvs && b->rnr_sent && !b->write_bytes && !a->errors);
	receive_none(b); receive_none(b);
	run_until(a, b, 1, NULL);
	assert(a->sends == 1 && b->recvs == 1 && b->imm_recvs == 1 && !a->errors && !b->errors);
	assert(b->imms[0] == 0x11223344 && b->imm_lens[0] == 10240);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, 10240));
	assert(b->write_bytes == 10240 && !b->send_bytes && !b->zc_bursts);
	/* A lost ACK replays the operation: it is placed and consumes a receive once. */
	memset(a->mr[0].data, 0x3d, 10240);
	post_imm(a, 10240, 0);
	run_until(a, b, 2, &drop_ack);
	assert(a->sends == 2 && b->recvs == 2 && b->imm_recvs == 2 && !a->errors && !b->errors);
	assert(!drop_ack && !b->imms[1] && b->imm_lens[1] == 10240 && !b->qp->rq_count);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, 10240));
	assert(!a->mr[0].users && !b->mr[1].users);
	release(a); release(b);
	puts("ok 41 - staged WRITE with immediate: RNR until a receive is posted, then placed once and completed with the immediate");
}
static void test_write_imm_zc(void)
{
	struct sn_device *b, *a = zc_pair(&b);

	memset(a->mr[0].data, 0x4e, SN_MESSAGE);
	post_imm(a, SN_MESSAGE, 0xa1b2c3d4);
	step(a, b, NULL, NULL); step(a, b, NULL, NULL);	/* descriptor refused RNR */
	assert(b->rnr_sent && !b->qp->zc_expect && !a->sends);
	receive_none(b);
	run_until(a, b, 1, NULL);
	assert(a->sends == 1 && b->imm_recvs == 1 && b->imms[0] == 0xa1b2c3d4 &&
	       b->imm_lens[0] == SN_MESSAGE && b->zc_bursts == 1 && b->write_bytes == SN_MESSAGE);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
	/* Lost and late ZC_READY: the retransmitted descriptor carries the same
	 * immediate and the burst still lands and completes exactly once. */
	for (unsigned int k = 0; k < 2; k++) {
		sn_zc_send_fault = 1;
		memset(a->mr[0].data, 0x50 + k, SN_MESSAGE);
		receive_none(b); post_imm(a, SN_MESSAGE, 100 + k);
		run_until(a, b, 2 + k, NULL);
		sn_zc_send_fault = 0;
		assert(a->sends == 2 + k && b->imm_recvs == 2 + k && b->imms[1 + k] == 100 + k);
		assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE) && !a->errors && !b->errors);
	}
	assert(a->zc_send_fault_injected == 2 && b->zc_bursts == 3);
	assert(!a->mr[0].users && !b->mr[1].users && !b->qp->rq_count);
	release(a); release(b);
	puts("ok 42 - zero-copy WRITE with immediate: RNR at the descriptor, burst into the remote MR, one receive completed");
}
static void test_large_message_psn0(void)
{
	struct sn_device *b, *a = psn_pair(&b, 0);
	const u32 big = 48U << 20;
	unsigned int i;

	/* gufo starts both PSNs at 0 and prefills in messages of up to 48 MiB. */
	for (i = 0; i < big; i++) a->mr[0].data[i] = (u8)(i * 7 + (i >> 12));
	receive_none(b); post_imm(a, big, 7);
	run_until(a, b, 1, NULL);
	assert(a->sends == 1 && b->imm_recvs == 1 && b->imms[0] == 7 && b->imm_lens[0] == big);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, big) && b->zc_bursts == 1);
	assert(a->qp->next_sequence == 1 && b->qp->receive.expected == 1);
	/* Sequence 0 is just the first: a staged SEND at PSN 0 works the same way. */
	release(a); release(b);
	a = psn_pair(&b, 0);
	memset(a->mr[0].data, 0x61, 4096);
	receive(b, 4096); post(a, SN_SEND, 4096);
	run_until(a, b, 1, NULL);
	assert(a->sends == 1 && b->recvs == 1 && !b->imm_recvs && !a->errors);
	/* Above SN_MESSAGE only the data plane can carry it: without it the WR
	 * fails with a length error instead of overrunning the staging buffers. */
	a->zdata = false;
	receive_none(b); post_imm(a, SN_MESSAGE + SN_FRAME, 8);
	run_until(a, b, 2, NULL);
	assert(a->errors && a->last_error == IB_WC_LOC_LEN_ERR && !b->imm_recvs && !b->errors);
	release(a); release(b);
	puts("ok 43 - a 48 MiB zero-copy WRITE with immediate from PSN 0; above 2 MiB without the data plane fails LOC_LEN");
}
static void test_queue_depth(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int k;

	assert(SN_QUEUE_DEPTH == 16);
	for (k = 0; k < SN_QUEUE_DEPTH; k++) receive_none(b);
	for (k = 0; k < SN_QUEUE_DEPTH; k++) {
		memset(a->mr[0].data + k * SN_MESSAGE, 0x10 + k, 10240);
		post_imm(a, 10240, 1000 + k);
	}
	assert(a->qp->sq_count == SN_QUEUE_DEPTH && b->qp->rq_count == SN_QUEUE_DEPTH);
	run_until(a, b, SN_QUEUE_DEPTH, NULL);
	assert(a->sends == SN_QUEUE_DEPTH && b->imm_recvs == SN_QUEUE_DEPTH && !a->errors && !b->errors);
	for (k = 0; k < SN_QUEUE_DEPTH; k++) assert(b->imms[k] == 1000 + k);
	assert(b->mr[1].data[0] == 0x10 + SN_QUEUE_DEPTH - 1);	/* the last write landed last */
	release(a); release(b);
	puts("ok 44 - sixteen queued WRITEs with immediate complete in order against sixteen scatter-less receives");
}
static void test_rnr_unlimited(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int i;

	a->qp->attr.rnr_retry = 7;				/* gufo's setting */
	post_imm(a, 512, 3);
	for (i = 0; i < 40; i++) step(a, b, NULL, NULL);	/* far more than 7 RNRs */
	assert(!a->errors && !a->sends && b->rnr_sent > 7 && !a->qp->rnr_retries);
	receive_none(b);
	run_until(a, b, 1, NULL);
	assert(a->sends == 1 && b->imm_recvs == 1 && !a->errors);
	release(a); release(b);
	a = zc_pair(&b);					/* a finite budget still ends */
	post_imm(a, 512, 3);
	for (i = 0; i < 40 && !a->errors; i++) step(a, b, NULL, NULL);
	assert(a->errors == 1 && a->last_error == IB_WC_RNR_RETRY_EXC_ERR && a->qp->rnr_retries == 3);
	release(a); release(b);
	puts("ok 45 - rnr_retry 7 retries RNR without limit; 3 still fails RNR_RETRY_EXC after three");
}
static void test_zc_threshold(void)
{
	struct sn_device *b, *a = zc_pair(&b);

	/* The default keeps TP-sized SENDs and WRITEs staged, up to 1 MiB. */
	assert(sn_zc_threshold == SN_ZC_SEND_THRESHOLD);
	memset(a->mr[0].data, 0x70, SN_ZC_SEND_THRESHOLD);
	receive(b, SN_ZC_SEND_THRESHOLD); post(a, SN_SEND, SN_ZC_SEND_THRESHOLD);
	run_until(a, b, 1, NULL);
	assert(a->sends == 1 && !a->zc_send_ops && !b->zc_bursts);
	/* Raised to the staged limit: a 2 MiB SEND and WRITE stay staged too. */
	sn_zc_threshold = SN_MESSAGE;
	zc_op(a, b, SN_SEND, 0x71, 2);
	zc_op(a, b, SN_WRITE, 0x72, 3);
	assert(!a->zc_send_ops && !b->zc_bursts && b->send_bytes == SN_MESSAGE + SN_ZC_SEND_THRESHOLD);
	/* READ ignores it: above SN_ZC_THRESHOLD it goes zero-copy regardless. */
	memset(b->mr[1].data, 0x74, 2 * SN_ZC_THRESHOLD);
	post(a, SN_READ, 2 * SN_ZC_THRESHOLD);
	run_until(a, b, 4, NULL);
	assert(a->sends == 4 && a->zc_read_ops == 1 && a->zc_bursts == 1);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, 2 * SN_ZC_THRESHOLD));
	/* Above SN_MESSAGE a message can only go zero-copy, whatever the setting. */
	sn_zc_threshold = 0xffffffffU;
	receive_none(b); post_imm(a, SN_MESSAGE + SN_FRAME, 9);
	run_until(a, b, 5, NULL);
	assert(a->sends == 5 && b->zc_bursts == 1 && b->imm_lens[0] == SN_MESSAGE + SN_FRAME);
	/* A change in mid-operation does not move it: the path is latched at start. */
	sn_zc_threshold = SN_ZC_SEND_THRESHOLD;
	memset(a->mr[0].data, 0x73, SN_MESSAGE);
	receive(b, SN_MESSAGE); post(a, SN_SEND, SN_MESSAGE);
	step(a, b, NULL, NULL);				/* starts zero-copy */
	assert(a->qp->zc_op && a->qp->zc_state != SN_ZC_NONE);
	sn_zc_threshold = SN_MESSAGE;
	run_until(a, b, 6, NULL);
	assert(a->sends == 6 && b->zc_bursts == 2 && !a->errors && !b->errors);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
	sn_zc_threshold = SN_ZC_SEND_THRESHOLD;
	release(a); release(b);
	puts("ok 46 - zc_threshold (default 1 MiB) keeps SEND/WRITE up to it staged, never above 2 MiB, never READ, and never moves a started operation");
}
/* A striped operation, start to finish; the caller has posted any receive. */
static void stripe_op(struct sn_device *a, struct sn_device *b, u32 opcode, u32 length,
		      u8 fill, unsigned int sends)
{
	unsigned int i;

	for (i = 0; i < length; i++) a->mr[0].data[i] = (u8)(fill + i * 13 + (i >> 12));
	if (opcode == SN_WRITE_IMM) post_imm(a, length, fill);
	else post(a, opcode, length);
	run_until(a, b, sends, NULL);
	assert(a->sends == sends && !a->errors && !b->errors);
	assert(!memcmp(a->mr[0].data, b->mr[1].data, length));
}
static void test_striping(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	const u32 big = 48U << 20;
	u64 framed;

	sn_stripe_percent = 50;
	/* WRITE with immediate, gufo's prefill size: half bursts, half framed. The
	 * burst lands at once in this model, and completion waits for the frames. */
	receive_none(b);
	memset(a->mr[0].data, 0x11, big);
	post_imm(a, big, 0x11);
	for (int i = 0; i < 8; i++) step(a, b, NULL, NULL);
	assert(b->qp->rx_zc_landed && !b->qp->zc_expect && !b->imm_recvs && !a->sends);
	assert(b->qp->rx_stripe_received && b->qp->rx_stripe_received < big / 2);
	run_until(a, b, 1, NULL);
	assert(a->sends == 1 && !memcmp(a->mr[0].data, b->mr[1].data, big));
	for (unsigned i = 0; i < big; i++) a->mr[0].data[i] = (u8)(0x11 + i * 13 + (i >> 12));
	framed = big - ((big / 2) & ~(SN_FRAME - 1));
	assert(a->stripe_ops == 1 && a->stripe_tx_bytes == framed && b->stripe_rx_bytes == framed);
	assert(b->imm_recvs == 1 && b->imms[0] == 0x11 && b->imm_lens[0] == big);
	assert(b->zc_bursts == 1 && b->write_bytes == big && !b->mr[1].users);
	/* SEND and WRITE, at a size that is not a frame multiple. */
	receive(b, 3 * SN_MESSAGE);
	stripe_op(a, b, SN_SEND, 3 * SN_MESSAGE - 777, 0x22, 2);
	assert(b->recvs == 2 && b->send_bytes == 3 * SN_MESSAGE - 777);
	stripe_op(a, b, SN_WRITE, 3 * SN_MESSAGE - 777, 0x33, 3);
	assert(a->stripe_ops == 3 && b->zc_bursts == 3 && !b->qp->rq_count);
	/* The framed part finishes first: the burst lands slowly in chunks, and
	 * completion waits for it. */
	sn_stripe_percent = 10;
	a->zc_defer = 64 * 1024;
	receive_none(b);
	memset(a->mr[0].data, 0x44, 4 * SN_MESSAGE);
	post_imm(a, 4 * SN_MESSAGE, 0x44);
	while (!b->errors && (!b->qp->rx_stripe_point ||
	       b->qp->rx_stripe_received < 4 * SN_MESSAGE - b->qp->rx_stripe_point)) {
		flush_inflight(a); step(a, b, NULL, NULL);
	}
	assert(b->qp->zc_expect && b->qp->zc_received < b->qp->zc_total && b->imm_recvs == 1);
	run_until(a, b, 4, NULL);
	assert(a->sends == 4 && !memcmp(a->mr[0].data, b->mr[1].data, 4 * SN_MESSAGE));
	assert(b->imm_recvs == 2 && b->imm_lens[1] == 4 * SN_MESSAGE && a->stripe_ops == 4);
	a->zc_defer = 0;
	/* READs never stripe; 2 MiB SENDs and WRITEs stay staged below the threshold. */
	memset(b->mr[1].data, 0x55, SN_MESSAGE);
	post(a, SN_READ, SN_MESSAGE);
	run_until(a, b, 5, NULL);
	assert(a->sends == 5 && a->stripe_ops == 4 && !memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
	sn_stripe_percent = 0;
	release(a); release(b);
	puts("ok 47 - striping: SEND/WRITE/WRITE_IMM split across both rings land byte-for-byte and complete once, whichever part finishes last");
}
static void test_striping_recovery(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int i, k;

	sn_stripe_percent = 40;
	/* Lost, then late, ZC_READY: no stripe frame goes out before the READY that
	 * armed the receiver, and the retransmitted descriptor names the same split. */
	for (k = 0; k < 2; k++) {
		sn_zc_send_fault = 1;
		receive_none(b);
		stripe_op(a, b, SN_WRITE_IMM, 2 * SN_MESSAGE, 0x60 + k, 1 + k);
		sn_zc_send_fault = 0;
	}
	assert(a->zc_send_fault_injected == 2 && b->imm_recvs == 2);
	/* RNR at the descriptor: nothing is framed until a receive is posted. */
	{
		u64 before = b->stripe_rx_bytes, sent = a->stripe_tx_bytes;

		post_imm(a, 2 * SN_MESSAGE, 9);
		for (i = 0; i < 4; i++) step(a, b, NULL, NULL);
		assert(b->rnr_sent && b->stripe_rx_bytes == before && a->stripe_tx_bytes == sent);
		assert(a->sends == 2);
	}
	receive_none(b);
	run_until(a, b, 3, NULL);
	assert(a->sends == 3 && b->imm_recvs == 3 && !a->errors && !b->errors);
	/* Lost ACKs: the probe is answered from the retained replay, once. */
	sn_ack_drop = 2;
	for (k = 0; k < 3; k++) {
		receive_none(b);
		stripe_op(a, b, SN_WRITE_IMM, 2 * SN_MESSAGE, 0x70 + k, 4 + k);
	}
	sn_ack_drop = 0;
	assert(b->ack_dropped && b->imm_recvs == 6 && a->zc_ack_probe);
	/* A SEND refused for an unaligned receive is resent staged, unsplit. */
	memset(a->mr[0].data, 0x7e, SN_MESSAGE + SN_FRAME);
	post_receive_at(b, b->mr[1].base + 16, SN_MESSAGE);
	post(a, SN_SEND, SN_MESSAGE);
	sn_zc_threshold = SN_ZC_THRESHOLD;			/* 2 MiB goes zero-copy */
	run_until(a, b, 7, NULL);
	sn_zc_threshold = SN_ZC_SEND_THRESHOLD;
	assert(a->sends == 7 && b->zc_send_refused == 1 && a->zc_send_fallback == 1);
	assert(!memcmp(a->mr[0].data, b->mr[1].data + 16, SN_MESSAGE) && !a->errors && !b->errors);
	sn_stripe_percent = 0;
	release(a); release(b);
	puts("ok 48 - striped operations survive lost and late READYs, RNR and lost ACKs; a refused SEND is resent staged and unsplit");
}
static void test_striping_violations(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	int drop = SN_STRIPE;
	unsigned int i;
	struct sn_header h;
	sn_u8 buf[SN_FRAME];

	/* A missing framed fragment cannot be waited out on a lossless ring: the
	 * next one's offset proves it, and the receiver fails the QP rather than
	 * completing a message with a hole in it. */
	sn_stripe_percent = 50;
	receive_none(b); post_imm(a, 2 * SN_MESSAGE, 1);
	for (i = 0; i < 400 && !b->errors; i++) { flush_inflight(a); step(a, b, &drop, NULL); }
	assert(!drop && b->errors && b->last_error == IB_WC_REM_INV_REQ_ERR && !b->imm_recvs);
	sn_stripe_percent = 0;
	release(a); release(b);
	/* The sender's ACK probe arriving while only framed bytes are outstanding
	 * (the burst landed) is a duplicate, not a violation; the stripes then
	 * complete the operation. */
	a = zc_pair(&b);
	sn_stripe_percent = 50;
	receive_none(b); post_imm(a, 2 * SN_MESSAGE, 2);
	for (i = 0; i < 3; i++) step(a, b, NULL, NULL);
	assert(b->qp->rx_zc_landed && !b->imm_recvs);
	{
		struct sn_header p = sn_zc_descriptor(a->qp, &a->qp->sq[a->qp->sq_head]);

		assert(p.offset == b->qp->rx_stripe_point && !sn_encode(buf, sizeof(buf), &p));
		sn_engine_receive(b, b->links[0], buf, SN_HEADER);
		assert(!b->errors && b->zc_desc_dup == 1);
	}
	run_until(a, b, 1, NULL);
	assert(a->sends == 1 && b->imm_recvs == 1 && !a->errors && !b->errors);
	sn_stripe_percent = 0;
	release(a); release(b);
	/* A stripe for no striped operation in progress is refused the same way. */
	a = zc_pair(&b);
	h = sn_out_header(a->qp, SN_STRIPE);
	h.sequence = a->qp->next_sequence; h.total = 2 * SN_FRAME; h.offset = SN_FRAME;
	h.length = 64; h.ack_sequence = 1;
	memset(buf + SN_HEADER, 0, 64);
	assert(!sn_encode(buf, sizeof(buf), &h));
	sn_engine_receive(b, b->links[0], buf, SN_HEADER + 64);
	assert(b->errors && b->last_error == IB_WC_REM_INV_REQ_ERR);
	release(a); release(b);
	puts("ok 49 - a lost or stray stripe frame fails the QP, a probe during the framed part does not; never a message with a hole");
}
static void test_striping_both_ways(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	const u32 len = 3 * SN_MESSAGE;
	unsigned int i, k;

	/* gufo's pattern: each side writes with immediate into the other at the
	 * same time, both striped; a READ from one side is interleaved. */
	sn_stripe_percent = 50;
	for (k = 0; k < 3; k++) {
		for (i = 0; i < len; i++) {
			a->mr[0].data[i] = (u8)(k + i * 7);
			b->mr[0].data[i] = (u8)(k + i * 11 + 1);
		}
		receive_none(a); receive_none(b);
		post_imm(a, len, 10 + k); post_imm(b, len, 20 + k);
		for (i = 0; i < 2000 && (a->sends < 2 * k + 1 || b->sends < k + 1) && !a->errors && !b->errors; i++) {
			flush_inflight(a); flush_inflight(b); step(a, b, NULL, NULL);
		}
		assert(b->sends == k + 1 && !a->errors && !b->errors);
		assert(!memcmp(a->mr[0].data, b->mr[1].data, len) && !memcmp(b->mr[0].data, a->mr[1].data, len));
		assert(a->imms[k] == 20 + k && b->imms[k] == 10 + k);
		/* A READ from b's source while nothing else is in flight. */
		memset(b->mr[1].data, 0x90 + k, SN_MESSAGE);
		post(a, SN_READ, SN_MESSAGE);
		for (i = 0; i < 2000 && a->sends < 2 * k + 2 && !a->errors; i++) {
			flush_inflight(a); flush_inflight(b); step(a, b, NULL, NULL);
		}
		assert(a->sends == 2 * k + 2 && !memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
	}
	assert(a->stripe_ops == 3 && b->stripe_ops == 3 && a->imm_recvs == 3 && b->imm_recvs == 3);
	sn_stripe_percent = 0;
	release(a); release(b);
	puts("ok 50 - striped WRITEs with immediate both ways at once, with READs between, land byte-for-byte");
}
/* Unbind both sides so the wire handshake has to pair them again. */
static void unbind(struct sn_device *a, struct sn_device *b)
{
	a->ready = (struct sn_readiness){7, 0, 0, 0, 1, 1, 1, 0, 1};
	b->ready = (struct sn_readiness){9, 0, 0, 0, 1, 1, 1, 0, 1};
	a->qp->bound = b->qp->bound = false;
	a->qp->binding.local_generation = 0xaa; b->qp->binding.local_generation = 0xbb;
	a->qp->binding.peer_generation = b->qp->binding.peer_generation = 0;
	a->qp->binding.peer_qpn = b->qp->binding.peer_qpn = 0;
	a->qp->binding.peer_epoch = b->qp->binding.peer_epoch = 0;
	a->qp->binding.local_epoch = 7; b->qp->binding.local_epoch = 9;
}
static void test_rtr_responder(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	unsigned int i;

	/* perftest's one-way bandwidth tests leave the passive QP in RTR. It has
	 * no SQ PSN yet (any value here), and it still pairs and responds. */
	unbind(a, b);
	/* RTS attributes are unset in RTR: modify_qp sets them with RTS. */
	b->qp->attr.qp_state = IB_QPS_RTR; b->qp->attr.sq_psn = 0x123;
	b->qp->attr.timeout = b->qp->attr.retry_cnt = b->qp->attr.rnr_retry = 0;
	for (i = 0; i < 64 && !(a->qp->bound && b->qp->bound); i++) step(a, b, NULL, NULL);
	assert(a->qp->bound && b->qp->bound && sn_ready(&a->ready) && sn_ready(&b->ready));
	zc_op(a, b, SN_WRITE, 0x21, 1);				/* zero-copy WRITE */
	memset(a->mr[0].data, 0x22, 3000);
	post(a, SN_WRITE, 3000); run_until(a, b, 2, NULL);	/* staged WRITE */
	assert(a->sends == 2 && !memcmp(a->mr[0].data, b->mr[1].data, 3000));
	/* A zero-copy READ response from RTR, landing over many passes: the
	 * responder's own READ_ACK wait must not use the unset RTS timeout. */
	memset(b->mr[1].data, 0x23, SN_MESSAGE);
	b->zc_defer = SN_MESSAGE / 32;
	post(a, SN_READ, SN_MESSAGE);
	for (i = 0; i < 400 && a->sends < 3 && !a->errors && !b->errors; i++) {
		flush_inflight(b); step(a, b, NULL, NULL);
	}
	b->zc_defer = 0;
	assert(a->sends == 3 && !memcmp(a->mr[0].data, b->mr[1].data, SN_MESSAGE));
	assert(!a->errors && !b->errors);
	/* Moving to RTS later, with the SQ PSN the requester expects, it sends too. */
	b->qp->attr.qp_state = IB_QPS_RTS; b->qp->attr.sq_psn = 200; b->qp->next_sequence = 200;
	b->qp->attr.timeout = 14; b->qp->attr.retry_cnt = b->qp->attr.rnr_retry = 3;
	memset(b->mr[0].data, 0x24, 3000);
	post(b, SN_WRITE, 3000);
	for (i = 0; i < 100 && !b->sends; i++) step(a, b, NULL, NULL);
	assert(b->sends == 1 && !memcmp(b->mr[0].data, a->mr[1].data, 3000) && !a->errors);
	release(a); release(b);
	/* The direction that is checkable still is: a requester whose SQ PSN is
	 * not the responder's RQ PSN never pairs with it. */
	a = zc_pair(&b);
	unbind(a, b);
	b->qp->attr.qp_state = IB_QPS_RTR; b->qp->attr.rq_psn = 999; b->qp->receive.expected = 999;
	for (i = 0; i < 64; i++) step(a, b, NULL, NULL);
	assert(sn_ready(&a->ready) && sn_ready(&b->ready) && !a->qp->bound && !b->qp->bound);
	release(a); release(b);
	puts("ok 51 - a QP in RTR pairs as a responder and serves WRITE and READ; a mismatched RQ PSN still never pairs");
}
/* v4: attempts. A reply answering another attempt cannot steer this one, a
 * fragment of another attempt cannot append to this one's bytes, and every
 * reply echoes the attempt it answers. */
static void test_v4_attempts(void)
{
	struct sn_device *b, *a = zc_pair(&b);
	struct sn_header h;
	u8 bytes[64];
	unsigned int i;

	receive(b, SN_MESSAGE); post(a, SN_SEND, SN_MESSAGE);	/* zero-copy: above 1 MiB */
	sn_engine_progress(a);
	assert(a->qp->zc_state == SN_ZC_WAIT && a->qp->attempt == 1);
	a->count = 0;
	memset(&h, 0, sizeof(h));
	h.opcode = SN_ZC_READY; h.ack_sequence = a->qp->next_sequence; h.offset = 2;
	inject(a, h, NULL);
	assert(a->qp->zc_state == SN_ZC_WAIT);			/* another attempt's READY */
	h.opcode = SN_ACK; h.status = SN_RNR; inject(a, h, NULL);
	assert(!a->qp->rnr_wait && a->qp->zc_state == SN_ZC_WAIT);
	h.status = SN_STAGED; inject(a, h, NULL);
	assert(!a->qp->send_staged && a->qp->zc_state == SN_ZC_WAIT);
	h.opcode = SN_ZC_READY; h.status = SN_OK; h.offset = 1; inject(a, h, NULL);
	assert(a->qp->zc_state == SN_ZC_SENDING && !a->errors);
	release(a); release(b);

	/* Receiver: a staged SEND assembling as attempt 1 restarts when attempt
	 * 2 arrives (its link died); a late attempt-1 fragment is dropped; the
	 * message completes with attempt 2's bytes only. */
	a = endpoint(10, 20, 100, 200);
	receive(a, sizeof(bytes));
	for (i = 0; i < sizeof(bytes); i++) bytes[i] = (u8)(i * 7 + 1);
	{
		u8 old[sizeof(bytes)];

		memset(old, 0xee, sizeof(old));
		memset(&h, 0, sizeof(h));
		h.opcode = SN_SEND; h.sequence = 200; h.total = sizeof(bytes); h.length = 32;
		h.ack_sequence = 1; inject(a, h, old);
		assert(a->qp->receive.active && a->qp->receive.received == 32);
		h.ack_sequence = 2; inject(a, h, bytes);		/* supersedes */
		assert(a->qp->receive.received == 32 && a->qp->receive.operation.ack_sequence == 2);
		assert(a->attempts_superseded == 1);
		h.offset = 32; h.ack_sequence = 1; inject(a, h, old + 32);	/* stale */
		assert(a->qp->receive.received == 32 && !a->recvs && !a->errors);
		h.ack_sequence = 2; inject(a, h, bytes + 32);
	}
	assert(a->recvs == 1 && !a->errors && !memcmp(a->mr[1].data, bytes, sizeof(bytes)));
	/* Its ACK names attempt 2. */
	for (i = 0; i < a->links[0]->control_count; i++) {
		struct sn_header *c = &a->links[0]->control[(a->links[0]->control_head + i) % SN_CONTROL_SLOTS];

		if (c->opcode == SN_ACK && c->ack_sequence == 200) break;
	}
	assert(i < a->links[0]->control_count);
	assert(a->links[0]->control[(a->links[0]->control_head + i) % SN_CONTROL_SLOTS].offset == 2);
	release(a);
	puts("ok 52 - v4 attempts: READY, RNR and STAGED for another attempt are ignored; a later attempt restarts the assembly, an earlier one is dropped; replies echo the attempt");
}
/* v4 links: a link that has not associated yet. */
static void unassociate(struct sn_device *d)
{
	struct sn_link *l = d->links[0];

	l->peer_nonce = 0; l->peer_echoed = false; l->hello_due = false;
	l->next_link_hello = 0;
	d->peer_token_hi = d->peer_token_lo = 0;
}
static struct sn_header link_hello(u64 token, u64 n, u64 echo)
{
	struct sn_header h = {0};

	h.opcode = SN_LINK_HELLO; h.sequence = token; h.src_epoch = n; h.dst_epoch = echo;
	h.total = SN_CAPS_V2;
	return h;
}
static void test_link_association(void)
{
	struct sn_device *a = endpoint(10, 20, 100, 200), *b = endpoint(20, 10, 200, 100);
	unsigned int i;

	unassociate(a); unassociate(b);
	a->last_activity_ns = b->last_activity_ns = 0;
	memset(a->mr[0].data, 0x6b, 64);
	sn_engine_progress(a);
	assert(a->count == 1 && a->packets[a->head].data[8] == SN_LINK_HELLO);
	/* Two LINK_HELLO rounds: each records the other, then each sees its echo. */
	for (i = 0; i < 3; i++) step(a, b, NULL, NULL);
	assert(a->links[0]->peer_echoed && b->links[0]->peer_echoed);
	assert(a->links[0]->peer_nonce == b->links[0]->nonce && b->links[0]->peer_nonce == a->links[0]->nonce);
	assert(a->peer_token_hi == 20 && b->peer_token_hi == 10);
	assert(!a->last_activity_ns && !b->last_activity_ns);	/* handshakes are not traffic */
	/* Before association a posted SEND waits for an up link; now it goes. */
	receive(b, 64); post(a, SN_SEND, 64);
	for (i = 0; i < 100 && !a->sends; i++) step(a, b, NULL, NULL);
	assert(a->sends == 1 && b->recvs == 1 && !a->errors && !b->errors);
	assert(!memcmp(b->mr[1].data, a->mr[0].data, 64));
	release(a); release(b);
	puts("ok 53 - v4 link association: LINK_HELLO records and echoes both incarnations before any session frame, and is not traffic");
}
/* A link accepts as soon as it has recorded the peer's incarnation; only its
 * own sending waits for the echo. */
static void test_link_waits_for_association(void)
{
	struct sn_device *a = endpoint(10, 20, 100, 200);

	unassociate(a);
	post(a, SN_SEND, 64);
	sn_engine_progress(a);
	assert(!a->qp->active && !a->qp->tx_link);
	release(a);
	puts("ok 56 - v4: an operation waits for an up link before it starts");
}
static void test_link_accepts_before_echo(void)
{
	struct sn_device *a = endpoint(10, 20, 100, 200);
	struct sn_header h;
	u8 frame[SN_FRAME];

	unassociate(a);
	/* Before the peer's incarnation is recorded, nothing else is accepted. */
	a->ready.peer_epoch = 0;
	h = (struct sn_header){0};
	h.opcode = SN_HELLO; h.src_epoch = 76; h.total = SN_CAPS_V1;
	assert(!sn_encode(frame, sizeof(frame), &h));
	sn_engine_receive(a, a->links[0], frame, SN_HEADER);
	assert(!a->ready.peer_epoch);
	h = link_hello(20, 20001, 0);
	assert(!sn_encode(frame, sizeof(frame), &h));
	sn_engine_receive(a, a->links[0], frame, SN_HEADER);
	assert(a->links[0]->peer_nonce == 20001 && !a->links[0]->peer_echoed);
	/* The peer, having seen our echo first, sends a session frame. */
	a->ready.peer_epoch = 0;
	h = (struct sn_header){0};
	h.opcode = SN_HELLO; h.src_epoch = 77; h.total = SN_CAPS_V1;
	assert(!sn_encode(frame, sizeof(frame), &h));
	sn_engine_receive(a, a->links[0], frame, SN_HEADER);
	assert(a->ready.peer_epoch == 77 && !a->bad_frames);
	/* Nothing but LINK frames leaves before the echo. */
	a->count = 0;
	sn_engine_progress(a);
	{
		unsigned int i;

		for (i = 0; i < a->count; i++) assert(a->packets[(a->head + i) % SN_RING_SIZE].data[8] == SN_LINK_HELLO);
	}
	release(a);
	puts("ok 54 - v4: a frame is accepted once the peer incarnation is recorded; nothing but LINK_HELLO is sent before the echo");
}
static void test_link_quarantine_causes(void)
{
	struct sn_device *a;
	struct sn_header h;
	u8 frame[SN_FRAME];
	unsigned int c;

	for (c = 0; c < 4; c++) {
		a = endpoint(10, 20, 100, 200);
		post(a, SN_SEND, 1);				/* a bound QP with work */
		switch (c) {
		case 0: h = link_hello(20, 99999, a->links[0]->nonce); break;	/* peer re-probed */
		case 1: h = link_hello(20, a->links[0]->peer_nonce, 12345); break;	/* paired with another of us */
		case 2: h = link_hello(21, a->links[0]->peer_nonce, a->links[0]->nonce); break; /* another peer */
		default: h = link_hello(10, a->links[0]->peer_nonce, a->links[0]->nonce); break; /* ourselves */
		}
		assert(!sn_encode(frame, sizeof(frame), &h));
		sn_engine_receive(a, a->links[0], frame, SN_HEADER);
		if (c == 3) {
			/* Our own token is a loop, counted, never a quarantine. */
			assert(a->links[0]->lstate != SN_LS_QUARANTINED && a->bad_frames == 1 && !a->errors);
		} else {
			assert(a->links[0]->lstate == SN_LS_QUARANTINED && a->links[0]->stopped);
			assert(a->link_quarantines == 1);
			/* The only link: the session ends and the QP flushes. */
			assert(a->errors && a->qp->attr.qp_state == IB_QPS_ERR && !a->ready.peer_epoch);
			/* A quarantined link sends and accepts nothing more. */
			a->count = 0; sn_engine_progress(a); assert(!a->count);
			h = link_hello(20, a->links[0]->peer_nonce, a->links[0]->nonce);
			assert(!sn_encode(frame, sizeof(frame), &h));
			sn_engine_receive(a, a->links[0], frame, SN_HEADER);
			assert(a->links[0]->lstate == SN_LS_QUARANTINED && a->link_quarantines == 1);
		}
		release(a);
	}
	puts("ok 55 - v4 quarantine: a peer nonce change, a foreign echo or another peer's token stops the link for good; the last link ends the session");
}
/* ---- two links: whole-attempt failover ---- */
static bool downs_pending(const struct sn_device *d)
{
	unsigned int i;

	for (i = 0; i < SN_DOWN_SLOTS; i++)
		if (d->downs[i].pending) return true;
	return false;
}
static void add_link(struct sn_device *d, u32 qpn, u32 peer_qpn)
{
	struct sn_link *l = &d->link_storage[1];

	l->device = d; l->idx = 1; l->ready = true;
	l->nonce = qpn * 1000 + 2; l->peer_nonce = peer_qpn * 1000 + 2;
	l->peer_echoed = true; l->last_rx_ns = now;
	l->packets = l->own_packets; l->head = &l->own_head; l->count = &l->own_count;
	d->links[1] = l;
}
static struct sn_device *pair2(struct sn_device **b)
{
	struct sn_device *a = zc_pair(b);

	add_link(a, 10, 20); add_link(*b, 20, 10);
	a->grouped = (*b)->grouped = true;
	return a;
}
enum { FO_SEND, FO_SEND_ZC, FO_WRITE_ZC, FO_WRITE_STRIPED, FO_WRITE_IMM, FO_READ, FO_READ_ZC, FO_CASES };
static const char *const fo_names[FO_CASES] = { "staged SEND", "zero-copy SEND", "zero-copy WRITE",
	"striped WRITE", "WRITE with immediate", "staged READ", "zero-copy READ" };
static u32 fo_length(int c)
{
	return c == FO_SEND || c == FO_READ ? 4096 : c == FO_READ_ZC ? SN_MESSAGE / 2 : SN_MESSAGE;
}
static void fo_post(struct sn_device *a, struct sn_device *b, int c, u8 fill)
{
	u32 n = fo_length(c);

	if (c == FO_READ || c == FO_READ_ZC) memset(b->mr[1].data, fill, n);
	else memset(a->mr[0].data, fill, n);
	switch (c) {
	case FO_SEND: case FO_SEND_ZC: receive(b, n); post(a, SN_SEND, n); break;
	case FO_WRITE_IMM: receive_none(b); post_imm(a, n, 0x55); break;
	case FO_READ: case FO_READ_ZC: post(a, SN_READ, n); break;
	default: post(a, SN_WRITE, n); break;
	}
}
static bool fo_placed(struct sn_device *a, struct sn_device *b, int c, u8 fill)
{
	u32 i, n = fo_length(c);
	const u8 *got = c == FO_READ || c == FO_READ_ZC ? a->mr[0].data :
			c == FO_SEND || c == FO_SEND_ZC ? b->mr[1].data + (b->qp->rq_head ? 0 : 0) : b->mr[1].data;

	for (i = 0; i < n; i++) if (got[i] != fill) return false;
	return true;
}
static unsigned int fo_run(struct sn_device *a, struct sn_device *b, unsigned int sends, unsigned int limit)
{
	unsigned int i;

	for (i = 0; i < limit && a->sends < sends && !a->errors && !b->errors; i++) {
		step(a, b, NULL, NULL);
		flush_inflight(a); flush_inflight(b);	/* deferred bursts land a pass later */
	}
	return i;
}
/* The link carrying the operation dies after k steps: noticed by the sender
 * only, the receiver only, or both. The other side learns from SN_LINK_DOWN
 * on the surviving link or from the superseding attempt's dead nonce. */
static void test_failover_every_point(void)
{
	unsigned int c, k, det, steps, runs = 0;

	for (c = 0; c < FO_CASES; c++) {
		struct sn_device *b, *a = pair2(&b);

		a->zc_defer = b->zc_defer = 64 * 1024;		/* bursts span many passes */
		sn_stripe_percent = c == FO_WRITE_STRIPED ? 50 : 0;
		fo_post(a, b, c, 0x31);
		steps = fo_run(a, b, 1, 2000);
		if (!(a->sends == 1 && !a->errors && !b->errors && fo_placed(a, b, c, 0x31)))
			fprintf(stderr, "baseline %s: steps %u sends %u errors %u/%u last %d/%d placed %d recvs %u\n", fo_names[c], steps, a->sends, a->errors, b->errors, a->last_error, b->last_error, fo_placed(a, b, c, 0x31), b->recvs);
		assert(a->sends == 1 && !a->errors && !b->errors && fo_placed(a, b, c, 0x31));
		release(a); release(b);
		for (k = 0; k <= steps + 1; k++) {
			for (det = 0; det < 6; det++) {
				a = pair2(&b);
				a->zc_defer = b->zc_defer = 64 * 1024;
				fo_post(a, b, c, (u8)(0x40 + k));
				fo_run(a, b, 1, k);
				/* det 3: the sender alone notices and every SN_LINK_DOWN is
				 * lost, so only the new attempt's dead nonce tells the receiver. */
				/* det 4/5: the platform marks the sender's / receiver's
				 * link faulted; its engine quarantines it next pass. */
				if (det == 4) a->links[0]->faulted = true;
				else if (det == 5) b->links[0]->faulted = true;
				else if (det != 1) sn_link_quarantine(a, a->links[0]);
				if (det == 1 || det == 2) sn_link_quarantine(b, b->links[0]);
				a->lose_link_down = det == 3;
				fo_run(a, b, 1, 3000);
				a->lose_link_down = false;
				if (a->sends != 1 || a->errors || b->errors || !fo_placed(a, b, c, (u8)(0x40 + k))) {
					fprintf(stderr, "failover: %s, link died after %u of %u steps, detected by %s: sends %u errors %u/%u placed %d\n",
						fo_names[c], k, steps, det == 0 ? "sender" : det == 1 ? "receiver" : det == 2 ? "both" : det == 3 ? "sender, notices lost" : det == 4 ? "sender's platform" : "receiver's platform",
						a->sends, a->errors, b->errors, fo_placed(a, b, c, (u8)(0x40 + k)));
					assert(0);
				}
				if (c == FO_SEND || c == FO_SEND_ZC) assert(b->recvs == 1);
				if (c == FO_WRITE_IMM) assert(b->imm_recvs == 1);
				/* Both ends end up with the cable quarantined, the notice acknowledged. */
				fo_run(a, b, 2, 400);
				assert(a->links[0]->lstate == SN_LS_QUARANTINED && b->links[0]->lstate == SN_LS_QUARANTINED);
				assert(!downs_pending(a) && !downs_pending(b));
				if (det >= 4) assert((det == 4 ? a : b)->link_faults == 1);
				assert(a->links[1]->lstate != SN_LS_QUARANTINED && b->links[1]->lstate != SN_LS_QUARANTINED);
				/* The QP lives on: the next operation completes on the other cable. */
				if (k == steps / 2) {
					fo_post(a, b, c, 0x77);
					fo_run(a, b, 2, 3000);
					assert(a->sends == 2 && !a->errors && !b->errors && fo_placed(a, b, c, 0x77));
				}
				release(a); release(b);
				runs++;
			}
		}
	}
	sn_stripe_percent = 0;
	printf("ok 57 - whole-attempt failover: %u runs, every operation type, the carrying link killed after every step, detected by sender, receiver, both or either's platform, or with every notice lost: one completion, byte-exact, QP survives\n", runs);
}
/* Losing both links ends the session: the QP flushes, nothing hangs. */
static void test_failover_both_links(void)
{
	struct sn_device *b, *a = pair2(&b);

	fo_post(a, b, FO_SEND_ZC, 0x12);
	sn_link_quarantine(a, a->links[0]);
	assert(!a->errors);				/* the other link carries on */
	sn_link_quarantine(a, a->links[1]);
	assert(a->errors && a->qp->attr.qp_state == IB_QPS_ERR && !a->ready.peer_epoch);
	release(a); release(b);
	puts("ok 58 - losing the last link ends the session and flushes the QP");
}
/* Silence: an up link that hears nothing for a second is quarantined, but
 * never the last one; a local stall does not count. */
static void test_link_silence(void)
{
	struct sn_device *b, *a = pair2(&b);
	unsigned int i;

	/* b stops hearing link 0 (frames to it are lost); link 1 still works. */
	for (i = 0; i < 1200 && b->links[0]->lstate != SN_LS_QUARANTINED; i++) {
		now += 1000000;
		sn_engine_progress(a); sn_engine_progress(b);
		*a->links[0]->count = 0;			/* a's link-0 frames vanish */
		deliver(a, b, NULL); deliver(b, a, NULL);
	}
	assert(b->links[0]->lstate == SN_LS_QUARANTINED && b->link_silences == 1);
	assert(i >= 999 && i < 1100);			/* about SN_LINK_SILENCE_NS */
	release(a); release(b);
	/* A single link is never quarantined for silence. */
	a = endpoint(10, 20, 100, 200);
	for (i = 0; i < 1500; i++) { now += 1000000; sn_engine_progress(a); a->count = 0; }
	assert(a->links[0]->lstate != SN_LS_QUARANTINED);
	release(a);
	/* A local stall longer than SN_PASS_GAP_NS restarts the clock. */
	a = pair2(&b);
	sn_engine_progress(a);			/* it ran ... */
	now += 2000000000ULL;			/* ... then stalled for 2 s */
	sn_engine_progress(a);
	assert(a->links[0]->lstate != SN_LS_QUARANTINED && a->links[1]->lstate != SN_LS_QUARANTINED);
	release(a); release(b);
	puts("ok 59 - silence quarantines an up link after a second, never the last link, and not across a local stall");
}
/* A control frame held 100 ms is counted, once per stall, and never acted on:
 * this NHI withholds lone frames, so it is no evidence of a dead link. The peer,
 * hearing nothing, quarantines the link for silence and says so on the other. */
static void test_link_tx_stall(void)
{
	struct sn_device *b, *a = pair2(&b);
	struct sn_link *l0 = a->links[0];
	unsigned int i;

	for (i = 0; i < 300; i++) {
		now += 1000000;
		sn_engine_progress(a); sn_engine_progress(b);
		a->links[0] = NULL;			/* a's link-0 frames never complete */
		deliver(a, b, NULL);
		a->links[0] = l0;
		deliver(b, a, NULL);
	}
	assert(l0->lstate != SN_LS_QUARANTINED && a->link_tx_stalls == 1 && !a->errors);
	/* b hears nothing on cable 0: silence, then the notice reaches a. */
	for (i = 0; i < 1200 && l0->lstate != SN_LS_QUARANTINED; i++) {
		now += 1000000;
		sn_engine_progress(a); sn_engine_progress(b);
		a->links[0] = NULL; deliver(a, b, NULL); a->links[0] = l0;
		deliver(b, a, NULL);
	}
	assert(l0->lstate == SN_LS_QUARANTINED && b->link_silences == 1 && a->link_quarantines == 1);
	assert(a->links[1]->lstate != SN_LS_QUARANTINED && !a->errors && !b->errors);
	release(a); release(b);
	/* A stalled peer stalls both links: counted, nothing quarantined. */
	a = pair2(&b);
	for (i = 0; i < 300; i++) { now += 1000000; sn_engine_progress(a); }
	assert(a->links[0]->lstate != SN_LS_QUARANTINED && a->links[1]->lstate != SN_LS_QUARANTINED);
	release(a); release(b);
	/* Ungrouped, nothing is counted. */
	a = endpoint(10, 20, 100, 200);
	for (i = 0; i < 500; i++) { now += 1000000; sn_engine_progress(a); }
	assert(a->links[0]->lstate != SN_LS_QUARANTINED && !a->link_tx_stalls);
	release(a);
	puts("ok 60 - a control frame held 100 ms is counted once per stall and never quarantines (the NHI withholds lone frames); the peer's silence takes a dead link down");
}
/* A link whose service is removed mid-operation (grouped detach), on either
 * side: the operation completes over the other link, the peer quarantines its
 * end, and the notice is resent from the device until acknowledged although
 * the link is gone. */
static void test_link_detach(void)
{
	unsigned int c, k, side;

	for (c = 0; c < FO_CASES; c++) {
		for (k = 0; k < 6; k++) {
			for (side = 0; side < 2; side++) {
				struct sn_device *b, *a = pair2(&b), *x;
				struct sn_link *gone;

				a->zc_defer = b->zc_defer = 64 * 1024;
				sn_stripe_percent = c == FO_WRITE_STRIPED ? 50 : 0;
				fo_post(a, b, c, (u8)(0x60 + k));
				fo_run(a, b, 1, k);
				x = side ? b : a; gone = x->links[0];
				sn_link_detach(x, gone);
				assert(!x->links[0] && gone->lstate == SN_LS_QUARANTINED && gone->stopped);
				assert(downs_pending(x) || !gone->peer_nonce);
				/* The notice may be lost once: it is resent. */
				x->lose_link_down = true; step(a, b, NULL, NULL); x->lose_link_down = false;
				fo_run(a, b, 1, 3000);
				assert(a->sends == 1 && !a->errors && !b->errors && fo_placed(a, b, c, (u8)(0x60 + k)));
				fo_run(a, b, 2, 400);
				assert((side ? a : b)->links[0]->lstate == SN_LS_QUARANTINED);
				assert(!downs_pending(a) && !downs_pending(b));
				fo_post(a, b, c, 0x7e);
				fo_run(a, b, 2, 3000);
				assert(a->sends == 2 && !a->errors && !b->errors && fo_placed(a, b, c, 0x7e));
				release(a); release(b);
			}
		}
	}
	sn_stripe_percent = 0;
	/* Detaching the last link ends the session. */
	{
		struct sn_device *b, *a = pair2(&b);

		sn_link_detach(a, a->links[0]);
		assert(!a->errors);
		sn_link_detach(a, a->links[1]);
		assert(!a->links[0] && !a->links[1] && a->errors && a->qp->attr.qp_state == IB_QPS_ERR);
		release(a); release(b);
	}
	puts("ok 61 - a link detached mid-operation on either side: the operation completes over the other, the peer follows, the notice outlives the link; the last link ends the session");
}
/* Our zero-copy READ owns the landing zone and the peer's zero-copy WRITE
 * that crossed it is held; then their shared link dies, after each later step
 * and with each detection. The READ restarts as a new attempt, the held WRITE
 * is dropped and the peer restarts it on the live link: both complete. */
static void test_failover_held_descriptor(void)
{
	unsigned int k, det, i, runs = 0, variant;

	/* variant bit 0: b holds its cables in the other slot order, so each
	 * host sends on a different cable; bit 1: the other cable dies. */
	for (variant = 0; variant < 4; variant++)
	for (k = 0; k < 40; k++) {
		for (det = 0; det < 5; det++) {
			struct sn_device *b, *a = pair2(&b);
			unsigned int dead = variant >> 1;
			struct sn_link *ad, *bd;

			if (variant & 1) {
				struct sn_link *t = b->links[0];

				b->links[0] = b->links[1]; b->links[1] = t;
			}
			ad = by_cable(a, dead); bd = by_cable(b, dead);

			a->zc_defer = b->zc_defer = 64 * 1024;
			memset(b->mr[1].data, 0xa1, SN_MESSAGE);	/* a's READ source */
			memset(b->mr[0].data, 0xb2, SN_MESSAGE);	/* b's WRITE source */
			post(a, SN_READ, SN_MESSAGE);
			sn_engine_progress(a);
			post(b, SN_WRITE, SN_MESSAGE);
			sn_engine_progress(b);
			deliver(b, a, NULL);
			assert(a->qp->zc_held && a->qp->zc_held_link == by_cable(a, b->links[0]->idx));
			deliver(a, b, NULL);
			for (i = 0; i < k; i++) { step(a, b, NULL, NULL); flush_inflight(a); flush_inflight(b); }
			if (det == 3) ad->faulted = true;
			else if (det == 4) bd->faulted = true;
			else {
				if (det != 1) sn_link_quarantine(a, ad);
				if (det != 0) sn_link_quarantine(b, bd);
			}
			for (i = 0; i < 3000 && (a->sends < 1 || b->sends < 1) && !a->errors && !b->errors; i++) {
				step(a, b, NULL, NULL); flush_inflight(a); flush_inflight(b);
			}
			if (a->sends != 1 || b->sends != 1 || a->errors || b->errors) {
				fprintf(stderr, "held descriptor: variant %u, cable died after %u steps, detection %u: sends %u/%u errors %u/%u last %d/%d\n",
					variant, k, det, a->sends, b->sends, a->errors, b->errors, a->last_error, b->last_error);
				for (i = 0; i < 2; i++) {
					struct sn_device *x = i ? b : a; struct sn_qp *q = x->qp;
					fprintf(stderr, " %c: active %d attempt %u sq %u zc_state %u zc_expect %d armed %d held %d zc_link %d tx_link %d resp_active %d resp_link %d resp_sent %d resp_off %u recv.active %d links %d/%d in_link %d next_seq %llu staged %d\n",
						i ? 'b' : 'a', q->active, q->attempt, q->sq_count, q->zc_state, q->zc_expect, q->zc_read_armed, q->zc_held,
						q->zc_link ? (int)q->zc_link->idx : -1, q->tx_link ? (int)q->tx_link->idx : -1,
						q->response_active, q->resp_link ? (int)q->resp_link->idx : -1, q->response_sent, q->response_offset,
						q->receive.active, x->links[0]->lstate, x->links[1]->lstate, q->in_link ? (int)q->in_link->idx : -1,
						(unsigned long long)q->next_sequence, q->zc_read_staged);
				}
				assert(0);
			}
			for (i = 0; i < SN_MESSAGE; i++) assert(a->mr[0].data[i] == 0xa1);
			for (i = 0; i < SN_MESSAGE; i++) assert(a->mr[1].data[i] == 0xb2);
			assert(!a->qp->zc_held);
			release(a); release(b);
			runs++;
		}
	}
	printf("ok 62 - a descriptor held behind our zero-copy READ when a cable dies, the hosts' slot orders equal or not (%u runs): both complete over the other cable, byte-exact\n", runs);
}
/* The hosts hold their cables in different slots, so a's READ goes on cable 0
 * and b's crossing WRITE, held behind it, on cable 1. b's READ response lands
 * late, b probes for the READ_ACK on cable 0, and only then is the WRITE
 * re-driven: its landing and ZC_READY belong on cable 1, where b bursts. */
static void test_held_descriptor_after_probe(void)
{
	struct sn_device *b, *a = pair2(&b);
	struct sn_link *t = b->links[0];
	unsigned int i;
	u64 probes;

	b->links[0] = b->links[1]; b->links[1] = t;	/* b prefers cable 1 */
	a->zc_defer = b->zc_defer = 64 * 1024;
	memset(b->mr[1].data, 0xa1, SN_MESSAGE);
	memset(b->mr[0].data, 0xb2, SN_MESSAGE);
	post(a, SN_READ, SN_MESSAGE);
	sn_engine_progress(a);
	post(b, SN_WRITE, SN_MESSAGE);
	sn_engine_progress(b);
	deliver(b, a, NULL);
	assert(a->qp->zc_held && a->qp->zc_held_link == by_cable(a, 1));
	deliver(a, b, NULL);
	probes = b->zc_read_probe;
	/* b's response flows until it is all queued; its last frames then stay
	 * in flight until b has probed for the READ_ACK. */
	for (i = 0; i < 400 && b->zc_read_probe == probes; i++) {
		step(a, b, NULL, NULL);
		flush_inflight(a);
		if (!b->qp->response_sent) flush_inflight(b);
	}
	assert(b->zc_read_probe > probes && a->qp->in_link == by_cable(a, 0) && a->qp->zc_held);
	for (i = 0; i < 3000 && (a->sends < 1 || b->sends < 1) && !a->errors && !b->errors; i++) {
		step(a, b, NULL, NULL); flush_inflight(a); flush_inflight(b);
	}
	assert(a->sends == 1 && b->sends == 1 && !a->errors && !b->errors);
	for (i = 0; i < SN_MESSAGE; i++) assert(a->mr[0].data[i] == 0xa1);
	for (i = 0; i < SN_MESSAGE; i++) assert(a->mr[1].data[i] == 0xb2);
	release(a); release(b);
	puts("ok 63 - with the hosts' slot orders differing, a READ_PROBE between the hold and the re-drive does not move the held descriptor's landing off its cable");
}
/* A link that fails inside a pass (a send finds its ring dead) no longer counts
 * as up: the other link's silence, checked later in the same pass, must not
 * quarantine it on the strength of the link that just failed. */
static void test_fault_within_pass(void)
{
	struct sn_device *b, *a = pair2(&b);
	unsigned int i;

	/* a hears nothing on link 1 for just under the silence bound. */
	for (i = 0; i < 995; i++) {
		now += 1000000;
		sn_engine_progress(a); sn_engine_progress(b);
		*b->links[1]->count = 0;
		deliver(a, b, NULL); deliver(b, a, NULL);
	}
	assert(a->links[1]->lstate != SN_LS_QUARANTINED);
	now += 10000000;			/* link 1 is now silent past the bound */
	a->links[0]->hello_due = true;		/* link 0 sends first this pass ... */
	a->links[0]->fault_on_send = true;	/* ... and that send finds it dead */
	sn_engine_progress(a);
	assert(a->links[0]->faulted && a->links[1]->lstate != SN_LS_QUARANTINED && !a->link_silences);
	now += 1000000;
	sn_engine_progress(a);
	assert(a->links[0]->lstate == SN_LS_QUARANTINED && a->link_faults == 1);
	assert(a->links[1]->lstate != SN_LS_QUARANTINED && !a->errors && a->qp->attr.qp_state == IB_QPS_RTS);
	release(a); release(b);
	puts("ok 64 - a link that fails within a pass no longer counts as the other up link for silence");
}
int main(void)
{
	puts("1..64");
	test_send(); test_write_read(); test_failures(); test_gating_window();
	test_control_overflow(); test_handshake();
	test_zc(); test_zc_rnr(); test_zc_retry_ready(); test_zc_retry_burst();
	test_zc_fallback();
	test_zc_write(); test_zc_write_retry_ready(); test_zc_write_retry_burst();
	test_zc_write_fallback(); test_zc_write_refusal();
	test_zc_retry_waits_for_drain();
	test_zc_read(); test_zc_read_retry_burst(); test_zc_read_retry_waits_for_drain();
	test_zc_read_fallback(); test_zc_read_refusal();
	test_zc_read_serializes_inbound_bursts();
	test_zc_read_lost_ack_is_recovered();
	test_zc_read_bidirectional();
	test_zc_burst_inflight_overlap();
	test_zc_read_timeout_staged_fallback();
	test_zc_read_cross_path_identity();
	test_zc_read_never_lands();
	test_zc_read_fallback_midpost_finishes();
	test_zc_read_fault_injection();
	test_zc_read_fallback_keeps_ring_usable();
	test_zc_lost_ready_keeps_ring_usable();
	test_zc_late_ready_mid_burst();
	test_zc_send_fault_injection();
	test_ack_drop();
	test_zc_send_unaligned_receive();
	test_read_ack_probe();
	test_wire_version_mismatch();
	test_keepalive_is_not_activity();
	test_write_imm_staged(); test_write_imm_zc(); test_large_message_psn0();
	test_queue_depth(); test_rnr_unlimited(); test_zc_threshold();
	test_striping(); test_striping_recovery(); test_striping_violations();
	test_striping_both_ways(); test_rtr_responder();
	test_v4_attempts();
	test_link_waits_for_association(); test_link_association(); test_link_accepts_before_echo(); test_link_quarantine_causes();
	test_failover_every_point(); test_failover_both_links(); test_link_silence();
	test_link_tx_stall(); test_link_detach(); test_failover_held_descriptor();
	test_held_descriptor_after_probe(); test_fault_within_pass();
	assert(!warnings);
	return 0;
}
