// SPDX-License-Identifier: GPL-2.0-only
/*
 * strix-verbs-tp2: gufo's TP2 exchange over verbs, reproduced exactly.
 *
 * Source: neuhaus/gufo 3eb33a5, src/models/qwen38_flash_next/kernels/rocm/
 * verbs.cpp. One RC QP from PSN 0 with retry_cnt and rnr_retry 7; one 16-entry
 * CQ on a completion channel; 16-deep queues; four receives posted with no
 * scatter entry; and every exchange is an RDMA WRITE with immediate of a
 * 64-byte header plus the payload, from the start of one of three 48 MiB
 * windows of a 144 MiB send MR into the same window of the peer's 144 MiB
 * receive MR. The immediate is the operation number. Both sides write, then
 * wait for their own write's completion and the peer's write; the peer may be
 * one exchange ahead. Every received byte is checked after the timed region.
 *
 *   strix-verbs-tp2 [--len N] [--gap-us N] [--events] [--no-check]
 *                   --live DEVICE listen|connect PEER-IPv4 TCP-PORT [ITERATIONS]
 *
 *   --len N     payload bytes after the header, a multiple of 4 (default 10240,
 *               one token of a 2560-wide model at fp32)
 *   --gap-us N  busy-wait before each exchange, as layer compute would
 *   --events    always sleep on the completion channel; gufo spins for 5 ms
 *               first and sleeps only when the peer is slow
 *   --no-check  check only the header and the immediate
 *   --offset N  place each message N bytes into its window (gufo uses 0). An
 *               offset that is not frame aligned keeps messages up to 2 MiB
 *               on the staged path, for comparing it with zero-copy
 *   --slow-us N report every exchange slower than N us: when it happened and
 *               whether this side's write or the peer's write was late
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <infiniband/verbs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define WINDOW_BYTES (48u << 20)
#define WINDOWS 3u
#define BUFFER_BYTES ((size_t)WINDOW_BYTES * WINDOWS)
#define DATA_OFFSET 64u
#define POSTED_RECEIVES 4u
#define QUEUE_DEPTH 16u
#define WRITE_TAG (1ULL << 63)
#define SPIN_NS 5000000LL
#define TIMEOUT_NS 30000000000LL
#define BOOTSTRAP_MAGIC 0x54503276u /* "TP2v" */

struct bootstrap { uint32_t magic, qpn, rkey, mtu; uint64_t recv_address; union ibv_gid gid; };
struct window_header { uint64_t operation; uint32_t bytes, side; };
struct options { unsigned len, gap_us, iterations, slow_us, offset; bool events, check; };
struct link {
	struct ibv_context *ctx; struct ibv_pd *pd; struct ibv_comp_channel *channel;
	struct ibv_cq *cq; struct ibv_qp *qp; struct ibv_mr *send_mr, *recv_mr;
	uint8_t *send, *recv; uint64_t remote_recv; uint32_t remote_rkey;
	bool early;	/* the peer's next write already arrived */
	int64_t written_at, received_at;	/* of the current exchange */
};

static void fail(const char *what)
{
	fprintf(stderr, "FAIL: %s (errno=%d: %s)\n", what, errno, strerror(errno));
	exit(1);
}
static void require(bool ok, const char *what) { if (!ok) fail(what); }
static void verb(int ret, const char *what) { if (ret) { errno = ret; fail(what); } }
static int64_t nanoseconds(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}
static unsigned parse_count(const char *text, unsigned max, const char *what)
{
	char *end = NULL;
	unsigned long v = strtoul(text, &end, 10);

	require(end && !*end && v <= max, what);
	return (unsigned)v;
}

/* ---- TCP bootstrap ---------------------------------------------------- */
static int bootstrap_socket(bool listening, const char *address, const char *port)
{
	struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons((uint16_t)atoi(port)) };
	int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;

	require(fd >= 0 && inet_pton(AF_INET, address, &sa.sin_addr) == 1, "bootstrap address");
	if (listening) {
		int peer;

		require(!setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) &&
			!bind(fd, (struct sockaddr *)&sa, sizeof(sa)) && !listen(fd, 1), "bootstrap listen");
		peer = accept(fd, NULL, NULL);
		require(peer >= 0, "bootstrap accept");
		close(fd);
		fd = peer;
	} else {
		int64_t deadline = nanoseconds() + TIMEOUT_NS;

		while (connect(fd, (struct sockaddr *)&sa, sizeof(sa))) {
			require(nanoseconds() < deadline, "bootstrap connect");
			close(fd); usleep(100000);
			fd = socket(AF_INET, SOCK_STREAM, 0);
			require(fd >= 0, "bootstrap socket");
		}
	}
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	return fd;
}
static void stream(int fd, void *buf, size_t n, bool writing)
{
	uint8_t *p = buf;

	while (n) {
		ssize_t done = writing ? write(fd, p, n) : read(fd, p, n);

		require(done > 0, writing ? "bootstrap write" : "bootstrap read");
		p += done; n -= (size_t)done;
	}
}
/* Both sides send, then both receive: neither blocks on the other's order. */
static void swap(int fd, const void *mine, void *theirs, size_t n)
{
	stream(fd, (void *)mine, n, true);
	stream(fd, theirs, n, false);
}

/* ---- verbs setup, value for value as gufo's Ibrverbs::Initialize ------ */
static struct ibv_context *open_named(const char *name)
{
	struct ibv_device **list;
	struct ibv_context *ctx = NULL;
	int n;

	list = ibv_get_device_list(&n);
	require(list != NULL, "device list");
	for (int i = 0; i < n; i++)
		if (!strcmp(ibv_get_device_name(list[i]), name))
			ctx = ibv_open_device(list[i]);
	ibv_free_device_list(list);
	require(ctx != NULL, "open the named RDMA device");
	return ctx;
}
static uint8_t *window_buffer(void)
{
	void *p = mmap(NULL, BUFFER_BYTES, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	require(p != MAP_FAILED, "mmap a 144 MiB window buffer");
	return p;
}
static void post_receive(struct link *l)
{
	struct ibv_recv_wr wr = {0}, *bad = NULL;	/* no scatter entry, as gufo */

	verb(ibv_post_recv(l->qp, &wr, &bad), "post a scatter-less receive");
}
static void create_link(struct link *l, const char *device)
{
	const int access = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_WRITE;
	struct ibv_qp_init_attr init = { .qp_type = IBV_QPT_RC, .sq_sig_all = 0,
		.cap = { .max_send_wr = QUEUE_DEPTH, .max_recv_wr = QUEUE_DEPTH,
			 .max_send_sge = 1, .max_recv_sge = 1 } };
	struct ibv_port_attr port;

	l->ctx = open_named(device);
	verb(ibv_query_port(l->ctx, 1, &port), "query port");
	require(port.state == IBV_PORT_ACTIVE, "port 1 is active");
	l->pd = ibv_alloc_pd(l->ctx);
	l->channel = ibv_create_comp_channel(l->ctx);
	require(l->pd && l->channel, "PD and completion channel");
	l->cq = ibv_create_cq(l->ctx, 16, NULL, l->channel, 0);
	require(l->cq != NULL, "16-entry CQ on the completion channel");
	l->send = window_buffer(); l->recv = window_buffer();
	l->send_mr = ibv_reg_mr(l->pd, l->send, BUFFER_BYTES, access);
	l->recv_mr = ibv_reg_mr(l->pd, l->recv, BUFFER_BYTES, access);
	require(l->send_mr && l->recv_mr, "register two 144 MiB MRs (memlock?)");
	init.send_cq = init.recv_cq = l->cq;
	l->qp = ibv_create_qp(l->pd, &init);
	require(l->qp != NULL, "RC QP with 16-deep queues");
}
static void connect_link(struct link *l, int fd)
{
	struct ibv_qp_attr attr = {0};
	struct ibv_port_attr port;
	struct bootstrap mine = { .magic = BOOTSTRAP_MAGIC }, theirs;

	verb(ibv_query_port(l->ctx, 1, &port), "query port");
	verb(ibv_query_gid(l->ctx, 1, 0, &mine.gid), "GID 0");	/* --tp-gid-index 0 */
	mine.qpn = l->qp->qp_num; mine.rkey = l->recv_mr->rkey; mine.mtu = port.active_mtu;
	mine.recv_address = (uintptr_t)l->recv;
	attr.qp_state = IBV_QPS_INIT; attr.pkey_index = 0; attr.port_num = 1;
	attr.qp_access_flags = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_WRITE;
	verb(ibv_modify_qp(l->qp, &attr, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT |
			   IBV_QP_ACCESS_FLAGS), "INIT");
	swap(fd, &mine, &theirs, sizeof(mine));
	require(theirs.magic == BOOTSTRAP_MAGIC && theirs.qpn && theirs.rkey, "peer bootstrap");
	l->remote_recv = theirs.recv_address; l->remote_rkey = theirs.rkey;

	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_RTR;
	attr.path_mtu = theirs.mtu < mine.mtu ? theirs.mtu : mine.mtu;
	attr.dest_qp_num = theirs.qpn; attr.rq_psn = 0;
	attr.max_dest_rd_atomic = 1; attr.min_rnr_timer = 12;
	attr.ah_attr.grh.hop_limit = 64; attr.ah_attr.grh.sgid_index = 0;
	attr.ah_attr.is_global = 1; attr.ah_attr.port_num = 1;
	attr.ah_attr.grh.dgid = theirs.gid;
	verb(ibv_modify_qp(l->qp, &attr, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU |
			   IBV_QP_DEST_QPN | IBV_QP_RQ_PSN | IBV_QP_MAX_DEST_RD_ATOMIC |
			   IBV_QP_MIN_RNR_TIMER), "RTR");
	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_RTS; attr.sq_psn = 0; attr.timeout = 14;
	attr.retry_cnt = 7; attr.rnr_retry = 7; attr.max_rd_atomic = 1;
	verb(ibv_modify_qp(l->qp, &attr, IBV_QP_STATE | IBV_QP_SQ_PSN | IBV_QP_TIMEOUT |
			   IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY | IBV_QP_MAX_QP_RD_ATOMIC),
	     "RTS with retry_cnt and rnr_retry 7");
	for (unsigned i = 0; i < POSTED_RECEIVES; i++)
		post_receive(l);
	{
		uint32_t ready = BOOTSTRAP_MAGIC, peer_ready = 0;

		swap(fd, &ready, &peer_ready, sizeof(ready));
		require(peer_ready == BOOTSTRAP_MAGIC, "post-RTS readiness");
	}
}

/* ---- one exchange ----------------------------------------------------- */
static uint32_t word(uint64_t operation, unsigned side, unsigned j)
{
	return (uint32_t)(operation * 2654435761u) ^ (j * 40503u) ^ (side ? 0x5a5a5a5au : 0);
}
static unsigned window_offset;	/* --offset */
static uint8_t *window(uint8_t *base, uint64_t operation)
{
	return base + (size_t)(operation % WINDOWS) * WINDOW_BYTES + window_offset;
}
static void fill(struct link *l, uint64_t operation, unsigned side, const struct options *o)
{
	uint8_t *w = window(l->send, operation);
	struct window_header h = { operation, o->len, side };
	uint32_t *data = (uint32_t *)(w + DATA_OFFSET);

	memcpy(w, &h, sizeof(h));
	if (o->check)
		for (unsigned j = 0; j < o->len / 4; j++) data[j] = word(operation, side, j);
}
static unsigned verify(const struct link *l, uint64_t operation, unsigned peer_side,
		       const struct options *o)
{
	const uint8_t *w = window(l->recv, operation);
	const uint32_t *data = (const uint32_t *)(w + DATA_OFFSET);
	struct window_header h;
	unsigned wrong = 0;

	memcpy(&h, w, sizeof(h));
	if (h.operation != operation || h.bytes != o->len || h.side != peer_side)
		return o->len / 4 + 1;
	if (o->check)
		for (unsigned j = 0; j < o->len / 4; j++) wrong += data[j] != word(operation, peer_side, j);
	return wrong;
}
static void post_write(struct link *l, uint64_t operation, const struct options *o)
{
	uint8_t *w = window(l->send, operation);
	struct ibv_sge sge = { .addr = (uintptr_t)w, .length = DATA_OFFSET + o->len,
			       .lkey = l->send_mr->lkey };
	struct ibv_send_wr wr = { .wr_id = WRITE_TAG | operation, .sg_list = &sge, .num_sge = 1,
		.opcode = IBV_WR_RDMA_WRITE_WITH_IMM, .send_flags = IBV_SEND_SIGNALED,
		.imm_data = htonl((uint32_t)operation) }, *bad = NULL;

	wr.wr.rdma.remote_addr = l->remote_recv + (w - l->send);
	wr.wr.rdma.rkey = l->remote_rkey;
	verb(ibv_post_send(l->qp, &wr, &bad), "post RDMA WRITE with immediate");
}
/* gufo's TakeCompletion: this rank's write, or the peer's write for this
 * exchange or the next one. */
static void take(struct link *l, const struct ibv_wc *wc, uint64_t operation,
		 unsigned bytes, bool *written, bool *received)
{
	uint32_t imm;

	if (wc->status != IBV_WC_SUCCESS) {
		fprintf(stderr, "FAIL: completion status %d (%s), opcode %d, wr_id %#llx\n", wc->status,
			ibv_wc_status_str(wc->status), wc->opcode, (unsigned long long)wc->wr_id);
		exit(1);
	}
	if (wc->opcode == IBV_WC_RDMA_WRITE) {
		require(wc->wr_id == (WRITE_TAG | operation), "write completion in order");
		*written = true; l->written_at = nanoseconds();
		return;
	}
	require(wc->opcode == IBV_WC_RECV_RDMA_WITH_IMM && (wc->wc_flags & IBV_WC_WITH_IMM),
		"RECV_RDMA_WITH_IMM with the immediate flag");
	require(wc->byte_len == bytes, "byte_len is the written length");
	post_receive(l);
	imm = ntohl(wc->imm_data);
	if (imm == (uint32_t)operation) { *received = true; l->received_at = nanoseconds(); }
	else if (imm == (uint32_t)(operation + 1) && !l->early) l->early = true;
	else { fprintf(stderr, "FAIL: immediate %u while waiting for %llu\n", imm,
		       (unsigned long long)operation); exit(1); }
}
static void wait_exchange(struct link *l, uint64_t operation, const struct options *o)
{
	int64_t start = nanoseconds();
	bool written = false, received = l->early;

	if (l->early) l->received_at = start;
	l->early = false;
	while (!written || !received) {
		struct ibv_wc wc[4];
		int n = ibv_poll_cq(l->cq, 4, wc);

		require(n >= 0, "poll CQ");
		for (int i = 0; i < n; i++) take(l, &wc[i], operation, DATA_OFFSET + o->len, &written, &received);
		if (n || (written && received)) continue;
		require(nanoseconds() - start < TIMEOUT_NS, "exchange timed out");
		if (o->events || nanoseconds() - start > SPIN_NS) {
			struct ibv_cq *event_cq; void *context;

			verb(ibv_req_notify_cq(l->cq, 0), "arm CQ");
			n = ibv_poll_cq(l->cq, 4, wc);	/* whatever landed before the arm */
			require(n >= 0, "poll CQ");
			for (int i = 0; i < n; i++) take(l, &wc[i], operation, DATA_OFFSET + o->len, &written, &received);
			if (n) continue;
			require(!ibv_get_cq_event(l->channel, &event_cq, &context) && event_cq == l->cq,
				"completion channel event");
			ibv_ack_cq_events(l->cq, 1);
		}
	}
}

/* ---- report ----------------------------------------------------------- */
static int compare_i64(const void *a, const void *b)
{
	int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;

	return (x > y) - (x < y);
}
static void report(int64_t *samples, unsigned n, unsigned bytes, const char *side)
{
	unsigned skip = n >= 1000 ? 100 : 0, m = n - skip;
	int64_t *s = samples + skip;
	double sum = 0;

	qsort(s, m, sizeof(*s), compare_i64);
	for (unsigned i = 0; i < m; i++) sum += (double)s[i];
#define PCT(p) ((double)s[(size_t)((p) * (double)(m - 1))] / 1000.0)
	printf("LATENCY tp2-write-imm %u x %u B (%s, first %u excluded): min %.2f avg %.2f p50 %.2f p90 %.2f p99 %.2f p99.9 %.2f max %.2f us\n",
	       m, bytes, side, skip, (double)s[0] / 1000.0, sum / m / 1000.0,
	       PCT(0.50), PCT(0.90), PCT(0.99), PCT(0.999), (double)s[m - 1] / 1000.0);
#undef PCT
}

int main(int argc, char **argv)
{
	struct options o = { .len = 10240, .iterations = 10000, .check = true };
	struct link l = {0};
	unsigned side, bad = 0;
	int64_t *samples;
	int fd, a = 1;

	for (; a < argc && strcmp(argv[a], "--live"); a++) {
		if (!strcmp(argv[a], "--len") && a + 1 < argc)
			o.len = parse_count(argv[++a], WINDOW_BYTES - DATA_OFFSET, "--len 0..48 MiB-64");
		else if (!strcmp(argv[a], "--gap-us") && a + 1 < argc)
			o.gap_us = parse_count(argv[++a], 1000000, "--gap-us 0..1000000");
		else if (!strcmp(argv[a], "--slow-us") && a + 1 < argc)
			o.slow_us = parse_count(argv[++a], 100000000, "--slow-us");
		else if (!strcmp(argv[a], "--offset") && a + 1 < argc)
			o.offset = parse_count(argv[++a], 1u << 20, "--offset 0..1 MiB");
		else if (!strcmp(argv[a], "--events")) o.events = true;
		else if (!strcmp(argv[a], "--no-check")) o.check = false;
		else break;
	}
	if (argc - a < 5 || argc - a > 6 || strcmp(argv[a], "--live") ||
	    (strcmp(argv[a + 2], "listen") && strcmp(argv[a + 2], "connect")) || o.len % 4) {
		fprintf(stderr, "usage: %s [--len N] [--gap-us N] [--events] [--no-check] --live DEVICE listen|connect PEER-IPv4 TCP-PORT [ITERATIONS]\n",
			argv[0]);
		return 2;
	}
	require(o.offset + DATA_OFFSET + o.len <= WINDOW_BYTES, "--offset + 64 + --len fits a window");
	window_offset = o.offset;
	if (argc - a == 6) o.iterations = parse_count(argv[a + 5], 10000000, "iterations 1..10000000");
	require(o.iterations > 0, "at least one iteration");
	side = !strcmp(argv[a + 2], "listen");
	samples = calloc(o.iterations, sizeof(*samples));
	require(samples != NULL, "sample buffer");
	create_link(&l, argv[a + 1]);
	fd = bootstrap_socket(side, argv[a + 3], argv[a + 4]);
	connect_link(&l, fd);
	int64_t epoch = nanoseconds();
	for (uint64_t op = 0; op < o.iterations; op++) {
		int64_t start;

		fill(&l, op, side, &o);
		if (o.gap_us) {
			int64_t until = nanoseconds() + (int64_t)o.gap_us * 1000;

			while (nanoseconds() < until) ;
		}
		start = nanoseconds();
		post_write(&l, op, &o);
		wait_exchange(&l, op, &o);
		samples[op] = nanoseconds() - start;
		if (o.slow_us && samples[op] > (int64_t)o.slow_us * 1000)
			printf("SLOW op %llu at %.3f s: %.1f us; own write done at +%.1f us, peer's write at +%.1f us\n",
			       (unsigned long long)op, (double)(start - epoch) / 1e9, (double)samples[op] / 1e3,
			       (double)(l.written_at - start) / 1e3, (double)(l.received_at - start) / 1e3);
		bad += verify(&l, op, !side, &o);
	}
	{
		uint32_t done = BOOTSTRAP_MAGIC, peer_done = 0;	/* drain before teardown */

		swap(fd, &done, &peer_done, sizeof(done));
	}
	if (o.gap_us) printf("gap: %u us busy before each exchange\n", o.gap_us);
	report(samples, o.iterations, DATA_OFFSET + o.len, side ? "listen" : "connect");
	if (bad) {
		fprintf(stderr, "FAIL: %u words differ from the peer's payload\n", bad);
		return 1;
	}
	printf("PASS tp2: %u exchanges x %u B, RDMA WRITE with immediate from PSN 0, immediates in order, %s (%s)\n",
	       o.iterations, DATA_OFFSET + o.len, o.check ? "every byte checked" : "headers checked",
	       side ? "listen" : "connect");
	return 0;
}
