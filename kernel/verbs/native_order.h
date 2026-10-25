/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef STRIX_NHI_NATIVE_ORDER_H
#define STRIX_NHI_NATIVE_ORDER_H
#include "native_wire.h"

/* One ordered operation per direction. Storage/copies and MR ownership are
 * deliberately supplied by the caller; progress is committed after copying. */
struct sn_assembly {
	struct sn_header operation, replay;
	sn_u64 expected;
	sn_u32 received, replay_status;
	unsigned int active, have_replay;
};
enum sn_fragment_result {
	SN_FRAGMENT_DROP, SN_FRAGMENT_START, SN_FRAGMENT_APPEND,
	SN_FRAGMENT_DUPLICATE, SN_FRAGMENT_REPLAY, SN_FRAGMENT_INVALID
};
static inline int sn_same_operation(const struct sn_header *a,
				     const struct sn_header *b)
{
	/* SN_ZC_READ and SN_READ are one operation class: a timed-out zero-copy READ
	 * is retransmitted as a staged SN_READ under the same sequence, and the two
	 * must replay as the same operation. SN_ZC_SEND and SN_SEND likewise: a
	 * zero-copy SEND the receiver refused (SN_STAGED) is resent staged, and a
	 * late duplicate of its descriptor must replay. Every other opcode compares
	 * exactly. */
	int read_class = (a->opcode == SN_READ || a->opcode == SN_ZC_READ) &&
			 (b->opcode == SN_READ || b->opcode == SN_ZC_READ);
	int send_class = (a->opcode == SN_SEND || a->opcode == SN_ZC_SEND) &&
			 (b->opcode == SN_SEND || b->opcode == SN_ZC_SEND);

	return (a->opcode == b->opcode || read_class || send_class) && a->sequence == b->sequence &&
	       a->total == b->total && a->address == b->address && a->rkey == b->rkey &&
	       a->imm == b->imm;
}
/* Binding and wire validation MUST precede this operation-level check. */
static inline enum sn_fragment_result
sn_fragment(const struct sn_assembly *a, const struct sn_header *h)
{
	if (a->have_replay && h->sequence == a->replay.sequence)
		return sn_same_operation(&a->replay, h) ?
			SN_FRAGMENT_REPLAY : SN_FRAGMENT_INVALID;
	if (h->sequence != a->expected || a->expected == ~(sn_u64)0)
		return SN_FRAGMENT_DROP;
	if (!a->active)
		return h->offset ? SN_FRAGMENT_DROP : SN_FRAGMENT_START;
	if (!sn_same_operation(&a->operation, h))
		return SN_FRAGMENT_INVALID;
	if (h->offset < a->received)
		return h->length <= a->received - h->offset ?
			SN_FRAGMENT_DUPLICATE : SN_FRAGMENT_INVALID;
	return h->offset == a->received ? SN_FRAGMENT_APPEND : SN_FRAGMENT_DROP;
}
static inline void sn_fragment_commit(struct sn_assembly *a,
				       const struct sn_header *h)
{
	if (!a->active) {
		a->operation = *h;
		a->received = 0;
		a->active = 1;
	}
	a->received += h->length;
}
static inline void sn_operation_commit(struct sn_assembly *a, sn_u32 status)
{
	a->replay = a->operation;
	a->replay_status = status;
	a->have_replay = 1;
	a->active = 0;
	a->received = 0;
	a->expected++;
}
/* Verbs timeout unit is 4.096 us * 2^timeout; 0 is unbounded and rejected.
 * Return nanoseconds so timer rounding cannot shorten the accepted interval. */
static inline sn_u64 sn_ack_timeout_ns(unsigned int timeout)
{
	return timeout && timeout <= 31 ? (sn_u64)4096 << timeout : 0;
}
static inline sn_u64 sn_rnr_timeout_ns(unsigned int timer)
{
	static const sn_u32 usec[32] = {
		655360, 10, 20, 30, 40, 60, 80, 120,
		160, 240, 320, 480, 640, 960, 1280, 1920,
		2560, 3840, 5120, 7680, 10240, 15360, 20480, 30720,
		40960, 61440, 81920, 122880, 163840, 245760, 327680, 491520
	};
	return timer < 32 ? (sn_u64)usec[timer] * 1000 : 0;
}
/* Limit counts retransmissions after the initial attempt; verbs allows 0..7. */
static inline int sn_retry_take(unsigned int *used, unsigned int limit)
{
	if (limit > 7 || *used >= limit)
		return 0;
	++*used;
	return 1;
}
/* An rnr_retry of 7 means retry without limit (IB spec); retry_cnt 7 is seven. */
static inline int sn_rnr_retry_take(unsigned int *used, unsigned int limit)
{
	return limit == 7 || sn_retry_take(used, limit);
}
/* v4 links (docs/RAIL_GROUP.md): a device has up to SN_MAX_LINKS; each keeps
 * its own control queue. Link states and the LINK_HELLO period. */
#define SN_MAX_LINKS		2U
#define SN_CONTROL_SLOTS	16U
#define SN_LS_STARTING		0U
#define SN_LS_QUARANTINED	1U
#define SN_LINK_HELLO_NS	100000000ULL
/* An up link silent this long (local running time) is quarantined, unless it
 * is the last; a gap between engine passes this long restarts the clock. */
#define SN_LINK_SILENCE_NS	1000000000ULL
#define SN_PASS_GAP_NS		50000000ULL
/* Control TX frames queued this long with none completing are counted
 * (link_tx_stalls); this NHI withholds lone frames, so it is not a fault. */
#define SN_LINK_TX_STALL_NS	100000000ULL
/* Quarantined pairings still being announced (SN_LINK_DOWN), per device. */
#define SN_DOWN_SLOTS		4U
#endif
