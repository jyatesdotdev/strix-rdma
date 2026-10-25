/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef STRIX_NHI_NATIVE_WIRE_H
#define STRIX_NHI_NATIVE_WIRE_H

#ifdef __KERNEL__
#include <linux/crc32.h>
#include <linux/types.h>
#include <linux/string.h>
typedef u8 sn_u8;
typedef u32 sn_u32;
typedef u64 sn_u64;
#else
#include <stdint.h>
#include <stddef.h>
#include <string.h>
typedef uint8_t sn_u8;
typedef uint32_t sn_u32;
typedef uint64_t sn_u64;
#endif

#define SN_MAGIC 0x534e4831U /* SNH1; not compatible with USB4STREAM or TVD1 */
/* Wire version, carried in every frame header. Version 1 was SEND/WRITE/READ
 * plus their zero-copy forms. Version 2 adds the SN_STAGED refusal status and
 * the SN_READ_PROBE recovery frame. Version 3 adds RDMA WRITE with immediate
 * (SN_WRITE_IMM, SN_ZC_WRITE_IMM and the imm field at bytes 100..103), queues
 * of 16, zero-copy messages up to SN_MAX_MESSAGE, sequence 0 on zero-copy
 * descriptors (an SQ PSN of 0 is legal), and striping: a zero-copy SEND or
 * WRITE descriptor's offset may split the message, the bytes from it on
 * travelling as SN_STRIPE frames on the control ring while the rest bursts on
 * the data ring. A QP still in RTR binds too, as a responder (SN_BIND_RTR).
 * Version 4 (docs/RAIL_GROUP.md) numbers every operation's attempts: requests
 * carry the attempt in ack_sequence, READY and ACK echo it in offset, and an
 * attempt that supersedes one whose link died names that link's receiver-side
 * nonce in an 8-byte payload. It adds SN_LINK_HELLO and SN_LINK_DOWN, the
 * per-link incarnation handshake. A peer speaking a different version is
 * refused at the first frame it sends, rather than forming a session that then
 * fails in the middle of an operation: the two builds no longer agree on what
 * these values mean, and only an exact match is safe. */
#define SN_VERSION 4U
#define SN_HEADER 112U
#define SN_FRAME 4096U
#define SN_PAYLOAD (SN_FRAME - SN_HEADER)
/* Largest message the staged path carries: each QP's staging buffers are this
 * size. READs, whose zero-copy form falls back to staged, stop here too. */
#define SN_MESSAGE (2U * 1024U * 1024U)
/* Largest SEND/WRITE: above SN_MESSAGE only the zero-copy data plane carries
 * it, so its buffers must be frame aligned (checked at post time). */
#define SN_MAX_MESSAGE (64U * 1024U * 1024U)
#define SN_QUEUE_DEPTH 16U
#define SN_MAX_CQE 64U
#define SN_MAX_MRS 4U
#define SN_MR_BYTES (256U * 1024U * 1024U)
/* Aggregate pin budget: gufo's TP2 registers two 144 MiB windows. */
#define SN_PIN_BYTES (512U * 1024U * 1024U)
#define SN_PSN_MAX 0xffffffU
/* v4: attempts of one operation run 1..SN_ATTEMPT_MAX. */
#define SN_ATTEMPT_MAX SN_PSN_MAX
/* v4: payload of a superseding attempt's descriptor or READ request: the
 * receiver-side incarnation nonce of the link the previous attempt died on. */
#define SN_DEAD_NONCE_BYTES 8U

/* Values and byte offsets are a wire contract, never a C structure layout.
 * Existing values are frozen; a new operation takes the next free value. */
enum sn_opcode {
	SN_SEND = 1, SN_WRITE = 2, SN_READ = 3, SN_READ_REPLY = 4,
	SN_ACK = 5, SN_READ_ACK = 6, SN_CREDIT = 7,
	SN_HELLO = 8, SN_HELLO_ACK = 9, SN_BIND = 10, SN_BIND_ACK = 11,
	SN_ZC_SEND = 12, SN_ZC_READY = 13, SN_ZC_WRITE = 14, SN_ZC_READ = 15,
	SN_READ_PROBE = 16,
	/* RDMA WRITE with immediate (v3): a WRITE that also consumes one posted
	 * receive at the responder and completes it with the immediate. */
	SN_WRITE_IMM = 17, SN_ZC_WRITE_IMM = 18,
	/* v3: the framed part of a striped zero-copy operation, placed at its
	 * offset into the operation the descriptor announced. */
	SN_STRIPE = 19,
	/* v4: per-link incarnation handshake and the notice that one died. */
	SN_LINK_HELLO = 20, SN_LINK_DOWN = 21
};
/* SN_LINK_DOWN status: a notice, or its acknowledgement. */
#define SN_LINK_NOTICE	0U
#define SN_LINK_ACKED	1U
/* BIND/BIND_ACK total: the sender is still in RTR, a responder only, so its
 * sequence field (its SQ PSN) means nothing yet and is not checked (v3). */
#define SN_BIND_RTR 0x1U
/* HELLO/HELLO_ACK capability bits in total: v1 is SEND/WRITE/READ. */
#define SN_CAPS_V1 0x7U
#define SN_CAP_ZDATA 0x8U
#define SN_CAPS_V2 0xfU
#define SN_CAPS_KNOWN SN_CAPS_V2
/* Zero-copy burst states (sn_qp.zc_state). */
#define SN_ZC_NONE	0
#define SN_ZC_WAIT	1
#define SN_ZC_SENDING	2
#define SN_ZC_SENT	3
/* READs larger than this use the header-less data-ring path when the peer
 * advertised SN_CAP_ZDATA. A READ's staged form snapshots the whole source and
 * replies through one ring: 26% slower at 2 MiB, so READ keeps this. */
#define SN_ZC_THRESHOLD	65536
/* The default of the zc_threshold parameter, the same limit for SEND and WRITE.
 * Staged up to 1 MiB won both of round twenty's patterns at every size: up to
 * 2x at the median exchanging both ways at once, as tensor parallelism does,
 * and no 100-200 ms withheld-frame stalls. One way, zero-copy pulls ahead from
 * 1 MiB, and 2 MiB bulk keeps its throughput. Not a wire value. */
#define SN_ZC_SEND_THRESHOLD	(1024U * 1024U)
enum sn_status {
	SN_OK = 0, SN_RNR = 1, SN_ACCESS = 2, SN_LENGTH = 3,
	SN_PROTOCOL = 4,
	/* The receive matched by a zero-copy SEND cannot take header-less frames
	 * (not frame aligned); resend the same operation on the staged path. */
	SN_STAGED = 5
};
struct sn_header {
	sn_u32 opcode, total, src_qpn, dst_qpn;
	sn_u64 src_generation, dst_generation, src_epoch, dst_epoch;
	sn_u64 sequence, ack_sequence;
	sn_u32 offset, length;
	sn_u64 address;
	sn_u32 rkey, status;
	/* The immediate of SN_WRITE_IMM/SN_ZC_WRITE_IMM, as the verbs caller
	 * supplied it (already network order there); 0 in every other frame. */
	sn_u32 imm;
};
struct sn_binding {
	sn_u64 local_epoch, peer_epoch, local_generation, peer_generation;
	sn_u32 local_qpn, peer_qpn;
};
struct sn_readiness {
	sn_u64 local_epoch, peer_epoch, local_echo, peer_echo;
	unsigned int rx_primed, rings_started, paths_active, peer_ready, carrier;
};

static inline sn_u32 sn_get32(const sn_u8 *p)
{
	return (sn_u32)p[0] << 24 | (sn_u32)p[1] << 16 |
	       (sn_u32)p[2] << 8 | p[3];
}
static inline sn_u64 sn_get64(const sn_u8 *p)
{
	return (sn_u64)sn_get32(p) << 32 | sn_get32(p + 4);
}
static inline void sn_put32(sn_u8 *p, sn_u32 v)
{
	p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}
static inline void sn_put64(sn_u8 *p, sn_u64 v)
{
	sn_put32(p, v >> 32); sn_put32(p + 4, (sn_u32)v);
}
/* Frame CRC: CRC-32C (reflected polynomial 0x82f63b78, inverted at both ends)
 * over the whole frame, with the CRC field 96..99 logically zero. No
 * authentication is implied. This bit-serial loop is the definition; the
 * offline tests use it and pin it to the standard CRC-32C check value. */
static inline sn_u32 sn_crc_reference(const sn_u8 *p, size_t n)
{
	sn_u32 crc = ~0U;
	size_t i;
	unsigned int bit;

	for (i = 0; i < n; i++) {
		crc ^= (i >= 96 && i < 100) ? 0 : p[i];
		for (bit = 0; bit < 8; bit++)
			crc = (crc >> 1) ^ (0x82f63b78U & (0U - (crc & 1)));
	}
	return ~crc;
}
/* The kernel computes the same value with the arch-accelerated crc32c()
 * library; sn_init() refuses to load if the two ever disagree. The bit-serial
 * loop cost about 25 us per 4 KiB frame on this hardware, paid on every send
 * and every receive, which made each additional staged frame cost about 27 us
 * (docs/ZEROCOPY_VERBS.md, round nineteen). The wire value is unchanged. */
static inline sn_u32 sn_crc(const sn_u8 *p, size_t n)
{
#ifdef __KERNEL__
	static const sn_u8 zero[4];
	sn_u32 crc;

	if (n <= 96)
		return ~crc32c(~0U, p, n);
	crc = crc32c(~0U, p, 96);
	crc = crc32c(crc, zero, (n < 100 ? n : 100) - 96);
	if (n > 100)
		crc = crc32c(crc, p + 100, n - 100);
	return ~crc;
#else
	return sn_crc_reference(p, n);
#endif
}
static inline int sn_qp_fields_valid(const struct sn_header *h)
{
	return h->src_qpn && h->src_qpn <= SN_PSN_MAX && h->dst_qpn &&
	       h->dst_qpn <= SN_PSN_MAX && h->src_generation &&
	       h->dst_generation && h->src_epoch && h->dst_epoch;
}
static inline int sn_write_opcode(sn_u32 opcode)
{
	return opcode == SN_WRITE || opcode == SN_WRITE_IMM;
}
/* A zero-copy SEND/WRITE descriptor's offset is 0, or the frame-aligned split
 * point of a striped operation: bytes from it on arrive as SN_STRIPE frames. */
static inline int sn_split_valid(const struct sn_header *h)
{
	return !h->offset || (!(h->offset & (SN_FRAME - 1)) && h->offset < h->total);
}
static inline int sn_attempt_valid(sn_u64 attempt)
{
	return attempt >= 1 && attempt <= SN_ATTEMPT_MAX;
}
/* A zero-copy descriptor, SN_READ or SN_ZC_READ carries no message bytes; its
 * only payload is the dead nonce of a superseding attempt (v4). */
static inline int sn_dead_nonce_valid(const struct sn_header *h)
{
	return !h->length || (h->length == SN_DEAD_NONCE_BYTES && h->ack_sequence > 1);
}
/* Frames that carry message bytes: payload within [offset, total). */
static inline int sn_data_bounds_valid(const struct sn_header *h)
{
	return h->offset <= h->total && h->length <= h->total - h->offset;
}
static inline int sn_header_valid(const struct sn_header *h)
{
	/* Staged frames assemble in SN_MESSAGE staging buffers, and a READ's
	 * zero-copy form can fall back to staged: only zero-copy SEND and WRITE
	 * bursts may describe more. */
	int staged = h->total <= SN_MESSAGE;

	if (h->total > SN_MAX_MESSAGE || h->length > SN_PAYLOAD)
		return 0;
	if (h->imm && h->opcode != SN_WRITE_IMM && h->opcode != SN_ZC_WRITE_IMM)
		return 0;
	switch (h->opcode) {
	case SN_SEND:
	case SN_READ_REPLY:
	case SN_WRITE:
	case SN_WRITE_IMM:
		/* ack_sequence: the attempt (a READ_REPLY's is its READ's). */
		if (!staged || !sn_qp_fields_valid(h) || !sn_data_bounds_valid(h) ||
		    !sn_attempt_valid(h->ack_sequence)) return 0;
		if (!sn_write_opcode(h->opcode) && (h->address || h->rkey))
			return 0;
		if (h->status ||
		    (h->total && !h->length) ||
		    (!h->total && (h->length || h->offset)))
			return 0;
		if (sn_write_opcode(h->opcode) && (!h->rkey ||
		    h->address > ~(sn_u64)0 - h->total))
			return 0;
		return 1;
	case SN_READ:
		return staged && sn_qp_fields_valid(h) && !h->offset && sn_dead_nonce_valid(h) &&
		       !h->status && sn_attempt_valid(h->ack_sequence) && h->rkey &&
		       h->address <= ~(sn_u64)0 - h->total;
	case SN_ZC_SEND:
		/* Zero-copy SEND burst descriptor: total carries the whole message and
		 * payload follows as header-less frames on the data ring. The landing
		 * zone is a receive WQE the responder posted, so address/rkey are
		 * forbidden here exactly as they are for a staged SN_SEND. */
		return sn_qp_fields_valid(h) && h->total && sn_dead_nonce_valid(h) && sn_split_valid(h) &&
		       !h->address && !h->rkey && !h->status && sn_attempt_valid(h->ack_sequence);
	case SN_ZC_WRITE:
	case SN_ZC_WRITE_IMM:
		/* Zero-copy WRITE burst descriptor: same header-less data-ring payload,
		 * but the responder places it in the requester's named remote MR, so
		 * address/rkey are required exactly as they are for a staged SN_WRITE. */
		return sn_qp_fields_valid(h) && h->total && sn_dead_nonce_valid(h) && sn_split_valid(h) &&
		       h->rkey && !h->status && sn_attempt_valid(h->ack_sequence) &&
		       h->address <= ~(sn_u64)0 - h->total;
	case SN_STRIPE:
		/* Framed bytes of a striped operation: sequence names it, total
		 * repeats its length, offset is absolute. Not bounded by the staged
		 * limit: these place straight into the target, never a staging buffer.
		 * The split point is a nonzero frame boundary, so a stripe never sits
		 * at offset 0 the way a staged SEND's first fragment does. */
		return sn_qp_fields_valid(h) && h->total && h->length && h->offset >= SN_FRAME &&
		       sn_data_bounds_valid(h) && !h->address && !h->rkey && !h->status &&
		       sn_attempt_valid(h->ack_sequence);
	case SN_ZC_READ:
		/* Zero-copy READ request: the responder bursts the reply as header-less
		 * frames from the named source MR, so address/rkey are required exactly
		 * as they are for a staged SN_READ. The requester arms its own landing
		 * zone before sending this, so no SN_ZC_READY follows it. */
		return staged && sn_qp_fields_valid(h) && h->total && sn_dead_nonce_valid(h) &&
		       !h->offset && h->rkey && !h->status && sn_attempt_valid(h->ack_sequence) &&
		       h->address <= ~(sn_u64)0 - h->total;
	case SN_ZC_READY:
		/* ack_sequence carries the burst operation serial, offset (v4) the
		 * attempt it answers. */
		return sn_qp_fields_valid(h) && !h->total && !h->length &&
		       sn_attempt_valid(h->offset) &&
		       !h->address && !h->rkey && !h->sequence && !h->status;
	case SN_ACK:
		/* offset (v4): the attempt answered; 0 when the reply is a retained
		 * result that does not depend on the attempt. */
		return sn_qp_fields_valid(h) && !h->total && !h->length &&
		       h->offset <= SN_ATTEMPT_MAX &&
		       !h->address && !h->rkey && !h->sequence && h->status <= SN_STAGED;
	case SN_READ_PROBE:
		/* Asks whether the peer completed the READ with this serial: a
		 * zero-copy READ response is never re-burst, so its READ_ACK can only
		 * be recovered by asking. total is the message length, as in the
		 * response header it refers to; ack_sequence the READ's attempt. */
		return staged && sn_qp_fields_valid(h) && h->total && !h->length &&
		       !h->offset && !h->address && !h->rkey && !h->status &&
		       sn_attempt_valid(h->ack_sequence);
	case SN_READ_ACK:
		return sn_qp_fields_valid(h) && !h->total && !h->length && !h->offset &&
		       !h->address && !h->rkey && !h->sequence && !h->status;
	case SN_CREDIT:
		/* Sequence is a monotonic credit revision, total is available RQ. */
		return sn_qp_fields_valid(h) && h->total <= SN_QUEUE_DEPTH && !h->length &&
		       !h->offset && !h->address && !h->rkey && !h->status && !h->ack_sequence;
	case SN_HELLO:
		/* dst_epoch is 0 until the peer is known; total carries capabilities. */
		return h->src_epoch && h->total && !(h->total & ~SN_CAPS_KNOWN) &&
		       !h->src_qpn && !h->dst_qpn && !h->src_generation &&
		       !h->dst_generation && !h->sequence && !h->ack_sequence &&
		       !h->offset && !h->length && !h->address && !h->rkey && !h->status;
	case SN_HELLO_ACK:
		return h->src_epoch && h->dst_epoch && h->total &&
		       !(h->total & ~SN_CAPS_KNOWN) &&
		       !h->src_qpn && !h->dst_qpn && !h->src_generation &&
		       !h->dst_generation && !h->sequence && !h->ack_sequence &&
		       !h->offset && !h->length && !h->address && !h->rkey && !h->status;
	case SN_BIND:
		/* dst_generation is 0; the ACK echoes it. sequence/ack are our PSNs. */
		return h->src_qpn && h->src_qpn <= SN_PSN_MAX && h->dst_qpn &&
		       h->dst_qpn <= SN_PSN_MAX && h->src_generation &&
		       !h->dst_generation && h->src_epoch && h->dst_epoch &&
		       h->sequence <= SN_PSN_MAX && h->ack_sequence <= SN_PSN_MAX &&
		       !(h->total & ~SN_BIND_RTR) && !h->offset && !h->length && !h->address &&
		       !h->rkey && !h->status;
	case SN_BIND_ACK:
		return h->src_qpn && h->src_qpn <= SN_PSN_MAX && h->dst_qpn &&
		       h->dst_qpn <= SN_PSN_MAX && h->src_generation &&
		       h->dst_generation && h->src_epoch && h->dst_epoch &&
		       h->sequence <= SN_PSN_MAX && h->ack_sequence <= SN_PSN_MAX &&
		       !(h->total & ~SN_BIND_RTR) && !h->offset && !h->length && !h->address &&
		       !h->rkey && !h->status;
	case SN_LINK_HELLO:
		/* v4: sequence/ack_sequence the sender's host instance token (128
		 * bits, nonzero), src_epoch its incarnation nonce N for this link,
		 * dst_epoch the peer nonce it has recorded (0 until known), total its
		 * capabilities for this link. Nothing QP-scoped. */
		return h->src_epoch && (h->sequence || h->ack_sequence) &&
		       !(h->total & ~SN_CAPS_KNOWN) &&
		       !h->src_qpn && !h->dst_qpn && !h->src_generation && !h->dst_generation &&
		       !h->offset && !h->length && !h->address && !h->rkey && !h->status;
	case SN_LINK_DOWN:
		/* v4: the dead pairing as the sender saw it (its N, its recorded P),
		 * its token, and whether this is the notice or its acknowledgement. */
		return h->src_epoch && h->dst_epoch && (h->sequence || h->ack_sequence) &&
		       h->status <= SN_LINK_ACKED && !h->total &&
		       !h->src_qpn && !h->dst_qpn && !h->src_generation && !h->dst_generation &&
		       !h->offset && !h->length && !h->address && !h->rkey;
	default:
		return 0;
	}
}
/* Caller supplies payload at frame + SN_HEADER before encoding. */
static inline int sn_encode(sn_u8 *frame, size_t capacity,
			    const struct sn_header *h)
{
	if (!sn_header_valid(h) || capacity < SN_HEADER + h->length)
		return -1;
	memset(frame, 0, SN_HEADER);
	sn_put32(frame, SN_MAGIC);
	frame[4] = SN_VERSION;
	frame[7] = SN_HEADER;
	frame[8] = h->opcode;
	sn_put32(frame + 12, h->total);
	sn_put32(frame + 16, h->src_qpn);
	sn_put32(frame + 20, h->dst_qpn);
	sn_put64(frame + 24, h->src_generation);
	sn_put64(frame + 32, h->dst_generation);
	sn_put64(frame + 40, h->src_epoch);
	sn_put64(frame + 48, h->dst_epoch);
	sn_put64(frame + 56, h->sequence);
	sn_put64(frame + 64, h->ack_sequence);
	sn_put32(frame + 72, h->offset);
	sn_put32(frame + 76, h->length);
	sn_put64(frame + 80, h->address);
	sn_put32(frame + 88, h->rkey);
	sn_put32(frame + 92, h->status);
	sn_put32(frame + 100, h->imm);
	sn_put32(frame + 96, sn_crc(frame, SN_HEADER + h->length));
	return 0;
}
static inline int sn_decode(struct sn_header *h, const sn_u8 *p, size_t n)
{
	struct sn_header v;
	size_t i;

	if (n < SN_HEADER || n > SN_FRAME || sn_get32(p) != SN_MAGIC ||
	    p[4] != SN_VERSION || p[5] || p[6] || p[7] != SN_HEADER ||
	    p[9] || p[10] || p[11])
		return -1;
	for (i = 104; i < SN_HEADER; i++)
		if (p[i])
			return -1;
	if (sn_get32(p + 76) != n - SN_HEADER || sn_get32(p + 96) != sn_crc(p, n))
		return -1;
	memset(&v, 0, sizeof(v));
	v.opcode = p[8]; v.total = sn_get32(p + 12);
	v.src_qpn = sn_get32(p + 16); v.dst_qpn = sn_get32(p + 20);
	v.src_generation = sn_get64(p + 24); v.dst_generation = sn_get64(p + 32);
	v.src_epoch = sn_get64(p + 40); v.dst_epoch = sn_get64(p + 48);
	v.sequence = sn_get64(p + 56); v.ack_sequence = sn_get64(p + 64);
	v.offset = sn_get32(p + 72); v.length = sn_get32(p + 76);
	v.address = sn_get64(p + 80); v.rkey = sn_get32(p + 88);
	v.status = sn_get32(p + 92); v.imm = sn_get32(p + 100);
	if (!sn_header_valid(&v))
		return -1;
	*h = v;
	return 0;
}
static inline int sn_ready(const struct sn_readiness *r)
{
	return r->local_epoch && r->peer_epoch &&
	       r->local_echo == r->peer_epoch && r->peer_echo == r->local_epoch &&
	       r->rx_primed && r->rings_started && r->paths_active &&
	       r->peer_ready && r->carrier;
}
/* Local state sufficient to carry handshake frames; data still needs sn_ready. */
static inline int sn_local_ready(const struct sn_readiness *r)
{
	return r->local_epoch && r->rings_started && r->paths_active &&
	       r->rx_primed && r->carrier;
}
static inline int sn_admit(const struct sn_binding *b, const struct sn_header *h)
{
	return b->local_epoch && b->peer_epoch && b->local_generation &&
	       b->peer_generation && b->local_qpn && b->peer_qpn &&
	       h->src_epoch == b->peer_epoch && h->dst_epoch == b->local_epoch &&
	       h->src_generation == b->peer_generation &&
	       h->dst_generation == b->local_generation &&
	       h->src_qpn == b->peer_qpn && h->dst_qpn == b->local_qpn;
}
static inline int sn_range(sn_u64 base, sn_u64 size, sn_u64 address, sn_u64 length)
{
	return size <= ~(sn_u64)0 - base && address >= base &&
	       address - base <= size && length <= size - (address - base);
}
#endif
