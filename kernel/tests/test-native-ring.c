// SPDX-License-Identifier: GPL-2.0-only
/* Exact ring.c submission bodies, with a modeled core batch lock/doorbell.
 * This checks ownership accounting and API use, not hardware DMA/lifetime. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <limits.h>

typedef uint32_t u32;
typedef uint64_t u64;
typedef uint64_t dma_addr_t;
#define SN_RING_SIZE 64
#define SN_FRAME 4096U
#define DMA_TO_DEVICE 1
#define min(a, b) ((a) < (b) ? (a) : (b))
#define min3(a, b, c) min(min(a, b), c)
#define lockdep_assert_held(p) assert(*(p))
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define PTR_ERR(p) ((int)(intptr_t)(p))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)

struct ring_frame { dma_addr_t buffer_phy; u32 size, flags, sof, eof; };
struct sn_slot { struct ring_frame frame; bool done, canceled; };
struct tb_ring {
    bool running, tx, locked;
    unsigned int begins, commits, batch_count, fail_begin;
    struct ring_frame *owned[SN_RING_SIZE];
    unsigned int head, tail;
    struct { dma_addr_t dma; u32 size; } record[256];
    unsigned int recorded;
};
struct test_sgt { void *sgl; int orig_nents; };
struct test_umem {
    struct { struct test_sgt sgt; } sgt_append;
};
/* One NHI mapping; dev is the MR itself so the sync fake can count. */
struct sn_mr_map { void *dev; struct test_sgt *sgt; };
struct sn_mr {
    void *dmabuf;
    struct sn_mr_map map;
    struct test_umem *umem;
    u64 base, size, fail_address;
    u32 extent;
    int map_error;
    unsigned int lookups, maps, syncs;
};
struct sn_link;
struct sn_device {
    int lock;
    bool dead, grouped;
    struct sn_link *link;
    u64 tx_frames;
};
struct sn_link {
    struct sn_device *device;
    bool reset_rings, zdata, faulted;
    struct sn_mr *zdata_map_mr;
    struct sn_mr_map *zdata_map;
    struct tb_ring *data_tx_ring, *data_rx_ring;
    struct sn_slot data_tx[SN_RING_SIZE], data_rx[SN_RING_SIZE];
    unsigned int data_tx_head, data_tx_tail, data_rx_head, data_rx_tail;
    u32 zdata_posted;
};
struct sn_qp { struct sn_mr *zc_mr; u64 zc_address; u32 zc_total; };
static struct tb_ring *core_locked;
static struct test_umem umem;

static int __tb_ring_batch_begin(struct tb_ring *r, unsigned long *flags)
{
    assert(!core_locked && !r->locked);
    r->begins++;
    if (!r->running || r->begins == r->fail_begin) return -ESHUTDOWN;
    *flags = 0xcafe;
    core_locked = r; r->locked = true; r->batch_count = 0;
    return 0;
}
static void __tb_ring_batch_add(struct tb_ring *r, struct ring_frame *f)
{
    assert(core_locked == r && r->locked);
    assert(r->head - r->tail < SN_RING_SIZE - 1);
    /* Deliberately independent of the production batch limit. */
    assert(++r->batch_count <= 16);
    for (unsigned int i = r->tail; i != r->head; i++)
        assert(r->owned[i % SN_RING_SIZE] != f);
    assert(f->buffer_phy && !f->flags);
    if (r->tx) assert(f->sof == 1 && f->eof == 2);
    else assert(!f->size);
    r->owned[r->head++ % SN_RING_SIZE] = f;
    assert(r->recorded < 256);
    r->record[r->recorded].dma = f->buffer_phy;
    r->record[r->recorded++].size = r->tx ? (f->size ? f->size : SN_FRAME) : 0;
}
static void __tb_ring_batch_commit(struct tb_ring *r, unsigned long flags)
{
    assert(core_locked == r && r->locked && flags == 0xcafe);
    assert(r->batch_count);
    r->commits++; r->locked = false; core_locked = NULL;
}
static bool sn_slot_done(struct sn_link *l, struct sn_slot *s)
{
    bool done = s->done;
    assert(l->device->lock && !core_locked);
    if (done) s->done = false;
    return done;
}
static int nhi;	/* the link's NHI, as a device identity */
static void *sn_link_nhi(struct sn_link *l) { (void)l; return &nhi; }
static int sn_link_error(struct sn_link *l, int err)
{
    if (!l->device->grouped) return err;
    l->faulted = true;
    return -EAGAIN;
}
static struct sn_mr_map *sn_mr_mapping(struct sn_link *l, struct sn_mr *m)
{
    assert(l->device->lock && !core_locked);
    m->maps++;
    return m->map_error ? ERR_PTR(m->map_error) : &m->map;
}
static struct sn_mr_map *sn_mr_find_map(struct sn_mr *m, void *dev)
{
    assert(dev == &nhi && !core_locked);
    return &m->map;
}
static dma_addr_t sn_mr_dma(struct sn_mr *m, struct sn_mr_map *map, u64 address, u32 *max)
{
    assert(!core_locked && map == &m->map);
    assert(address >= m->base && address - m->base < m->size);
    m->lookups++;
    if (m->fail_address && address >= m->fail_address) { *max = 0; return 0; }
    *max = min(m->extent - (u32)((address - m->base) % m->extent),
               (u32)(m->size - (address - m->base)));
    return address + 0x10000000;
}
static void dma_sync_sg_for_device(void *dev, void *sgl, int nents, int direction)
{
    struct sn_mr *m = dev;
    assert(!core_locked && !m->dmabuf && !sgl && !nents && direction == DMA_TO_DEVICE);
    m->syncs++;
}
#include "native-ring.inc"

static void init(struct sn_device *d, struct sn_link *l, struct tb_ring *tx, struct tb_ring *rx, struct sn_mr *m)
{
    assert(!core_locked);
    memset(d, 0, sizeof(*d)); memset(l, 0, sizeof(*l));
    memset(tx, 0, sizeof(*tx)); memset(rx, 0, sizeof(*rx));
    memset(m, 0, sizeof(*m));
    d->lock = 1; l->zdata = true; d->link = l; l->device = d;
    l->data_tx_ring = tx; l->data_rx_ring = rx;
    tx->running = rx->running = true; tx->tx = true;
    m->base = 0x100000; m->size = 1024 * 1024; m->extent = SN_FRAME;
    m->map.dev = m; m->map.sgt = &umem.sgt_append.sgt; m->umem = &umem;
}
static void check_frames(struct tb_ring *r, struct sn_mr *m, unsigned int n, u32 total)
{
    assert(r->recorded == n && !r->locked && !core_locked);
    for (unsigned int i = 0; i < n; i++) {
        assert(r->record[i].dma == m->base + 0x10000000 + (u64)i * SN_FRAME);
        if (r->tx) assert(r->record[i].size == min(SN_FRAME, total - i * SN_FRAME));
    }
}
static void complete_tx(struct sn_device *d, struct tb_ring *r, unsigned int count)
{
    assert(count <= r->head - r->tail);
    for (unsigned int i = 0; i < count; i++) {
        struct ring_frame *f = r->owned[r->tail++ % SN_RING_SIZE];
        /* frame is the first member; core and software counters have
         * independent origins and may already have wrapped. */
        struct sn_slot *s = (struct sn_slot *)f;
        assert(s >= d->link->data_tx && s < d->link->data_tx + SN_RING_SIZE);
        assert(!s->done);
        s->done = true;
    }
}
static void test_tx_window(void)
{
    struct sn_device d; struct sn_link L; struct tb_ring tx, rx; struct sn_mr m;
    u32 total = 70 * SN_FRAME + 13, offset = 0;
    init(&d, &L, &tx, &rx, &m);
    L.data_tx_head = L.data_tx_tail = SN_RING_SIZE - 2; /* slot wrap */
    assert(sn_data_burst(&L, &m, m.base, total, &offset) == -EAGAIN);
    assert(offset == 63 * SN_FRAME && L.data_tx_head - L.data_tx_tail == 63);
    assert(tx.begins == 4 && tx.commits == 4 && d.tx_frames == 63);
    check_frames(&tx, &m, 63, total);
    unsigned int begins = tx.begins;
    assert(sn_data_burst(&L, &m, m.base, total, &offset) == -EAGAIN);
    assert(tx.begins == begins && offset == 63 * SN_FRAME);
    complete_tx(&d, &tx, tx.head - tx.tail);
    assert(!sn_data_burst(&L, &m, m.base, total, &offset));
    assert(offset == total && d.tx_frames == 71 && tx.commits == 5);
    check_frames(&tx, &m, 71, total);
    begins = tx.begins;
    assert(!sn_data_burst(&L, &m, m.base, total, &offset) && tx.begins == begins);
    puts("ok - data TX batches: bounded doorbells, full-ring resume, wrap, short tail, no duplicates");
}
static void test_tx_failures(void)
{
    struct sn_device d; struct sn_link L; struct tb_ring tx, rx; struct sn_mr m;
    u32 total = 40 * SN_FRAME, offset = 0;
    init(&d, &L, &tx, &rx, &m);
    tx.running = false;
    assert(sn_data_burst(&L, &m, m.base, total, &offset) == -ESHUTDOWN);
    assert(!offset && !L.data_tx_head && !d.tx_frames && !tx.recorded && !core_locked);
    tx.running = true; tx.fail_begin = tx.begins + 2;
    assert(sn_data_burst(&L, &m, m.base, total, &offset) == -ESHUTDOWN);
    assert(offset == 16 * SN_FRAME && L.data_tx_head == 16 && d.tx_frames == 16);
    assert(tx.commits == 1);
    check_frames(&tx, &m, 16, total);
    tx.fail_begin = 0;
    assert(!sn_data_burst(&L, &m, m.base, total, &offset));
    assert(offset == total && L.data_tx_head == 40 && d.tx_frames == 40);
    check_frames(&tx, &m, 40, total);

    init(&d, &L, &tx, &rx, &m); offset = 0;
    m.fail_address = m.base + 17 * SN_FRAME;
    assert(sn_data_burst(&L, &m, m.base, total, &offset) == -EFAULT);
    assert(offset == 16 * SN_FRAME && L.data_tx_head == 16 && tx.commits == 1);
    m.fail_address = 0;
    assert(!sn_data_burst(&L, &m, m.base, total, &offset));
    check_frames(&tx, &m, 40, total);
    puts("ok - data TX errors retain only committed prefix; failed prepare/begin cannot advance ownership");
}
static void test_rx_window(void)
{
    struct sn_device d; struct sn_link L; struct tb_ring tx, rx; struct sn_mr m;
    init(&d, &L, &tx, &rx, &m);
    struct sn_qp q = { &m, m.base, 70 * SN_FRAME + 13 };
    L.data_rx_head = L.data_rx_tail = SN_RING_SIZE - 2;
    assert(!sn_zdata_repost(&L, &q));
    assert(L.zdata_posted == 63 * SN_FRAME && L.data_rx_head - L.data_rx_tail == 63);
    assert(rx.commits == 4 && rx.recorded == 63);
    assert(!sn_zdata_repost(&L, &q) && rx.commits == 4);
    /* Model the caller harvesting 16 RX completions, freeing those slots. */
    rx.tail += 16; L.data_rx_tail += 16;
    assert(!sn_zdata_repost(&L, &q));
    assert(L.zdata_posted == q.zc_total && rx.commits == 5);
    check_frames(&rx, &m, 71, q.zc_total);
    assert(!sn_zdata_repost(&L, &q) && rx.commits == 5);
    puts("ok - data RX batches: bounded window, wrap, repost accounting, short tail and no empty batch");
}
static void test_rx_failures(void)
{
    struct sn_device d; struct sn_link L; struct tb_ring tx, rx; struct sn_mr m;
    init(&d, &L, &tx, &rx, &m);
    struct sn_qp q = { &m, m.base, 40 * SN_FRAME };
    rx.fail_begin = 1;
    assert(sn_zdata_repost(&L, &q) == -ESHUTDOWN);
    assert(!L.data_rx_head && !L.zdata_posted && !rx.recorded && !core_locked);
    rx.fail_begin = rx.begins + 2;
    assert(sn_zdata_repost(&L, &q) == -ESHUTDOWN);
    assert(L.data_rx_head == 16 && L.zdata_posted == 16 * SN_FRAME && rx.commits == 1);
    rx.fail_begin = 0;
    assert(!sn_zdata_repost(&L, &q));
    check_frames(&rx, &m, 40, q.zc_total);

    init(&d, &L, &tx, &rx, &m);
    m.fail_address = m.base + 17 * SN_FRAME;
    assert(sn_zdata_repost(&L, &q) == -EFAULT);
    assert(L.data_rx_head == 16 && L.zdata_posted == 16 * SN_FRAME && rx.commits == 1);
    m.fail_address = 0;
    assert(!sn_zdata_repost(&L, &q));
    check_frames(&rx, &m, 40, q.zc_total);
    puts("ok - data RX errors leave unsubmitted pages unowned and preserve committed prefix");
}
static void test_repeated_refill(void)
{
    struct sn_device d; struct sn_link L; struct tb_ring tx, rx; struct sn_mr m;
    const unsigned int completed[] = {1, 15, 16};
    u32 total = 180 * SN_FRAME + 13, offset = 0;
    unsigned int pass = 0, calls = 1;
    init(&d, &L, &tx, &rx, &m);
    m.extent = 16 * SN_FRAME; /* DMA extents can span many frames. */
    L.data_tx_head = L.data_tx_tail = UINT_MAX - 3;
    tx.head = tx.tail = UINT_MAX - 17;
    assert(sn_data_burst(&L, &m, m.base, total, &offset) == -EAGAIN);
    while (offset < total) {
        unsigned int count = min(completed[pass++ % 3], tx.head - tx.tail);
        assert(count);
        complete_tx(&d, &tx, count);
        int ret = sn_data_burst(&L, &m, m.base, total, &offset);
        calls++;
        assert(ret == (offset < total ? -EAGAIN : 0));
        assert(L.data_tx_head - L.data_tx_tail == tx.head - tx.tail);
        check_frames(&tx, &m, (offset + SN_FRAME - 1) / SN_FRAME, total);
    }
    complete_tx(&d, &tx, tx.head - tx.tail);
    assert(!sn_data_burst(&L, &m, m.base, total, &offset)); calls++;
    assert(L.data_tx_head == L.data_tx_tail && tx.head == tx.tail);
    assert(m.syncs == calls && m.maps == calls);
    check_frames(&tx, &m, 181, total);

    init(&d, &L, &tx, &rx, &m);
    m.extent = 16 * SN_FRAME;
    struct sn_qp q = { &m, m.base, total };
    L.data_rx_head = L.data_rx_tail = UINT_MAX - 3;
    rx.head = rx.tail = UINT_MAX - 17;
    pass = 0;
    assert(!sn_zdata_repost(&L, &q));
    while (L.zdata_posted < total) {
        unsigned int count = min(completed[pass++ % 3], rx.head - rx.tail);
        assert(count);
        for (unsigned int i = 0; i < count; i++) {
            assert(rx.owned[rx.tail++ % SN_RING_SIZE] ==
                   &L.data_rx[L.data_rx_tail++ % SN_RING_SIZE].frame);
        }
        assert(!sn_zdata_repost(&L, &q));
        assert(L.data_rx_head - L.data_rx_tail == rx.head - rx.tail);
        check_frames(&rx, &m, (L.zdata_posted + SN_FRAME - 1) / SN_FRAME, total);
    }
    check_frames(&rx, &m, 181, total);
    puts("ok - repeated TX/RX partial refills preserve ownership through unsigned rollover and multi-frame DMA extents; CPU TX sync retained");
}
static void test_admission_and_gpu(void)
{
    struct sn_device d; struct sn_link L; struct tb_ring tx, rx; struct sn_mr m;
    u32 offset = 0;
    init(&d, &L, &tx, &rx, &m);
    d.dead = true;
    assert(sn_data_burst(&L, &m, m.base, SN_FRAME, &offset) == -ENOLINK && !m.maps);
    d.dead = false; L.reset_rings = true;
    assert(sn_data_burst(&L, &m, m.base, SN_FRAME, &offset) == -ENOLINK && !m.maps);
    L.reset_rings = false; m.map_error = -ENOMEM;
    assert(sn_data_burst(&L, &m, m.base, SN_FRAME, &offset) == -ENOMEM && !tx.begins);
    m.map_error = 0; m.dmabuf = &m;
    assert(!sn_data_burst(&L, &m, m.base, SN_FRAME, &offset));
    assert(!m.syncs && offset == SN_FRAME && tx.commits == 1);
    check_frames(&tx, &m, 1, SN_FRAME);

    init(&d, &L, &tx, &rx, &m); offset = 0;
    L.data_tx_head = 1; L.data_tx[0].done = L.data_tx[0].canceled = true;
    assert(sn_data_burst(&L, &m, m.base, SN_FRAME, &offset) == -EIO);
    assert(!offset && !tx.begins);
    struct sn_qp q = {0};
    assert(!sn_zdata_repost(&L, &q) && !rx.begins);
    /* Grouped: a link failure marks the link for quarantine and reports
     * -EAGAIN, so the engine waits for the failover instead of failing the QP. */
    init(&d, &L, &tx, &rx, &m); offset = 0; d.grouped = true;
    L.data_tx_head = 1; L.data_tx[0].done = L.data_tx[0].canceled = true;
    assert(sn_data_burst(&L, &m, m.base, SN_FRAME, &offset) == -EAGAIN && L.faulted);
    assert(sn_data_burst(&L, &m, m.base, SN_FRAME, &offset) == -EAGAIN && !tx.begins);
    init(&d, &L, &tx, &rx, &m); offset = 0; d.grouped = true; tx.running = false;
    assert(sn_data_burst(&L, &m, m.base, SN_FRAME, &offset) == -EAGAIN && L.faulted);
    init(&d, &L, &tx, &rx, &m); d.grouped = true; rx.running = false;
    struct sn_qp g = { &m, m.base, SN_FRAME };
    assert(sn_zdata_repost(&L, &g) == -EAGAIN && L.faulted && !L.zdata_posted);
    init(&d, &L, &tx, &rx, &m); offset = 0; d.grouped = true; L.zdata = false;
    assert(sn_data_burst(&L, &m, m.base, SN_FRAME, &offset) == -EAGAIN && L.faulted && !m.maps);
    puts("ok - data batching preserves admission, cancellation and exporter-owned GPU mappings; grouped link failures mark the link and report -EAGAIN");
}
int main(void)
{
    test_tx_window(); test_tx_failures(); test_rx_window(); test_rx_failures();
    test_repeated_refill(); test_admission_and_gpu();
    return 0;
}
