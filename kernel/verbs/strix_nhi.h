/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef STRIX_NHI_H
#define STRIX_NHI_H
#include <linux/device/faux.h>
#include <linux/dma-buf.h>
#include <linux/iosys-map.h>
#include <linux/kref.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/thunderbolt.h>
#include <linux/workqueue.h>
#include <rdma/ib_verbs.h>
#include <rdma/ib_umem.h>
#include "native_order.h"

#define SN_ABI 1
#define SN_RING_SIZE 64
/* Data ring interrupt moderation, matching thunderbolt_net's proven
 * TBNET_THROTTLING. At ~1.1 GiB/s a 4 KiB data frame otherwise raises one
 * interrupt each: measured 6,042,981 and 6,043,218 interrupts on the two data
 * rings against ~41k on the control rings. The control ring is deliberately
 * left unthrottled so ack latency stays at the ~36 us ping-pong floor. */
#define SN_DATA_THROTTLE_NS 128000
#define SN_CONTROL_RESERVE 8

/* Data-ring interrupt moderation, in ns; 0 disables it. Bulk throughput wants
 * long batching -- 128 us took the link from bimodal 18-1313 MiB/s to a
 * consistent 1182-1238 MiB/s by removing the per-frame interrupt storm -- but a
 * latency-sensitive sender moving small batches pays up to one window per batch.
 * Runtime-tunable (read-only: tb_ring_throttling requires a stopped ring, so a
 * new value takes effect on the next module load) so the knee can be measured
 * on hardware without a rebuild. Defined in main.c, consumed in ring.c. */
extern unsigned int sn_data_throttle_ns;
extern bool sn_ctl_e2e;
extern bool sn_ctl_rx_poll;

/* Zero-copy RDMA WRITE kill-switch (default on), defined in main.c and latched
 * into sn_device::zc_write by ring.c when the data plane comes up. */
extern bool sn_zc_write;
/* Zero-copy RDMA READ kill-switch (default on), latched the same way. */
extern bool sn_zc_read;
extern unsigned int sn_zc_read_fault;
extern unsigned int sn_zc_send_fault;
extern unsigned int sn_ack_drop;
extern unsigned int sn_zc_threshold;
extern unsigned int sn_stripe_percent, sn_stripe_inflight;
#define SN_SERVICE "strixv1"
#define SN_CONTROL_BYTES 112
/* Handshake retransmission intervals; loss is expected, peers retransmit. */
#define SN_HELLO_INTERVAL_NS 100000000ULL
#define SN_BIND_INTERVAL_NS 100000000ULL
#define SN_ACCESS_FLAGS (IB_ACCESS_LOCAL_WRITE | IB_ACCESS_REMOTE_WRITE | IB_ACCESS_REMOTE_READ)

struct sn_device;
/* One NHI's DMA view of an MR. Zero-copy frames point straight at these
 * addresses, and each NHI (one per cable on this platform) has its own: a
 * grouped device bursts an attempt through whichever cable carries it. */
#define SN_MR_MAPS 2
struct sn_mr_map {
	struct device *dev;	/* the NHI (a held reference); NULL: slot free */
	struct sg_table *sgt;	/* the mapped table */
	int nents;		/* its DMA-mapped entries */
	/* CPU MR beyond its first NHI: a copy of the umem's table, because
	 * dma_map_sg() writes the device's addresses into the entries. */
	struct sg_table clone;
	bool cloned;
	/* GPU MR beyond its first NHI: its own pinned attachment (the first is
	 * sn_mr::dmabuf). */
	struct ib_umem_dmabuf *dmabuf;
	/* Sequential DMA-lookup cursor, mutated only under d->lock. Bursts walk
	 * an MR forward one frame at a time, so resuming from the last position
	 * makes each lookup O(1) amortized instead of O(nents). Without it the
	 * per-frame walk was quadratic over a burst, and because dma_map_sg's
	 * merged segment count depends on allocation contiguity, throughput came
	 * out bimodal: ~1100 MiB/s on a freshly allocated contiguous MR vs
	 * 45-150 MiB/s on a fragmented one with ~2048 segments. */
	struct scatterlist *cur_sg;
	unsigned int cur_idx;
	u64 cur_off;
};
struct sn_mr {
	struct ib_mr ib;
	struct ib_umem *umem;
	struct list_head entry;
	u64 base, size, pinned;
	u32 access;
	unsigned int users;
	/* Per-NHI mappings: made on first zero-copy use for a CPU MR, at
	 * registration for a GPU MR. Slot 0 maps the umem's own table. */
	struct sn_mr_map map[SN_MR_MAPS];
	/* GPU memory (DMA-BUF) MR: the pinned attachment whose exporter mapping,
	 * made for the NHI, the data path uses as is (never re-mapped or synced
	 * here), and the CPU mapping the staged paths copy through. NULL for an
	 * ordinary CPU-page MR. See docs/GPU_DIRECT_VERBS.md. */
	struct ib_umem_dmabuf *dmabuf;
	struct iosys_map vmap;
	/* CPU MR: its pinned pages mapped contiguously for the kernel at
	 * registration, so a staged copy is one memcpy at any offset. Walking
	 * the scatterlist instead (sg_pcopy_*) skips page by page: ~1.1 us per
	 * MiB of offset, ~100 us at the far end of a 144 MiB MR (round twenty). */
	void *vaddr;
};
struct sn_cq {
	struct ib_cq ib;
	/* Guards entries/head/count/notify/failed. Completion takes it inside
	 * d->lock; poll_cq takes only this, so a polling application never waits
	 * for the poller's pass to finish (round nineteen). */
	spinlock_t lock;
	struct ib_wc entries[SN_MAX_CQE];
	unsigned int head, count, notify;
	bool failed;
};
struct sn_wqe {
	struct sn_mr *mr;	/* NULL for a receive posted with no scatter entry */
	u64 id, address, remote_address;
	u32 length, rkey, opcode, flags;
	/* SN_WRITE_IMM's immediate, network order as verbs carries it. A receive
	 * WQE that a WRITE with immediate consumed takes opcode SN_WRITE_IMM and
	 * the immediate it delivered. */
	u32 imm;
};
struct sn_qp {
	struct ib_qp ib;
	struct ib_qp_attr attr;
	struct ib_qp_init_attr init;
	struct sn_binding binding;
	struct sn_wqe sq[SN_QUEUE_DEPTH], rq[SN_QUEUE_DEPTH];
	unsigned int sq_head, sq_count, rq_head, rq_count;
	u8 *outgoing, *incoming, *read_snapshot, *read_incoming;
	struct sn_assembly receive, read_receive;
	struct sn_header read_request;
	struct sn_mr *remote_mr;
	u64 next_sequence, last_read, deadline, progress_deadline;
	u64 response_deadline, assembly_deadline, credit_revision;
	u32 last_credit;
	u32 outgoing_offset, response_offset, last_read_length;
	unsigned int retries, rnr_retries, response_retries;
	bool active, outgoing_sent, response_active, response_sent, have_last_read, rnr_wait;
	bool bound, all_signaled, destroying, credit_sent;
	/* Next BIND retransmission while unbound (ktime ns). */
	u64 next_bind;
	/* Zero-copy burst state: the sender walks NONE -> WAIT -> SENDING -> SENT;
	 * the receiver tracks the expected header-less payload by byte count. */
	unsigned int zc_state;
	u32 zc_offset;
	bool zc_expect;
	u32 zc_total, zc_received;
	/* Landing zone of the burst this side is receiving: the matched receive
	 * WQE's MR for SN_ZC_SEND, the requester-addressed remote MR for
	 * SN_ZC_WRITE, and for SN_ZC_READ the local MR of this side's own READ WQE,
	 * which the requester arms before the descriptor goes out. Set by
	 * sn_receive_zc (or the READ arm) before sn_data_recv_start and cleared the
	 * moment the expected byte count lands. Holds no reference of its own:
	 * the owner is the receive WQE, q->remote_mr or the SQ WQE, which all
	 * outlive it. */
	struct sn_mr *zc_mr;
	u64 zc_address;
	/* True while the armed landing zone belongs to this side's own zero-copy
	 * READ rather than to a peer-initiated SEND/WRITE burst: the completion is
	 * an SQ WQE and an SN_READ_ACK, not a receive WQE and an SN_ACK. */
	bool zc_read_armed;
	/* Requester: this zero-copy READ timed out and is being completed by a
	 * staged SN_READ. Responder: a staged SN_READ replaced the zero-copy
	 * response for the same operation and is waiting to be served. */
	bool zc_read_staged, response_fallback;
	/* This zero-copy READ was selected by zc_read_fault; cleared once injected. */
	bool zc_read_fault;
	/* The staged reply of a fallen-back zero-copy READ is assembled and waits for
	 * the abandoned burst to finish landing before the READ completes. */
	bool zc_read_reply_ready;
	/* This SEND was refused for zero-copy (SN_STAGED) and is resent staged. */
	bool send_staged;
	/* The active SQ operation takes the zero-copy path: sn_zc_eligible() as
	 * it stood when the operation started, so a zc_threshold change cannot
	 * move an operation between paths half way through. */
	bool zc_op;
	/* v4: the active SQ operation's attempt, from 1; requests carry it and
	 * READY/RNR/STAGED answering another attempt are ignored. */
	u32 attempt;
	/* v4 routing: the SQ attempt's link; the arrival link of the peer's
	 * latest request (replies go there); the link holding the armed landing;
	 * the link a READ response bursts on. Non-owning. */
	struct sn_link *tx_link, *in_link, *zc_link, *resp_link;
	/* A restarted attempt's dead link, by the receiver's nonce for it. */
	u64 dead_nonce;
	/* Striping (stripe_percent), sender: the split point of the active SQ
	 * operation (0 when not striped) and the next framed byte to send. */
	u32 stripe_point, stripe_offset;
	/* Receiver: the inbound operation's split point, the framed bytes placed
	 * so far, where they go, and whether the burst part has already landed. */
	u32 rx_stripe_point, rx_stripe_received;
	struct sn_mr *rx_stripe_mr;
	u64 rx_stripe_address;
	bool rx_zc_landed;
	/* zc_send_fault selection for this SEND/WRITE (SN_FAULT_*), and a ZC_READY
	 * held back to be applied right after the descriptor retransmit. */
	u8 zc_send_fault;
	bool zc_ready_held;
	/* Inbound burst descriptor held because the landing zone was busy with our
	 * own zero-copy READ response; re-driven by sn_engine_progress as soon as it
	 * frees. Header-less frames from two bursts could not be told apart, so one
	 * inbound burst at a time is the invariant this preserves. */
	bool zc_held;
	struct sn_header zc_held_header;
	/* The link the held descriptor arrived on: its ZC_READY goes there, and
	 * if that link dies the descriptor is dropped (the sender restarts the
	 * operation as a new attempt on a live link). Non-owning. */
	struct sn_link *zc_held_link;
	/* Burst-stall detection (SN_BURST_STALL_NS): when this side's outbound
	 * burst last queued a frame and its inbound burst last landed one, and
	 * whether the current stall was already recorded. */
	u64 zc_tx_moved_ns, zc_rx_moved_ns;
	bool zc_tx_stall_noted, zc_rx_stall_noted;
};
/* sn_stall_snapshot() statuses besides QP errors (positive) and 0 (drain). */
#define SN_SNAP_TIMEOUT	(-1)	/* a zero-copy ACK/retransmit timeout */
#define SN_SNAP_BURST	(-2)	/* a zero-copy burst made no progress for SN_BURST_STALL_NS */
/* No timer runs while a burst is still queueing or landing, so a burst the
 * NHI stops moving is noticed only by this: no frame queued (sender, TX ring
 * full) or landed (receiver) for 10 ms. Diagnostic only; nothing is retried. */
#define SN_BURST_STALL_NS 10000000ULL
/* Ring and QP state frozen where a zero-copy stall is detected, before the QP
 * error flushes it: the responder's latest wait for its data TX ring to drain
 * under a READ fallback, and the latest QP error other than a flush on either
 * side. tx/rx are the NHI's own view of the data rings (tb_ring_get_stats):
 * hw_posted/hw_completed say whether the hardware still owns descriptors.
 * Diagnostics only; read through the stall_snap attribute. */
struct sn_stall_snap {
	u64 count, at_ns;
	/* Age of the newest harvested data frame, and the worst gap between poller
	 * passes while work was outstanding (since boot), at snapshot time. */
	u64 since_land_ns, max_pass_gap_ns;
	int status, tx_ret, rx_ret;
	u32 data_tx_head, data_tx_tail, data_rx_head, data_rx_tail, zdata_posted;
	u32 zc_received, zc_total, response_offset;
	int zc_expect;
	unsigned int zc_state;
	bool qp, zc_read_staged, zc_read_armed, response_active, response_sent, response_fallback;
	struct tb_ring_stats tx, rx;
};
struct sn_link;
struct sn_slot {
	struct ring_frame frame;
	struct sn_link *link;
	void *buffer;
	bool done, canceled;
};
/* One Thunderbolt link (one XDomain service, i.e. one cable): its rings,
 * slots, HopIDs and path state. A device has one, or with rail_group up to
 * SN_MAX_LINKS (docs/RAIL_GROUP.md). Everything here is guarded by
 * device->lock, except slot completion flags (ring_lock) and the lock-free
 * hints noted below. */
struct sn_link {
	struct sn_device *device;
	struct tb_service *service;
	struct net_device *netdev;
	struct notifier_block net_notifier;
	/* Ring callbacks only set slot flags under ring_lock; never take
	 * device->lock. */
	spinlock_t ring_lock;
	/* The control RX ring runs in the core's polling mode: its interrupt only
	 * wakes a sleeping poller, and the poller reaps completed descriptors
	 * itself (sn_ring_reap). Set from interrupt context when the core masks
	 * the ring interrupt; the poller unmasks it before it sleeps. */
	bool rx_poll_masked;
	/* The current control RX ring was allocated in polling mode (ctl_rx_poll
	 * at its start). tb_ring_poll() must never touch a callback-mode ring:
	 * it would race the core's ring_work for the same frames. */
	bool rx_polling;
	/* keepalive_us: when the control TX ring last sent anything. */
	u64 last_tx_ns;
	/* Grouped: the pass in which the control RX ring last yielded a frame;
	 * idle SN_RX_IDLE_NS, it goes back to its interrupt (ring.c). */
	u64 rx_seen_ns;
	/* The current landing's MR and its mapping for this link's NHI, cached
	 * by sn_data_recv_start for the per-pass reposts. Non-owning. */
	struct sn_mr *zdata_map_mr;
	struct sn_mr_map *zdata_map;
	struct tb_ring *tx_ring, *rx_ring;
	struct sn_slot tx[SN_RING_SIZE], rx[SN_RING_SIZE];
	unsigned int tx_head, tx_tail, rx_tail;
	/* Zero-copy data ring pair (header-less payload frames landing directly
	 * in MR pages). Present only when a second ring HopID is available
	 * (thunderbolt-net absent); otherwise the driver is staged-only. */
	struct tb_ring *data_tx_ring, *data_rx_ring;
	struct sn_slot data_tx[SN_RING_SIZE], data_rx[SN_RING_SIZE];
	unsigned int data_tx_head, data_tx_tail, data_rx_head, data_rx_tail;
	u32 zdata_posted;	/* bytes of the expected burst posted to data_rx_ring */
	int in_hop, out_hop;
	/* Zero-copy data-plane HopIDs (second path tuple); -1 when unavailable. */
	int in_hop2, out_hop2;
	bool zc_unavail;
	/* This link's zero-copy data plane is up (ring.c). */
	bool zdata;
	/* Its carrier: thunderbolt-net's, or always up without it. */
	bool carrier;
	bool paths_active, rings_started, rx_primed, net_gone;
	/* The data ring pair is started. Like rings_started for the control pair,
	 * it makes sn_rings_stop() idempotent: that call is retried while the core
	 * answers EAGAIN, and tb_ring_stop() warns on a ring already stopped. */
	bool data_rings_started;
	bool reset_rings, static_published;
	/* v4 link state (protocol.c): this incarnation's nonce, drawn at probe;
	 * the peer's, recorded from its first LINK_HELLO; whether the peer has
	 * echoed ours; SN_LS_*; an echo owed at once; the next periodic
	 * LINK_HELLO; the last frame of the current pairing; whether the peer
	 * runs the data plane on this link. Own control queue. */
	u64 nonce, peer_nonce;
	bool peer_echoed, hello_due, peer_zdata;
	u8 lstate;
	u64 next_link_hello, last_rx_ns;
	struct sn_header control[SN_CONTROL_SLOTS];
	unsigned int control_head, control_count;
	/* Grouped only: a link-scoped failure the platform saw (canceled slot,
	 * failed repost, CRC or overrun, the XDomain going away). The engine
	 * quarantines the link at the start of its next pass, between steps,
	 * and sends on it meanwhile report -EAGAIN. */
	bool faulted;
	/* When the control TX ring last completed a frame, or last went from
	 * empty to holding one; the stall already counted (link_tx_stalls,
	 * SN_LINK_TX_STALL_NS: diagnostic only). */
	u64 tx_moved_ns, tx_stall_at;
	/* Grouped lifecycle (main.c), under sn_groups_lock: on the pending list
	 * until the rendezvous attaches it to its peer's group; being removed;
	 * held by the rendezvous work right now; in a group (device set). */
	struct list_head pending_entry;
	bool removing, rendezvous_busy, attached;
	/* The rendezvous work's own: when it first looked at the link, and
	 * whether the missing peer token was reported. */
	unsigned long pending_since;
	bool token_warned;
};
/* A quarantined pairing (our nonce, the peer's), announced as SN_LINK_DOWN on
 * every up link each SN_LINK_HELLO_NS until the peer acknowledges it. Held by
 * the device, so the notice outlives a link whose service is removed. */
struct sn_down {
	u64 n, p, next;
	bool pending;
};
struct sn_device {
	struct ib_device ib;
	/* The device's links, in slot order (see struct sn_link). The poller
	 * reads the array without d->lock; a link is unpublished only while the
	 * poller is parked. */
	struct sn_link *links[SN_MAX_LINKS];
	/* Grouped (rail_group): link failures quarantine the link and the QP
	 * carries on over another. Otherwise the device has one link and a link
	 * failure is the QP's, as before rail groups. */
	bool grouped;
	/* Rail group (main.c): the sysfs parent, which links come and go under;
	 * the lifecycle mutex (attach, detach, shutdown; before sn_groups_lock
	 * and d->lock) with the poller park count; links attached (under
	 * sn_groups_lock) and the group's state; its entry in the LIVE list and
	 * its reference count, whose release frees the ib_device. */
	struct faux_device *faux;
	struct mutex lifecycle;
	unsigned int parked, attached, serial;
	bool dying, shut_down;
	struct list_head group_entry;
	struct kref kref;
	u64 link_attaches, link_detaches;
	/* v4: this module instance's token, and the peer's (learned from its
	 * first LINK_HELLO; any other later quarantines that link). */
	u64 token_hi, token_lo, peer_token_hi, peer_token_lo;
	u64 link_quarantines, link_silences, attempts_superseded, link_faults, link_tx_stalls;
	/* Our own operations restarted as a new attempt on another link. */
	u64 attempts_restarted;
	struct sn_down downs[SN_DOWN_SLOTS];
	unsigned int down_evict;
	/* When the engine last ran: a long gap is no evidence of silence. */
	u64 last_engine_ns;
	/* Serializes uverbs objects, worker copies, admission, and property state,
	 * for the device and its link. */
	struct mutex lock;
	/* keepalive_us: when the session last carried real traffic (any frame but
	 * SN_CREDIT, either way), which bounds the keepalive to
	 * keepalive_window_us; and a pending request for the engine to send one
	 * ignored SN_CREDIT (round nineteen). The link has the TX-idle clock. */
	u64 last_activity_ns;
	bool keepalive_due;
	/* Resident poller: replaces the delayed_work whose dispatch latency
	 * (ring_work then the work item) dominated receive latency.
	 * poll_kick is the explicit wake latch: wait_event re-tests its
	 * condition on every wake and sleeps again when it is false, so a
	 * bare wake_up can be lost when the ring peek has not yet observed
	 * the frame. Every sn_schedule sets the latch first. */
	struct task_struct *thread;
	wait_queue_head_t poll_wait;
	bool poll_kick;
	/* Some link's zero-copy data plane is up (ring.c, sn_device_ready_update):
	 * the engine may choose zero-copy. A grouped link is not ready without
	 * one, so every link an attempt can take has it. */
	bool zdata;
	/* Latched from the zc_write module parameter when the data plane comes up.
	 * A per-device field rather than a global read in protocol.c so the offline
	 * engine suite (which compiles protocol.c against stubs and never links
	 * main.c) needs no new symbol. */
	bool zc_write;
	/* Latched from the zc_read module parameter the same way; default on. */
	bool zc_read;
	bool dead, registered;
	bool have_context, have_pd;
	unsigned int cq_count, mr_count;
	u64 pinned, key_serial, qpn_serial;
	u64 tx_frames, rx_frames, bad_frames, send_bytes, write_bytes, read_bytes;
	u64 zc_bursts, zc_aborts, zc_retries;
	/* Poller diagnostics: written only by the poller thread. */
	u64 poll_passes, poll_sleeps, poll_wake_kick, poll_wake_tick;
	u64 sched_calls, rnr_sent;
	/* Zero-copy READ observability. zc_retries cannot see READ retransmits: a
	 * READ requester queues no payload, so its zc_state stays SN_ZC_NONE and the
	 * zc_retries increment in the retry path never fires. These count what it
	 * misses, plus the two silent-drop outcomes of an unexpected sequence. */
	u64 zc_read_retx, zc_read_dup_inflight, zc_read_rearm, zc_seq_ahead, zc_seq_stale;
	/* zc_read_dup_inflight = posting + undrained. */
	u64 zc_read_dup_posting, zc_read_dup_undrained;
	u64 zc_read_fallback, zc_read_fallback_served;
	/* Responder-side exits of the zero-copy READ fallback path (diagnostic). */
	u64 zc_fb_wait_midpost, zc_fb_wait_drain, zc_fb_reserve, zc_read_req_drop, zc_resp_retry_exc, zc_resp_start_exc;
	/* Zero-copy READs requested, and timeouts forced on them by zc_read_fault. */
	u64 zc_read_ops, zc_read_fault_injected;
	/* Zero-copy SEND/WRITEs sent, zc_send_fault injections, and duplicate burst
	 * descriptors that met a receive still in progress. */
	u64 zc_send_ops, zc_send_fault_injected, zc_desc_dup;
	/* Descriptor re-sends as ACK probes after a drained burst timed out. */
	u64 zc_ack_probe;
	/* ACK/READ_ACKs sent (counted only while ack_drop is set) and dropped. */
	u64 ack_seen, ack_dropped;
	/* Zero-copy SENDs refused for an unaligned receive (receiver), and SENDs
	 * resent staged after such a refusal (sender). */
	u64 zc_send_refused, zc_send_fallback;
	/* Frames from a peer that speaks another wire version, and READ probes this
	 * host sent to recover a lost READ_ACK. */
	u64 version_mismatch, zc_read_probe;
	/* Zero-copy bursts that stalled for SN_BURST_STALL_NS, either side. */
	u64 zc_burst_stalls;
	/* Striped operations sent, and framed bytes sent and placed. */
	u64 stripe_ops, stripe_tx_bytes, stripe_rx_bytes;
	struct sn_stall_snap snap_drain, snap_err, snap_tmo, snap_burst;
	/* Poller timing for stall diagnosis: when a data frame was last harvested,
	 * when the last pass started and whether it left work outstanding, and the
	 * worst gap between passes that started with work outstanding. */
	u64 last_land_ns, last_pass_ns, max_pass_gap_ns;
	bool pass_busy;
	struct list_head mrs;
	struct sn_qp *qp;
	/* CQE identities; see sn_wc_qp(). Only qp_num is ever set or read. */
	struct ib_qp wc_qp[2];
	struct sn_readiness ready;
	union ib_gid gid, peer_gid;
	/* Consecutive invalid remote directory snapshots; see sn_snapshot_check(). */
	unsigned int invalid_snapshots;
	/* Next allowed renotification while not ready; see sn_pass(). */
	unsigned long renotify_after;
	/* Next HELLO retransmission (ktime ns); session handshake is timer-driven. */
	u64 next_hello;
	/* Peer advertised SN_CAP_ZDATA in its HELLO caps. */
	bool peer_zc;
	/* Our HELLO caps: SN_CAPS_V1 plus SN_CAP_ZDATA when the data rings are up. */
	u32 caps;
};
static inline struct sn_device *sn_dev(struct ib_device *ib)
{
	return container_of(ib, struct sn_device, ib);
}
static inline struct sn_qp *sn_qp(struct ib_qp *ib)
{
	return container_of(ib, struct sn_qp, ib);
}
static inline struct sn_cq *sn_cq(struct ib_cq *ib)
{
	return container_of(ib, struct sn_cq, ib);
}
extern const struct ib_device_ops sn_verbs_ops;
struct ib_mr *sn_reg_user_mr(struct ib_pd *, u64, u64, u64, int,
			   struct ib_dmah *, struct ib_udata *);
int sn_dereg_mr(struct ib_mr *, struct ib_udata *);
void sn_schedule(struct sn_device *d);
int sn_publish(struct sn_link *l);
void sn_qp_error(struct sn_qp *q, enum ib_wc_status status);
int sn_complete(struct sn_qp *q, struct sn_wqe *w, bool receive,
		enum ib_wc_status status, u32 length);
struct sn_mr *sn_mr_get(struct sn_qp *q, u32 key, u64 address, u32 length, u32 access);
void sn_mr_put(struct sn_mr *m);
int sn_mr_copy(struct sn_mr *m, u64 address, void *buffer, u32 length, bool to_mr);
struct ib_mr *sn_reg_user_mr_dmabuf(struct ib_pd *pd, u64 offset, u64 length,
				   u64 iova, int fd, int access,
				   struct ib_dmah *dmah,
				   struct uverbs_attr_bundle *attrs);
int sn_link_send(struct sn_link *l, struct sn_header *h, const void *payload, bool control);
/* Frames queued on the link's control TX ring and not yet sent (ring.c). */
unsigned int sn_link_tx_queued(struct sn_link *l);
/* The link's rings and paths are up (ring.c). */
bool sn_link_local_ready(const struct sn_link *l);
/* Stop a quarantined link's rings; tb_ring_stop joins their callbacks (ring.c). */
void sn_link_stop(struct sn_link *l);
void sn_control_clear(struct sn_device *d);
/* Quarantine a link whose service is going away and unpublish it; d->lock
 * held, poller parked (protocol.c). */
void sn_link_detach(struct sn_device *d, struct sn_link *l);
/* A CPU pointer to the MR's bytes at address, or NULL when the MR has no
 * kernel mapping that can be read directly (mr.c). */
const void *sn_mr_cpu(struct sn_mr *m, u64 address);
int sn_rings_start(struct sn_link *l);
int sn_rings_stop(struct sn_link *l);
/* The peer sent a frame for another wire version (d->version_mismatch already
 * counted it). Reports the first one in the open; ring.c. */
void sn_peer_version_mismatch(struct sn_device *d, unsigned int version);
void sn_ring_receive(struct sn_device *d);
bool sn_ring_pending(struct sn_device *d);
void sn_ring_poll_rearm(struct sn_device *d);
void sn_data_receive(struct sn_device *d);
/* Recompute the device's aggregate readiness, data plane and HELLO caps from
 * its links (ring.c). */
void sn_device_ready_update(struct sn_device *d);
/* A link-scoped failure: grouped, mark the link for quarantine and return
 * -EAGAIN; otherwise return err (ring.c). */
int sn_link_error(struct sn_link *l, int err);
/* The NHI a link's rings DMA through. */
static inline struct device *sn_link_nhi(const struct sn_link *l)
{
	return tb_service_parent(l->service)->tb->nhi->dev;
}
/* The MR's mapping for the link's NHI, made on first use for a CPU MR;
 * ERR_PTR when it has none and cannot get one (mr.c). */
struct sn_mr_map *sn_mr_mapping(struct sn_link *l, struct sn_mr *m);
/* The existing mapping for an NHI, or NULL (mr.c). */
struct sn_mr_map *sn_mr_find_map(struct sn_mr *m, struct device *dev);
dma_addr_t sn_mr_dma(struct sn_mr *m, struct sn_mr_map *map, u64 address, u32 *max_len);

/* Zero-copy data-plane platform hooks (kernel: ring.c; tests: modeled).
 * sn_data_send_burst queues header-less payload frames for the active SQ op
 * from its MR, returning 0 when the whole message is queued, -EAGAIN when
 * the data ring is full. sn_data_response_burst does the same for a zero-copy
 * READ response, which has no SQ WQE and bursts from the source MR the request
 * named. sn_data_recv_start posts the q->zc_mr pages at q->zc_address for the
 * expected burst. There is deliberately no way to restart a data RX ring on its
 * own: hardware showed a one-sided restart starves the peer's data TX of E2E
 * credits, so its next burst is never sent (docs/ZEROCOPY_VERBS.md, rounds nine
 * and eleven). */
int sn_data_send_burst(struct sn_link *l, struct sn_qp *q);
int sn_data_response_burst(struct sn_link *l, struct sn_qp *q);
int sn_data_recv_start(struct sn_link *l, struct sn_qp *q);
/* Abort an in-progress burst and reclaim both data rings (called from
 * sn_engine_reset so an aborted burst cannot poison the rings). */
void sn_data_abort(struct sn_device *d);
/* Freeze the ring and QP state for diagnosis: status 0 records a drain wait
 * (at most once per millisecond), a negative status an ACK/retransmit timeout,
 * anything else a QP error with that status. */
void sn_stall_snapshot(struct sn_device *d, struct sn_qp *q, int status);
/* True once every burst frame this host posted has been consumed by the NHI.
 * The zero-copy retry path must not restart a burst while frames are still
 * queued: they cannot be recalled, and the peer counts them into the new attempt
 * after it zeroes zc_received for the retransmitted descriptor. E2E neither loses
 * nor reorders frames, so once every posted slot is done, nothing more from the
 * superseded attempt can still arrive. */
bool sn_data_tx_drained(struct sn_link *l);
void sn_engine_zc_bytes(struct sn_qp *q, u32 bytes);
int sn_data_rings_start(struct sn_link *l);
void sn_engine_receive(struct sn_device *d, struct sn_link *l, const void *frame, size_t bytes);
void sn_engine_progress(struct sn_device *d);
void sn_engine_reset(struct sn_qp *q);
#endif
