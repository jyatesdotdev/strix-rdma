// SPDX-License-Identifier: GPL-2.0-only
#include <linux/random.h>
#include <linux/vmalloc.h>
#include <rdma/uverbs_ioctl.h>
#include "strix_nhi.h"

static void sn_event(struct ib_cq *cq, enum ib_event_type type)
{
	struct ib_event event = {.device = cq->device, .event = type};

	event.element.cq = cq;
	if (cq->event_handler) cq->event_handler(&event, cq->cq_context);
}
/* A CQE never points at the real QP: ib_uverbs_poll_cq dereferences
 * wc->qp->qp_num after poll_cq has dropped d->lock, and a concurrent
 * DESTROY_QP may already have freed the QP. These device-owned identities
 * live until ib_dealloc_device, after uverbs has drained. Alternating slots
 * mean only a poll stalled across two destroy/create cycles can report a
 * newer QPN; that race is cosmetic, never a use-after-free. */
static struct ib_qp *sn_wc_qp(struct sn_device *d, u32 qp_num)
{
	return &d->wc_qp[qp_num & 1];
}
int sn_complete(struct sn_qp *q, struct sn_wqe *w, bool receive,
		enum ib_wc_status status, u32 length)
{
	struct sn_cq *cq = sn_cq(receive ? q->ib.recv_cq : q->ib.send_cq);
	struct ib_wc *wc;
	unsigned long flags;
	bool notify;

	lockdep_assert_held(&sn_dev(q->ib.device)->lock);
	if (!receive && status == IB_WC_SUCCESS && !q->all_signaled &&
	    !(w->flags & IB_SEND_SIGNALED))
		return 0;
	spin_lock_irqsave(&cq->lock, flags);
	if (cq->failed) { spin_unlock_irqrestore(&cq->lock, flags); return -ENOSPC; }
	if (cq->count == cq->ib.cqe) {
		WRITE_ONCE(cq->failed, true);
		spin_unlock_irqrestore(&cq->lock, flags);
		sn_event(&cq->ib, IB_EVENT_CQ_ERR);
		return -ENOSPC;
	}
	wc = &cq->entries[(cq->head + cq->count) % cq->ib.cqe];
	memset(wc, 0, sizeof(*wc));
	wc->wr_id = w->id; wc->status = status;
	wc->qp = sn_wc_qp(sn_dev(q->ib.device), q->ib.qp_num);
	WRITE_ONCE(wc->qp->qp_num, q->ib.qp_num);
	if (receive && w->opcode == SN_WRITE_IMM) {
		wc->opcode = IB_WC_RECV_RDMA_WITH_IMM;
		wc->wc_flags = IB_WC_WITH_IMM;
		wc->ex.imm_data = (__force __be32)w->imm;
	} else {
		wc->opcode = receive ? IB_WC_RECV : w->opcode == SN_READ ? IB_WC_RDMA_READ :
			     sn_write_opcode(w->opcode) ? IB_WC_RDMA_WRITE : IB_WC_SEND;
	}
	wc->byte_len = length;
	/* d->lock orders completed placement before CQ publication; cq->lock
	 * orders the entry before the count a lockless poll_cq reads. */
	WRITE_ONCE(cq->count, cq->count + 1);
	notify = cq->notify == IB_CQ_NEXT_COMP ||
		 (cq->notify && status != IB_WC_SUCCESS);
	if (notify)
		cq->notify = 0;
	spin_unlock_irqrestore(&cq->lock, flags);
	if (notify && cq->ib.comp_handler)
		cq->ib.comp_handler(&cq->ib, cq->ib.cq_context);
	return 0;
}
static void sn_flush_qp(struct sn_qp *q, enum ib_wc_status status, bool notify)
{
	struct sn_device *d = sn_dev(q->ib.device);
	struct ib_event event = {.device = &d->ib, .event = IB_EVENT_QP_FATAL};
	bool first = true, changed = q->attr.qp_state != IB_QPS_ERR;

	lockdep_assert_held(&d->lock);
	q->attr.qp_state = IB_QPS_ERR;
	q->bound = false;
	/* Stop the data rings (sn_data_abort joins their callbacks) before any
	 * completion is published. poll_cq takes only the CQ lock, so the caller
	 * may reuse a buffer the instant it sees its flush CQE; a data RX
	 * descriptor still posted into that buffer must not outlive the CQE. */
	sn_engine_reset(q);
	while (q->sq_count) {
		struct sn_wqe *w = &q->sq[q->sq_head];
		sn_complete(q, w, false, first ? status : IB_WC_WR_FLUSH_ERR, 0);
		sn_mr_put(w->mr); w->mr = NULL;
		q->sq_head = (q->sq_head + 1) % SN_QUEUE_DEPTH; q->sq_count--;
		first = false;
	}
	while (q->rq_count) {
		struct sn_wqe *w = &q->rq[q->rq_head];
		sn_complete(q, w, true, IB_WC_WR_FLUSH_ERR, 0);
		sn_mr_put(w->mr); w->mr = NULL;
		q->rq_head = (q->rq_head + 1) % SN_QUEUE_DEPTH; q->rq_count--;
	}
	if (changed && notify && !q->destroying && q->ib.event_handler) {
		event.element.qp = &q->ib;
		q->ib.event_handler(&event, q->ib.qp_context);
	}
}
void sn_qp_error(struct sn_qp *q, enum ib_wc_status status)
{
	/* Freeze the state that caused the first failure before the flush resets it. */
	if (status != IB_WC_WR_FLUSH_ERR && q->attr.qp_state != IB_QPS_ERR)
		sn_stall_snapshot(sn_dev(q->ib.device), q, status);
	sn_flush_qp(q, status, true);
}
static int sn_query_device(struct ib_device *ib, struct ib_device_attr *a,
			   struct ib_udata *udata)
{
	memset(a, 0, sizeof(*a));
	a->max_mr_size = SN_MR_BYTES; a->page_size_cap = PAGE_SIZE;
	a->max_qp = 1; a->max_qp_wr = SN_QUEUE_DEPTH;
	a->max_send_sge = a->max_recv_sge = 1;
	a->max_cq = 2; a->max_cqe = SN_MAX_CQE;
	a->max_mr = SN_MAX_MRS; a->max_pd = 1;
	a->max_qp_rd_atom = a->max_qp_init_rd_atom = a->max_res_rd_atom = 1;
	a->atomic_cap = IB_ATOMIC_NONE;
	a->sys_image_guid = ib->node_guid;
	return 0;
}
/* The port is up while the session is and some link can carry it. */
static bool sn_port_up(struct sn_device *d)
{
	unsigned int i;

	lockdep_assert_held(&d->lock);
	if (d->dead || !sn_ready(&d->ready))
		return false;
	for (i = 0; i < SN_MAX_LINKS; i++) {
		struct sn_link *l = d->links[i];
		struct tb_xdomain *xd;

		if (!l || l->reset_rings || l->lstate == SN_LS_QUARANTINED)
			continue;
		xd = tb_service_parent(l->service);
		if (!smp_load_acquire(&xd->native_dma_stopping) && !READ_ONCE(xd->is_unplugged))
			return true;
	}
	return false;
}
static int sn_query_port(struct ib_device *ib, u32 port, struct ib_port_attr *a)
{
	struct sn_device *d = sn_dev(ib);

	if (port != 1) return -EINVAL;
	memset(a, 0, sizeof(*a));
	mutex_lock(&d->lock);
	a->state = sn_port_up(d) ? IB_PORT_ACTIVE : IB_PORT_DOWN;
	a->phys_state = a->state == IB_PORT_ACTIVE ? IB_PORT_PHYS_STATE_LINK_UP : IB_PORT_PHYS_STATE_DISABLED;
	a->max_mtu = a->active_mtu = IB_MTU_4096;
	a->gid_tbl_len = a->pkey_tbl_len = 1;
	a->max_msg_sz = SN_MAX_MESSAGE;
	/* No protocol capability bits, negotiated speed, width or IB link claims. */
	mutex_unlock(&d->lock);
	return 0;
}
static int sn_immutable(struct ib_device *ib, u32 port, struct ib_port_immutable *a)
{
	if (port != 1) return -EINVAL;
	a->pkey_tbl_len = a->gid_tbl_len = 1;
	a->core_cap_flags = 0; a->max_mad_size = 0;
	return 0;
}
static enum rdma_link_layer sn_link_layer(struct ib_device *ib, u32 port)
{
	return port == 1 ? IB_LINK_LAYER_ETHERNET : IB_LINK_LAYER_UNSPECIFIED;
}
static int sn_query_gid(struct ib_device *ib, u32 port, int index, union ib_gid *gid)
{
	if (port != 1 || index) return -EINVAL;
	*gid = sn_dev(ib)->gid;
	return 0;
}
static int sn_query_pkey(struct ib_device *ib, u32 port, u16 index, u16 *pkey)
{
	if (port != 1 || index) return -EINVAL;
	*pkey = 0xffff;
	return 0;
}
static int sn_alloc_context(struct ib_ucontext *ctx, struct ib_udata *udata)
{
	struct sn_device *d = sn_dev(ctx->device);
	int ret = 0;

	if (udata->inlen || udata->outlen) return -EOPNOTSUPP;
	mutex_lock(&d->lock);
	if (d->dead) ret = -ENODEV;
	else if (d->have_context) ret = -EBUSY;
	else d->have_context = true;
	mutex_unlock(&d->lock);
	return ret;
}
static void sn_dealloc_context(struct ib_ucontext *ctx)
{
	struct sn_device *d = sn_dev(ctx->device);
	mutex_lock(&d->lock); d->have_context = false; mutex_unlock(&d->lock);
}
static void sn_disassociate_context(struct ib_ucontext *ctx)
{
	struct sn_device *d = sn_dev(ctx->device);

	/* There are no user mappings. The uverbs core destroys the objects after
	 * excluding commands; join the copying worker and flush before unpinning. */
	mutex_lock(&d->lock);
	if (d->qp) sn_qp_error(d->qp, IB_WC_GENERAL_ERR);
	mutex_unlock(&d->lock);
}
static int sn_alloc_pd(struct ib_pd *pd, struct ib_udata *udata)
{
	struct sn_device *d = sn_dev(pd->device);
	int ret = 0;

	if (!udata || udata->inlen || udata->outlen) return -EOPNOTSUPP;
	mutex_lock(&d->lock);
	if (d->dead) ret = -ENODEV;
	else if (d->have_pd) ret = -ENOMEM;
	else d->have_pd = true;
	mutex_unlock(&d->lock);
	return ret;
}
static int sn_dealloc_pd(struct ib_pd *pd, struct ib_udata *udata)
{
	struct sn_device *d = sn_dev(pd->device);
	mutex_lock(&d->lock); d->have_pd = false; mutex_unlock(&d->lock);
	return 0;
}
static int sn_create_cq(struct ib_cq *ib, const struct ib_cq_init_attr *a,
			struct uverbs_attr_bundle *attrs)
{
	struct ib_udata *udata = &attrs->driver_udata;
	struct sn_device *d = sn_dev(ib->device);
	int ret = 0;

	if (!udata || a->flags || udata->inlen || udata->outlen) return -EOPNOTSUPP;
	if (a->cqe < 1 || a->cqe > SN_MAX_CQE || a->comp_vector) return -EINVAL;
	spin_lock_init(&sn_cq(ib)->lock);
	mutex_lock(&d->lock);
	if (d->dead) ret = -ENODEV;
	else if (d->cq_count == 2) ret = -ENOMEM;
	else { d->cq_count++; ib->cqe = a->cqe; }
	mutex_unlock(&d->lock);
	return ret;
}
static int sn_destroy_cq(struct ib_cq *ib, struct ib_udata *udata)
{
	struct sn_device *d = sn_dev(ib->device);
	mutex_lock(&d->lock); d->cq_count--; mutex_unlock(&d->lock);
	return 0;
}
static int sn_poll_cq(struct ib_cq *ib, int n, struct ib_wc *wc)
{
	struct sn_cq *cq = sn_cq(ib);
	int i = 0;

	unsigned long flags;

	if (n < 0) return -EINVAL;
	/* Busy-polling applications mostly find the CQ empty: answer that
	 * without any lock. A completion published just after this read is
	 * returned by the next poll. */
	if (!READ_ONCE(cq->count) && !READ_ONCE(cq->failed)) return 0;
	spin_lock_irqsave(&cq->lock, flags);
	while (i < n && cq->count) {
		wc[i++] = cq->entries[cq->head];
		cq->head = (cq->head + 1) % ib->cqe;
		WRITE_ONCE(cq->count, cq->count - 1);
	}
	if (!i && cq->failed) i = -EIO;
	spin_unlock_irqrestore(&cq->lock, flags);
	return i;
}
static int sn_notify_cq(struct ib_cq *ib, enum ib_cq_notify_flags flags)
{
	struct sn_cq *cq = sn_cq(ib);
	int notify = flags & IB_CQ_SOLICITED_MASK, ret;
	unsigned long irq;

	if ((flags & ~(IB_CQ_SOLICITED_MASK | IB_CQ_REPORT_MISSED_EVENTS)) ||
	    (notify != IB_CQ_NEXT_COMP && notify != IB_CQ_SOLICITED)) return -EINVAL;
	spin_lock_irqsave(&cq->lock, irq);
	if (cq->failed) ret = -EIO;
	else {
		/* Re-arming with SOLICITED cannot weaken an outstanding NEXT arm. */
		if (cq->notify != IB_CQ_NEXT_COMP) cq->notify = notify;
		ret = !!((flags & IB_CQ_REPORT_MISSED_EVENTS) && cq->count);
	}
	spin_unlock_irqrestore(&cq->lock, irq);
	return ret;
}
static int sn_create_qp(struct ib_qp *ib, struct ib_qp_init_attr *a, struct ib_udata *udata)
{
	struct sn_device *d = sn_dev(ib->device);
	struct sn_qp *q = sn_qp(ib);
	int ret = 0;

	if (!udata || udata->inlen || udata->outlen || a->qp_type != IB_QPT_RC ||
	    a->srq || a->create_flags || a->cap.max_inline_data) return -EOPNOTSUPP;
	if (!a->cap.max_send_wr || a->cap.max_send_wr > SN_QUEUE_DEPTH ||
	    !a->cap.max_recv_wr || a->cap.max_recv_wr > SN_QUEUE_DEPTH ||
	    a->cap.max_send_sge != 1 || a->cap.max_recv_sge != 1 ||
	    !a->send_cq || !a->recv_cq) return -EINVAL;
	q->outgoing = kvzalloc(SN_MESSAGE, GFP_KERNEL);
	q->incoming = kvzalloc(SN_MESSAGE, GFP_KERNEL);
	q->read_snapshot = kvzalloc(SN_MESSAGE, GFP_KERNEL);
	q->read_incoming = kvzalloc(SN_MESSAGE, GFP_KERNEL);
	if (!q->outgoing || !q->incoming || !q->read_snapshot || !q->read_incoming) {
		ret = -ENOMEM; goto free;
	}
	mutex_lock(&d->lock);
	if (d->dead) ret = -ENODEV;
	else if (d->qp) ret = -ENOMEM;
	else if (d->qpn_serial == SN_PSN_MAX) ret = -EOVERFLOW;
	if (!ret) {
		ib->qp_num = ++d->qpn_serial;
		q->binding.local_qpn = ib->qp_num;
		do { q->binding.local_generation = get_random_u64(); } while (!q->binding.local_generation);
		q->attr.qp_state = IB_QPS_RESET;
		q->init = *a;
		q->all_signaled = a->sq_sig_type == IB_SIGNAL_ALL_WR;
		d->qp = q;
	}
	mutex_unlock(&d->lock);
	if (!ret) { sn_schedule(d); return 0; }
free:
	kvfree(q->outgoing); kvfree(q->incoming);
	kvfree(q->read_snapshot); kvfree(q->read_incoming);
	return ret;
}
static void sn_cq_remove_qp(struct sn_cq *cq, struct ib_qp *qp)
{
	struct ib_qp *identity = sn_wc_qp(sn_dev(cq->ib.device), qp->qp_num);
	unsigned int i, count, kept = 0;
	unsigned long flags;

	spin_lock_irqsave(&cq->lock, flags);
	count = cq->count;
	/* Only one QP exists at a time, so the identity selects its CQEs. */
	for (i = 0; i < count; i++) {
		struct ib_wc wc = cq->entries[(cq->head + i) % cq->ib.cqe];
		if (wc.qp != identity) cq->entries[(cq->head + kept++) % cq->ib.cqe] = wc;
	}
	WRITE_ONCE(cq->count, kept);
	spin_unlock_irqrestore(&cq->lock, flags);
}
static int sn_destroy_qp(struct ib_qp *ib, struct ib_udata *udata)
{
	struct sn_device *d = sn_dev(ib->device);
	struct sn_qp *q = sn_qp(ib);

	mutex_lock(&d->lock);
	q->destroying = true;
	d->qp = NULL;
	sn_qp_error(q, IB_WC_WR_FLUSH_ERR);
	sn_control_clear(d);
	sn_cq_remove_qp(sn_cq(ib->send_cq), ib);
	if (ib->recv_cq != ib->send_cq) sn_cq_remove_qp(sn_cq(ib->recv_cq), ib);
	/* Worker copies also hold d->lock. DMA slots contain copies only, never
	 * QP or MR pointers. The service rings remain primed across QP lifetime. */
	mutex_unlock(&d->lock);
	kvfree(q->outgoing); kvfree(q->incoming);
	kvfree(q->read_snapshot); kvfree(q->read_incoming);
	sn_schedule(d);
	return 0;
}
static int sn_modify_qp(struct ib_qp *ib, struct ib_qp_attr *a, int mask, struct ib_udata *udata)
{
	struct sn_device *d = sn_dev(ib->device);
	struct sn_qp *q = sn_qp(ib);
	const struct ib_global_route *grh = rdma_ah_read_grh(&a->ah_attr);
	int required = IB_QP_STATE, ret = -EINVAL;

	mutex_lock(&d->lock);
	if (d->dead) { ret = -ENODEV; goto out; }
	if (!(mask & IB_QP_STATE) || !ib_modify_qp_is_ok(q->attr.qp_state, a->qp_state, IB_QPT_RC, mask)) goto out;
	if (a->qp_state == IB_QPS_ERR || a->qp_state == IB_QPS_RESET) {
		if (mask != required) goto out;
		sn_flush_qp(q, IB_WC_WR_FLUSH_ERR, false);
		if (a->qp_state == IB_QPS_RESET) {
			memset(&q->attr, 0, sizeof(q->attr));
			q->attr.qp_state = IB_QPS_RESET;
			do { q->binding.local_generation = get_random_u64(); } while (!q->binding.local_generation);
			q->binding.peer_generation = 0;
			sn_control_clear(d);
		}
		ret = 0; goto out;
	}
	if (q->attr.qp_state == IB_QPS_RESET && a->qp_state == IB_QPS_INIT) {
		required |= IB_QP_PKEY_INDEX | IB_QP_PORT | IB_QP_ACCESS_FLAGS;
		if (mask != required || a->port_num != 1 || a->pkey_index ||
		    (a->qp_access_flags & ~SN_ACCESS_FLAGS)) goto out;
		q->attr.port_num = 1; q->attr.qp_access_flags = a->qp_access_flags;
	} else if (q->attr.qp_state == IB_QPS_INIT && a->qp_state == IB_QPS_RTR) {
		required |= IB_QP_AV | IB_QP_PATH_MTU | IB_QP_DEST_QPN | IB_QP_RQ_PSN |
			    IB_QP_MAX_DEST_RD_ATOMIC | IB_QP_MIN_RNR_TIMER;
		if (mask != required || a->path_mtu != IB_MTU_4096 || !a->dest_qp_num ||
		    a->dest_qp_num > SN_PSN_MAX || a->rq_psn > SN_PSN_MAX ||
		    a->max_dest_rd_atomic > 1 || a->min_rnr_timer != 12 ||
		    rdma_ah_get_port_num(&a->ah_attr) != 1 ||
		    rdma_ah_get_ah_flags(&a->ah_attr) != IB_AH_GRH ||
		    /* Any hop limit: the link is one point-to-point hop, so the value
		     * means nothing here. gufo sends 64, perftest 255. */
		    grh->sgid_index || grh->flow_label || grh->traffic_class ||
		    rdma_ah_get_sl(&a->ah_attr) || rdma_ah_get_static_rate(&a->ah_attr) ||
		    memcmp(&grh->dgid, &d->peer_gid, sizeof(d->peer_gid))) goto out;
		q->attr.path_mtu = a->path_mtu; q->attr.dest_qp_num = a->dest_qp_num;
		q->attr.rq_psn = a->rq_psn; q->attr.max_dest_rd_atomic = a->max_dest_rd_atomic;
		q->attr.min_rnr_timer = a->min_rnr_timer;
		q->attr.ah_attr = a->ah_attr;
		/* Core releases this borrowed cache reference after modify_qp. */
		q->attr.ah_attr.grh.sgid_attr = NULL;
		q->binding.peer_qpn = a->dest_qp_num;
		q->receive.expected = a->rq_psn;
	} else if (q->attr.qp_state == IB_QPS_RTR && a->qp_state == IB_QPS_RTS) {
		required |= IB_QP_SQ_PSN | IB_QP_TIMEOUT | IB_QP_RETRY_CNT |
			    IB_QP_RNR_RETRY | IB_QP_MAX_QP_RD_ATOMIC;
		/* rnr_retry 7 is unlimited (sn_rnr_retry_take); the 30 s progress
		 * watchdog still bounds a peer that never posts a receive. */
		if (mask != required || a->sq_psn > SN_PSN_MAX || a->timeout != 14 ||
		    a->retry_cnt > 7 || a->rnr_retry > 7 || a->max_rd_atomic > 1) goto out;
		q->attr.sq_psn = a->sq_psn; q->attr.timeout = a->timeout;
		q->attr.retry_cnt = a->retry_cnt; q->attr.rnr_retry = a->rnr_retry;
		q->attr.max_rd_atomic = a->max_rd_atomic;
		q->next_sequence = a->sq_psn;
	} else { ret = -EOPNOTSUPP; goto out; }
	q->attr.qp_state = a->qp_state;
	ret = 0;
out:
	mutex_unlock(&d->lock);
	if (!ret) sn_schedule(d);
	return ret;
}
static int sn_query_qp(struct ib_qp *ib, struct ib_qp_attr *a, int mask, struct ib_qp_init_attr *init)
{
	struct sn_device *d = sn_dev(ib->device);
	mutex_lock(&d->lock);
	*a = sn_qp(ib)->attr; *init = sn_qp(ib)->init;
	a->cur_qp_state = a->qp_state;
	mutex_unlock(&d->lock);
	return 0;
}
static int sn_post_send(struct ib_qp *ib, const struct ib_send_wr *wr, const struct ib_send_wr **bad)
{
	struct sn_device *d = sn_dev(ib->device);
	struct sn_qp *q = sn_qp(ib);
	int ret = 0;

	mutex_lock(&d->lock);
	for (; wr; wr = wr->next) {
		struct sn_wqe w = {0};
		const struct ib_sge *s = wr->sg_list;
		if (d->dead || q->destroying || q->attr.qp_state != IB_QPS_RTS) { ret = -EINVAL; break; }
		if (wr->opcode != IB_WR_SEND && wr->opcode != IB_WR_RDMA_WRITE &&
		    wr->opcode != IB_WR_RDMA_WRITE_WITH_IMM && wr->opcode != IB_WR_RDMA_READ) { ret = -EOPNOTSUPP; break; }
		if (wr->send_flags & ~(IB_SEND_SIGNALED | IB_SEND_FENCE)) { ret = -EOPNOTSUPP; break; }
		if (wr->opcode == IB_WR_RDMA_READ && !q->attr.max_rd_atomic) { ret = -EINVAL; break; }
		/* A READ can fall back to the staged path, so it stops at SN_MESSAGE.
		 * Anything larger than SN_MESSAGE can only go zero-copy, which needs a
		 * frame-aligned source and, for a WRITE, destination. */
		if (wr->num_sge != 1 || !s ||
		    s->length > (wr->opcode == IB_WR_RDMA_READ ? SN_MESSAGE : SN_MAX_MESSAGE) ||
		    (s->length > SN_MESSAGE && ((s->addr & (SN_FRAME - 1)) ||
		     (wr->opcode != IB_WR_SEND && (rdma_wr(wr)->remote_addr & (SN_FRAME - 1)))))) {
			ret = -EINVAL; break;
		}
		if (q->sq_count == q->init.cap.max_send_wr) { ret = -ENOMEM; break; }
		w.mr = sn_mr_get(q, s->lkey, s->addr, s->length, wr->opcode == IB_WR_RDMA_READ ? IB_ACCESS_LOCAL_WRITE : 0);
		if (!w.mr) { ret = -EACCES; break; }
		w.id = wr->wr_id; w.address = s->addr; w.length = s->length;
		w.flags = wr->send_flags;
		w.opcode = wr->opcode == IB_WR_SEND ? SN_SEND : wr->opcode == IB_WR_RDMA_READ ? SN_READ :
			   wr->opcode == IB_WR_RDMA_WRITE_WITH_IMM ? SN_WRITE_IMM : SN_WRITE;
		if (w.opcode == SN_WRITE_IMM) w.imm = (__force u32)wr->ex.imm_data;
		if (w.opcode != SN_SEND) {
			w.remote_address = rdma_wr(wr)->remote_addr; w.rkey = rdma_wr(wr)->rkey;
			if (!w.rkey || w.remote_address > U64_MAX - w.length) {
				sn_mr_put(w.mr); ret = -EINVAL; break;
			}
		}
		q->sq[(q->sq_head + q->sq_count) % SN_QUEUE_DEPTH] = w;
		if (!q->sq_count) q->progress_deadline = ktime_get_ns() + 30000000000ULL;
		q->sq_count++;
	}
	if (ret) *bad = wr;
	mutex_unlock(&d->lock);
	sn_schedule(d);
	return ret;
}
static int sn_post_recv(struct ib_qp *ib, const struct ib_recv_wr *wr, const struct ib_recv_wr **bad)
{
	struct sn_device *d = sn_dev(ib->device);
	struct sn_qp *q = sn_qp(ib);
	int ret = 0;

	mutex_lock(&d->lock);
	for (; wr; wr = wr->next) {
		struct sn_wqe w = {0};
		const struct ib_sge *s = wr->sg_list;
		if (d->dead || q->destroying || q->attr.qp_state == IB_QPS_RESET || q->attr.qp_state == IB_QPS_ERR) { ret = -EINVAL; break; }
		/* No scatter entry is a zero-length receive: what an RDMA WRITE with
		 * immediate consumes. A receive above SN_MESSAGE must be frame
		 * aligned, because only the zero-copy path can fill it and the
		 * staged resend of a refused SEND could not. */
		if (wr->num_sge > 1 || (wr->num_sge && (!s || s->length > SN_MAX_MESSAGE ||
		    (s->length > SN_MESSAGE && (s->addr & (SN_FRAME - 1)))))) { ret = -EINVAL; break; }
		if (q->rq_count == q->init.cap.max_recv_wr) { ret = -ENOMEM; break; }
		w.id = wr->wr_id;
		if (wr->num_sge) {
			w.mr = sn_mr_get(q, s->lkey, s->addr, s->length, IB_ACCESS_LOCAL_WRITE);
			if (!w.mr) { ret = -EACCES; break; }
			w.address = s->addr; w.length = s->length;
		}
		q->rq[(q->rq_head + q->rq_count) % SN_QUEUE_DEPTH] = w;
		q->rq_count++;
	}
	if (ret) *bad = wr;
	mutex_unlock(&d->lock);
	sn_schedule(d);
	return ret;
}
static ssize_t native_stats_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sn_device *d = sn_dev(container_of(dev, struct ib_device, dev));
	struct sn_link *l = NULL;
	unsigned int i;
	ssize_t n;

	mutex_lock(&d->lock);
	for (i = 0; i < SN_MAX_LINKS && !l; i++)
		l = d->links[i];
	n = sysfs_emit(buf, "tx_frames %llu\nrx_frames %llu\nbad_frames %llu\nplaced_send_bytes %llu\nplaced_write_bytes %llu\nplaced_read_bytes %llu\nzc_bursts %llu\nzc_retries %llu\nzc_aborts %llu\npoll_passes %llu\npoll_sleeps %llu\npoll_wake_kick %llu\npoll_wake_tick %llu\nsched_calls %llu\nrnr_sent %llu\nzc_read_retx %llu\nzc_read_dup_inflight %llu\nzc_read_rearm %llu\nzc_seq_ahead %llu\nzc_seq_stale %llu\nzc_read_dup_posting %llu\nzc_read_dup_undrained %llu\nzc_read_fallback %llu\nzc_read_fallback_served %llu\nzc_fb_wait_midpost %llu\nzc_fb_wait_drain %llu\nzc_fb_reserve %llu\nzc_read_req_drop %llu\nzc_resp_retry_exc %llu\nzc_resp_start_exc %llu\nzc_read_ops %llu\nzc_read_fault_injected %llu\nzc_send_ops %llu\nzc_send_fault_injected %llu\nzc_desc_dup %llu\nzc_ack_probe %llu\nmax_pass_gap_us %llu\nack_dropped %llu\nzc_send_refused %llu\nzc_send_fallback %llu\nversion_mismatch %llu\nzc_read_probe %llu\nzc_burst_stalls %llu\nstripe_ops %llu\nstripe_tx_bytes %llu\nstripe_rx_bytes %llu\n",
		d->tx_frames, d->rx_frames, d->bad_frames, d->send_bytes,
		d->write_bytes, d->read_bytes, d->zc_bursts, d->zc_retries, d->zc_aborts,
		d->poll_passes, d->poll_sleeps, d->poll_wake_kick, d->poll_wake_tick,
		d->sched_calls, d->rnr_sent, d->zc_read_retx, d->zc_read_dup_inflight,
		d->zc_read_rearm, d->zc_seq_ahead, d->zc_seq_stale,
		d->zc_read_dup_posting, d->zc_read_dup_undrained,
		d->zc_read_fallback, d->zc_read_fallback_served,
		d->zc_fb_wait_midpost, d->zc_fb_wait_drain, d->zc_fb_reserve,
		d->zc_read_req_drop, d->zc_resp_retry_exc, d->zc_resp_start_exc,
		d->zc_read_ops, d->zc_read_fault_injected,
		d->zc_send_ops, d->zc_send_fault_injected, d->zc_desc_dup,
		d->zc_ack_probe, div_u64(d->max_pass_gap_ns, NSEC_PER_USEC),
		d->ack_dropped, d->zc_send_refused, d->zc_send_fallback,
		d->version_mismatch, d->zc_read_probe, d->zc_burst_stalls,
		d->stripe_ops, d->stripe_tx_bytes, d->stripe_rx_bytes);
	n += sysfs_emit_at(buf, n,
		"zdata %d\ndata_tx_head %u\ndata_tx_tail %u\ndata_rx_head %u\n"
		"data_rx_tail %u\nzdata_posted %u\n",
		d->zdata, l ? l->data_tx_head : 0, l ? l->data_tx_tail : 0,
		l ? l->data_rx_head : 0, l ? l->data_rx_tail : 0, l ? l->zdata_posted : 0);
	/* v4 links: lifetime counters, then one line per link slot. */
	n += sysfs_emit_at(buf, n,
		"grouped %d\nlink_quarantines %llu\nlink_silences %llu\nlink_tx_stalls %llu\n"
		"link_faults %llu\nattempts_superseded %llu\nattempts_restarted %llu\n"
		"link_attaches %llu\nlink_detaches %llu\n",
		d->grouped, d->link_quarantines, d->link_silences, d->link_tx_stalls,
		d->link_faults, d->attempts_superseded, d->attempts_restarted,
		d->link_attaches, d->link_detaches);
	for (i = 0; i < SN_MAX_LINKS; i++) {
		struct sn_link *x = d->links[i];

		if (!x) {
			n += sysfs_emit_at(buf, n, "link%u none\n", i);
			continue;
		}
		n += sysfs_emit_at(buf, n, "link%u %s %s zdata=%d faulted=%d nhi=%s\n", i,
			dev_name(&x->service->dev),
			x->lstate == SN_LS_QUARANTINED ? "quarantined" :
			!sn_link_local_ready(x) ? "starting" :
			!x->peer_nonce ? "associating" : x->peer_echoed ? "up" : "accepting",
			x->zdata, x->faulted, dev_name(sn_link_nhi(x)));
	}
	if (d->qp) {
		struct sn_qp *q = d->qp;

		n += sysfs_emit_at(buf, n,
			"qp_sq %u\nqp_rq %u\nqp_zc_state %u\nqp_zc_offset %u\n"
			"qp_zc_expect %d\nqp_zc_received %u\nqp_zc_total %u\n"
			"qp_zc_read_staged %d\nqp_zc_read_armed %d\nqp_next_seq %llu\n",
			q->sq_count, q->rq_count, q->zc_state, q->zc_offset,
			q->zc_expect, q->zc_received, q->zc_total,
			q->zc_read_staged, q->zc_read_armed, q->next_sequence);
	}
	mutex_unlock(&d->lock);
	return n;
}
static DEVICE_ATTR_RO(native_stats);
static ssize_t sn_snap_emit(char *buf, ssize_t n, const char *p,
			    const struct sn_stall_snap *s, u64 now)
{
	const struct tb_ring_stats *r[2] = { &s->tx, &s->rx };
	int i;

	n += sysfs_emit_at(buf, n,
		"%s_count %llu\n%s_age_ms %llu\n%s_status %d\n"
		"%s_since_land_us %llu\n%s_max_pass_gap_us %llu\n"
		"%s_data_tx_head %u\n%s_data_tx_tail %u\n%s_data_rx_head %u\n"
		"%s_data_rx_tail %u\n%s_zdata_posted %u\n%s_qp %d\n"
		"%s_zc_received %u\n%s_zc_total %u\n%s_zc_expect %d\n%s_zc_state %u\n"
		"%s_zc_read_staged %d\n%s_zc_read_armed %d\n%s_response %d/%d/%d/%u\n",
		p, s->count, p, s->count ? div_u64(now - s->at_ns, NSEC_PER_MSEC) : 0,
		p, s->status, p, div_u64(s->since_land_ns, NSEC_PER_USEC),
		p, div_u64(s->max_pass_gap_ns, NSEC_PER_USEC), p, s->data_tx_head, p, s->data_tx_tail,
		p, s->data_rx_head, p, s->data_rx_tail, p, s->zdata_posted, p, s->qp,
		p, s->zc_received, p, s->zc_total, p, s->zc_expect, p, s->zc_state,
		p, s->zc_read_staged, p, s->zc_read_armed, p, s->response_active,
		s->response_sent, s->response_fallback, s->response_offset);
	for (i = 0; i < 2; i++)
		n += sysfs_emit_at(buf, n,
			"%s_hw_%s ret=%d head=%u tail=%u hw_posted=%u hw_completed=%u queued=%u in_flight=%u posted=%llu completed=%llu running=%d irq_en=%d hw_valid=%d tail_flags=%#x irqs=%llu work=%llu\n",
			p, i ? "rx" : "tx", i ? s->rx_ret : s->tx_ret, r[i]->head, r[i]->tail,
			r[i]->hw_posted, r[i]->hw_completed, r[i]->queued, r[i]->in_flight,
			r[i]->descriptors_posted, r[i]->descriptors_completed, r[i]->running,
			r[i]->interrupt_enabled, r[i]->hw_valid, r[i]->tail_flags,
			r[i]->interrupts, r[i]->work_runs);
	return n;
}
/* Frozen stall snapshots (see struct sn_stall_snap): "drain" is the
 * responder's latest wait for its data TX ring under a READ fallback, "err" the
 * latest QP error other than a flush, "tmo" the latest zero-copy ACK or
 * retransmit timeout, "burst" the latest burst that stopped moving for
 * SN_BURST_STALL_NS. response is active/sent/fallback/offset. */
static ssize_t stall_snap_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sn_device *d = sn_dev(container_of(dev, struct ib_device, dev));
	u64 now = ktime_get_ns();
	ssize_t n;

	mutex_lock(&d->lock);
	n = sn_snap_emit(buf, 0, "drain", &d->snap_drain, now);
	n = sn_snap_emit(buf, n, "err", &d->snap_err, now);
	n = sn_snap_emit(buf, n, "tmo", &d->snap_tmo, now);
	n = sn_snap_emit(buf, n, "burst", &d->snap_burst, now);
	mutex_unlock(&d->lock);
	return n;
}
static DEVICE_ATTR_RO(stall_snap);
static struct attribute *sn_attributes[] = { &dev_attr_native_stats.attr, &dev_attr_stall_snap.attr, NULL };
static const struct attribute_group sn_device_group = { .attrs = sn_attributes };
const struct ib_device_ops sn_verbs_ops = {
	.owner = THIS_MODULE, .driver_id = RDMA_DRIVER_UNKNOWN,
	.uverbs_abi_ver = SN_ABI, .device_group = &sn_device_group,
	.query_device = sn_query_device, .query_port = sn_query_port,
	.get_port_immutable = sn_immutable, .get_link_layer = sn_link_layer,
	.query_gid = sn_query_gid, .query_pkey = sn_query_pkey,
	.alloc_ucontext = sn_alloc_context, .dealloc_ucontext = sn_dealloc_context,
	.disassociate_ucontext = sn_disassociate_context,
	.alloc_pd = sn_alloc_pd, .dealloc_pd = sn_dealloc_pd,
	.create_user_cq = sn_create_cq, .destroy_cq = sn_destroy_cq,
	.poll_cq = sn_poll_cq, .req_notify_cq = sn_notify_cq,
	.create_qp = sn_create_qp, .destroy_qp = sn_destroy_qp,
	.modify_qp = sn_modify_qp, .query_qp = sn_query_qp,
	.post_send = sn_post_send, .post_recv = sn_post_recv,
	.reg_user_mr = sn_reg_user_mr, .reg_user_mr_dmabuf = sn_reg_user_mr_dmabuf,
	.dereg_mr = sn_dereg_mr,
	.size_ib_cq = sizeof(struct sn_cq), .size_ib_pd = sizeof(struct ib_pd),
	.size_ib_qp = sizeof(struct sn_qp), .size_ib_ucontext = sizeof(struct ib_ucontext),
};
