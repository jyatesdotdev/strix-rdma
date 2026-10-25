/* SPDX-License-Identifier: GPL-2.0-only */
#include <assert.h>
#include <stdio.h>
#include "../verbs/native_wire.h"
#include "../verbs/native_platform.h"

static struct sn_header header(void)
{
	struct sn_header h = {0};

	h.opcode = SN_SEND; h.src_qpn = 1; h.dst_qpn = 2;
	h.src_epoch = 3; h.dst_epoch = 4;
	h.src_generation = 5; h.dst_generation = 6;
	h.sequence = 0xffffff;
	h.ack_sequence = 1;	/* v4: every request carries its attempt */
	return h;
}
static void repair_crc(sn_u8 *p, size_t n)
{
	sn_put32(p + 96, sn_crc(p, n));
}
static void test_codec(void)
{
	sn_u8 p[SN_FRAME], saved[SN_FRAME];
	struct sn_header h = header(), got;
	const unsigned sizes[] = {0, 1, SN_PAYLOAD, SN_MESSAGE};
	size_t i, j, n;

	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		h.total = sizes[i]; h.offset = 0;
		do {
			h.length = h.total - h.offset;
			if (h.length > SN_PAYLOAD) h.length = SN_PAYLOAD;
			memset(p, 0xa5, sizeof(p));
			n = SN_HEADER + h.length;
			assert(sn_encode(p, n - 1, &h));
			assert(!sn_encode(p, n, &h));
			assert(!sn_decode(&got, p, n));
			assert(!memcmp(&got, &h, sizeof(h)));
			h.offset += h.length;
		} while (h.offset < h.total);
	}
	puts("ok 1 - roundtrip segmentation at 0, 1, 3984 and 2 MiB");
	h = header(); h.length = h.total = 1;
	assert(!sn_encode(p, sizeof(p), &h));
	n = SN_HEADER + h.length;
	memcpy(saved, p, n);
	for (i = 0; i < n; i++) {
		for (j = 0; j < 8; j++) {
			memcpy(p, saved, n); p[i] ^= 1U << j;
			assert(sn_decode(&got, p, n));
		}
	}
	memcpy(p, saved, n);
	assert(sn_decode(&got, p, n - 1));
	assert(sn_decode(&got, p, n + 1));
	for (i = 0; i < SN_HEADER; i++) assert(sn_decode(&got, p, i));
	assert(sn_decode(&got, p, SN_FRAME + 1));
	puts("ok 2 - truncation, excess data and every single-bit corruption rejected");
	for (i = 0; i < SN_HEADER; i++) {
		if (!(i == 5 || i == 6 || (i >= 9 && i <= 11) || i >= 100)) continue;
		memcpy(p, saved, n); p[i] = 1; repair_crc(p, n);
		assert(sn_decode(&got, p, n));
	}
	for (i = 0; i < 256; i++) {
		if (i >= SN_SEND && i <= SN_CREDIT) continue;
		memcpy(p, saved, n); p[8] = i; repair_crc(p, n);
		assert(sn_decode(&got, p, n));
	}
	memcpy(p, saved, n); sn_put32(p + 12, SN_MESSAGE + 1); repair_crc(p, n);
	assert(sn_decode(&got, p, n));
	memcpy(p, saved, n); sn_put32(p + 72, ~0U); repair_crc(p, n);
	assert(sn_decode(&got, p, n));
	puts("ok 3 - valid-CRC reserved fields, opcodes and overflow rejected");
}
static void test_admission(void)
{
	struct sn_header h = header();
	struct sn_binding b = {4, 3, 6, 5, 2, 1}, changed;
	struct sn_readiness r = {4, 3, 3, 4, 1, 1, 1, 1, 1}, stale;

	assert(sn_admit(&b, &h));
#define STALE(field) do { changed = b; changed.field++; assert(!sn_admit(&changed, &h)); } while (0)
	STALE(local_epoch); STALE(peer_epoch); STALE(local_generation);
	STALE(peer_generation); STALE(local_qpn); STALE(peer_qpn);
#undef STALE
	assert(sn_ready(&r));
#define NOT_READY(field) do { stale = r; stale.field = 0; assert(!sn_ready(&stale)); } while (0)
	NOT_READY(local_epoch); NOT_READY(peer_epoch); NOT_READY(local_echo);
	NOT_READY(peer_echo); NOT_READY(rx_primed); NOT_READY(rings_started);
	NOT_READY(paths_active); NOT_READY(peer_ready); NOT_READY(carrier);
#undef NOT_READY
	stale = r; stale.local_epoch++; assert(!sn_ready(&stale));
	stale = r; stale.peer_epoch++; assert(!sn_ready(&stale));
	puts("ok 4 - all binding fields and reciprocal activated-path readiness required");
	assert(sn_range(4096, 8192, 4096, 8192));
	assert(sn_range(4096, 8192, 12288, 0));
	assert(!sn_range(4096, 8192, 4095, 1));
	assert(!sn_range(4096, 8192, 12288, 1));
	assert(!sn_range(4096, 8192, 4096, ~(sn_u64)0));
	assert(!sn_range(~(sn_u64)0 - 2, 4, ~(sn_u64)0 - 1, 1));
	assert(!sn_range(1, 1, ~(sn_u64)0, 1));
	puts("ok 5 - MR range arithmetic rejects underflow and overflow");
}
static void test_opcodes(void)
{
	struct sn_header h = header();
	sn_u8 p[SN_FRAME];
	struct sn_header got;
	unsigned int opcode;

	for (opcode = SN_SEND; opcode <= SN_CREDIT; opcode++) {
		h = header(); h.opcode = opcode;
		if (opcode == SN_WRITE || opcode == SN_READ) {
			h.rkey = 77; h.address = 0x123456789abcdef0ULL;
		}
		if (opcode == SN_ACK || opcode == SN_READ_ACK) {
			h.ack_sequence = h.sequence; h.sequence = 0;
		}
		if (opcode == SN_CREDIT) h.ack_sequence = 0;
		assert(!sn_encode(p, sizeof(p), &h));
		assert(!sn_decode(&got, p, SN_HEADER));
		assert(!memcmp(&got, &h, sizeof(h)));
	}
	h = header(); h.opcode = SN_READ; h.rkey = 1;
	h.address = ~(sn_u64)0; h.total = 1; assert(!sn_header_valid(&h));
	h = header(); h.opcode = SN_CREDIT; h.ack_sequence = 0; h.total = SN_QUEUE_DEPTH; assert(sn_header_valid(&h));
	h.total = SN_QUEUE_DEPTH + 1; assert(!sn_header_valid(&h));
	h = header(); h.opcode = SN_ACK; h.sequence = 0;
	h.status = SN_STAGED; assert(sn_header_valid(&h));
	h.status = SN_STAGED + 1; assert(!sn_header_valid(&h));
	h = header(); h.rkey = 1; assert(!sn_header_valid(&h));
	h = header(); h.total = 1; assert(!sn_header_valid(&h));
	/* v3: BIND/BIND_ACK may say the sender is a responder still in RTR. */
	h = header(); h.opcode = SN_BIND; h.dst_generation = 0;
	assert(sn_header_valid(&h));
	h.total = SN_BIND_RTR; assert(sn_header_valid(&h));
	h.total = SN_BIND_RTR << 1; assert(!sn_header_valid(&h));
	h.opcode = SN_BIND_ACK; h.dst_generation = 6; h.total = SN_BIND_RTR; assert(sn_header_valid(&h));
	puts("ok 6 - all opcodes roundtrip with canonical operation-specific fields");
}
/* The two zero-copy burst descriptors differ only in whether they name a remote
 * MR: a SEND lands in a buffer the responder posted, a WRITE lands in the
 * requester's MR, so address/rkey are forbidden for one and required for the
 * other. Both are header-less -- no length, no offset, no inline payload. */
static void test_zc_descriptors(void)
{
	struct sn_header h = header(), got;
	sn_u8 p[SN_FRAME];

	h.opcode = SN_ZC_SEND; h.total = SN_MESSAGE;
	assert(sn_header_valid(&h));
	assert(!sn_encode(p, sizeof(p), &h) && !sn_decode(&got, p, SN_HEADER));
	assert(!memcmp(&got, &h, sizeof(h)));
	h.rkey = 7; assert(!sn_header_valid(&h)); h.rkey = 0;
	h.address = SN_FRAME; assert(!sn_header_valid(&h)); h.address = 0;
	h.length = 1; assert(!sn_header_valid(&h)); h.length = 0;
	h.offset = 1; assert(!sn_header_valid(&h)); h.offset = 0;
	h.status = SN_ACCESS; assert(!sn_header_valid(&h)); h.status = SN_OK;
	h.ack_sequence = 0; assert(!sn_header_valid(&h));		/* v4: attempt >= 1 */
	h.ack_sequence = SN_ATTEMPT_MAX + 1; assert(!sn_header_valid(&h));
	h.ack_sequence = 2; h.length = SN_DEAD_NONCE_BYTES; assert(sn_header_valid(&h));
	h.ack_sequence = 1; assert(!sn_header_valid(&h));	/* a dead nonce needs attempt > 1 */
	h.length = 0;
	h.sequence = 0; assert(sn_header_valid(&h)); h.sequence = 0xffffff;	/* v3: PSN 0 */
	h.total = 0; assert(!sn_header_valid(&h));
	h.total = SN_MAX_MESSAGE; assert(sn_header_valid(&h));
	h.total = SN_MAX_MESSAGE + 1; assert(!sn_header_valid(&h)); h.total = SN_MESSAGE;

	h.opcode = SN_ZC_WRITE;
	assert(!sn_header_valid(&h));
	h.address = SN_FRAME; assert(!sn_header_valid(&h));
	h.rkey = 7; assert(sn_header_valid(&h));
	h.address = 0; assert(sn_header_valid(&h));
	h.address = ~(sn_u64)0; assert(!sn_header_valid(&h));
	h.address = SN_FRAME;
	assert(!sn_encode(p, sizeof(p), &h) && !sn_decode(&got, p, SN_HEADER));
	assert(!memcmp(&got, &h, sizeof(h)));
	assert(got.opcode == SN_ZC_WRITE && got.rkey == 7 && got.address == SN_FRAME &&
	       got.total == SN_MESSAGE && !got.length && !got.offset);
	h.length = 1; assert(!sn_header_valid(&h)); h.length = 0;
	h.offset = 1; assert(!sn_header_valid(&h)); h.offset = 0;
	h.status = SN_ACCESS; assert(!sn_header_valid(&h)); h.status = SN_OK;
	h.ack_sequence = 0; assert(!sn_header_valid(&h));		/* v4: attempt >= 1 */
	h.ack_sequence = SN_ATTEMPT_MAX + 1; assert(!sn_header_valid(&h));
	h.ack_sequence = 2; h.length = SN_DEAD_NONCE_BYTES; assert(sn_header_valid(&h));
	h.ack_sequence = 1; assert(!sn_header_valid(&h));	/* a dead nonce needs attempt > 1 */
	h.length = 0;
	h.sequence = 0; assert(sn_header_valid(&h)); h.sequence = 0xffffff;
	h.rkey = 0; assert(!sn_header_valid(&h)); h.rkey = 7;
	h.total = 0; assert(!sn_header_valid(&h));
	h.total = SN_MAX_MESSAGE; assert(sn_header_valid(&h));
	h.total = SN_MAX_MESSAGE + 1; assert(!sn_header_valid(&h)); h.total = SN_MESSAGE;

	h = header(); h.opcode = SN_ZC_READY; h.sequence = 0; h.ack_sequence = 0xffffff;
	h.offset = 1;	/* v4: the attempt answered */
	assert(sn_header_valid(&h));
	assert(!sn_encode(p, sizeof(p), &h) && !sn_decode(&got, p, SN_HEADER));
	assert(!memcmp(&got, &h, sizeof(h)));
	h.total = 1; assert(!sn_header_valid(&h)); h.total = 0;
	h.sequence = 1; assert(!sn_header_valid(&h)); h.sequence = 0;
	h.rkey = 1; assert(!sn_header_valid(&h)); h.rkey = 0;
	h.address = SN_FRAME; assert(!sn_header_valid(&h));
	puts("ok 7 - zero-copy descriptors: ZC_WRITE requires rkey/address, ZC_SEND forbids them");
}
/* The zero-copy READ request names the responder's source MR exactly as a staged
 * SN_READ does. The reply itself carries no header at all: it is payload frames
 * on the data ring, so the descriptor must stay header-less like the other two
 * burst descriptors and must not be confused with a staged SN_READ_REPLY. */
static void test_zc_read_descriptor(void)
{
	struct sn_header h = header(), got;
	sn_u8 p[SN_FRAME];

	h.opcode = SN_ZC_READ; h.total = SN_MESSAGE;
	assert(!sn_header_valid(&h));
	h.address = SN_FRAME; assert(!sn_header_valid(&h));
	h.rkey = 7; assert(sn_header_valid(&h));
	h.address = 0; assert(sn_header_valid(&h));
	h.address = ~(sn_u64)0; assert(!sn_header_valid(&h));
	h.address = SN_FRAME;
	assert(!sn_encode(p, sizeof(p), &h) && !sn_decode(&got, p, SN_HEADER));
	assert(!memcmp(&got, &h, sizeof(h)));
	assert(got.opcode == SN_ZC_READ && got.rkey == 7 && got.address == SN_FRAME &&
	       got.total == SN_MESSAGE && got.sequence == 0xffffff &&
	       !got.length && !got.offset && !got.status && got.ack_sequence == 1);
	h.length = 1; assert(!sn_header_valid(&h)); h.length = 0;
	h.offset = 1; assert(!sn_header_valid(&h)); h.offset = 0;
	h.status = SN_ACCESS; assert(!sn_header_valid(&h)); h.status = SN_OK;
	h.ack_sequence = 0; assert(!sn_header_valid(&h));
	h.ack_sequence = 2; h.length = SN_DEAD_NONCE_BYTES; assert(sn_header_valid(&h));
	h.ack_sequence = 1; assert(!sn_header_valid(&h)); h.length = 0;
	h.sequence = 0; assert(sn_header_valid(&h)); h.sequence = 0xffffff;
	h.rkey = 0; assert(!sn_header_valid(&h)); h.rkey = 7;
	h.total = 0; assert(!sn_header_valid(&h));
	/* Its staged fallback bounds it, unlike a zero-copy SEND or WRITE. */
	h.total = SN_MESSAGE + 1; assert(!sn_header_valid(&h)); h.total = SN_MESSAGE;
	h.src_qpn = 0; assert(!sn_header_valid(&h));
	puts("ok 9 - zero-copy READ request: source rkey/address required, reply stays header-less");
}
/* The wire version is in every frame header. A frame from another version must
 * not decode: two builds that disagree on what the status and opcode values mean
 * cannot form a session. */
static void test_wire_version(void)
{
	struct sn_header h = header(), got;
	sn_u8 p[SN_FRAME];

	h.opcode = SN_READ_ACK; h.sequence = 0;
	assert(!sn_encode(p, sizeof(p), &h));
	p[4] = SN_VERSION + 1;
	assert(sn_decode(&got, p, SN_HEADER));
	repair_crc(p, SN_HEADER);
	assert(sn_decode(&got, p, SN_HEADER));
	p[4] = SN_VERSION;
	repair_crc(p, SN_HEADER);
	assert(!sn_decode(&got, p, SN_HEADER) && got.opcode == SN_READ_ACK);
	p[5] = 1; assert(sn_decode(&got, p, SN_HEADER));
	repair_crc(p, SN_HEADER);
	assert(SN_VERSION == 4);
	puts("ok 10 - the wire version is checked in every frame, and SN_VERSION is 4");
}
/* The probe that recovers a lost READ_ACK while the connection is idle. */
static void test_read_probe(void)
{
	struct sn_header h = header(), got;
	sn_u8 p[SN_FRAME];

	h.opcode = SN_READ_PROBE; h.total = SN_MESSAGE; h.sequence = 0;
	assert(sn_header_valid(&h));			/* v3: serial 0 is PSN 0 */
	h.sequence = 7; assert(sn_header_valid(&h));
	assert(!sn_encode(p, sizeof(p), &h) && !sn_decode(&got, p, SN_HEADER));
	assert(!memcmp(&got, &h, sizeof(h)));
	assert(got.opcode == SN_READ_PROBE && got.sequence == 7 && got.total == SN_MESSAGE);
	h.total = 0; assert(!sn_header_valid(&h)); h.total = SN_MESSAGE;
	h.length = 1; assert(!sn_header_valid(&h)); h.length = 0;
	h.offset = 1; assert(!sn_header_valid(&h)); h.offset = 0;
	h.address = SN_FRAME; assert(!sn_header_valid(&h)); h.address = 0;
	h.rkey = 1; assert(!sn_header_valid(&h)); h.rkey = 0;
	h.status = SN_ACCESS; assert(!sn_header_valid(&h)); h.status = SN_OK;
	h.ack_sequence = 0; assert(!sn_header_valid(&h)); h.ack_sequence = 1;	/* v4: the READ's attempt */
	h.total = SN_MESSAGE + 1; assert(!sn_header_valid(&h));
	puts("ok 11 - READ probe: serial and length only, no payload and no remote key");
}
/* v3: RDMA WRITE with immediate. The immediate travels at bytes 100..103 and
 * only the two WITH_IMM opcodes may carry one; otherwise a staged WRITE_IMM is
 * a staged WRITE and a zero-copy one a zero-copy WRITE. */
static void test_write_imm(void)
{
	struct sn_header h = header(), got;
	sn_u8 p[SN_FRAME];
	unsigned int i;

	h.opcode = SN_WRITE_IMM; h.total = h.length = 100; h.rkey = 9;
	h.address = 0x700000000000ULL; h.imm = 0x01020304;
	memset(p + SN_HEADER, 0x5c, h.length);
	assert(!sn_encode(p, sizeof(p), &h) && !sn_decode(&got, p, SN_HEADER + h.length));
	assert(!memcmp(&got, &h, sizeof(h)) && got.imm == 0x01020304);
	assert(p[100] == 1 && p[101] == 2 && p[102] == 3 && p[103] == 4);
	for (i = 104; i < SN_HEADER; i++) {			/* still reserved */
		p[i] = 1; repair_crc(p, SN_HEADER + h.length);
		assert(sn_decode(&got, p, SN_HEADER + h.length));
		p[i] = 0; repair_crc(p, SN_HEADER + h.length);
	}
	h.imm = 0; assert(sn_header_valid(&h)); h.imm = 7;	/* 0 is a valid immediate */
	h.rkey = 0; assert(!sn_header_valid(&h)); h.rkey = 9;
	h.total = h.length = 0; assert(sn_header_valid(&h));	/* zero-length notify */
	h.total = SN_MESSAGE + 1; h.length = SN_PAYLOAD; assert(!sn_header_valid(&h));
	h = header(); h.opcode = SN_ZC_WRITE_IMM; h.total = SN_MAX_MESSAGE; h.rkey = 9;
	h.address = 0x700000000000ULL; h.imm = 0xffffffffU; h.sequence = 0;
	assert(!sn_encode(p, sizeof(p), &h) && !sn_decode(&got, p, SN_HEADER));
	assert(!memcmp(&got, &h, sizeof(h)));
	h.length = 1; assert(!sn_header_valid(&h)); h.length = 0;
	h.total = SN_MAX_MESSAGE + 1; assert(!sn_header_valid(&h)); h.total = SN_FRAME;
	h.rkey = 0; assert(!sn_header_valid(&h)); h.rkey = 9;
	/* Every other opcode must leave the immediate zero. */
	h = header(); h.imm = 1; h.total = h.length = 1; assert(!sn_header_valid(&h));
	h = header(); h.opcode = SN_WRITE; h.rkey = 9; h.imm = 1; assert(!sn_header_valid(&h));
	h = header(); h.opcode = SN_ZC_WRITE; h.rkey = 9; h.total = SN_FRAME; h.imm = 1;
	assert(!sn_header_valid(&h));
	h = header(); h.opcode = SN_ACK; h.sequence = 0; h.imm = 1; assert(!sn_header_valid(&h));
	/* A staged frame may not describe more than the staging buffers hold. */
	h = header(); h.total = SN_MESSAGE + 1; h.length = SN_PAYLOAD; assert(!sn_header_valid(&h));
	puts("ok 12 - WRITE with immediate: imm at 100..103 only on WITH_IMM opcodes; staged frames stop at SN_MESSAGE");
}
/* v3 striping: a zero-copy SEND/WRITE descriptor may carry a frame-aligned
 * split point in offset, and SN_STRIPE carries the framed part from there. */
static void test_striping(void)
{
	struct sn_header h = header(), got;
	sn_u8 p[SN_FRAME];
	unsigned int opcode;

	for (opcode = SN_ZC_SEND; opcode <= SN_ZC_WRITE_IMM; opcode++) {
		if (opcode != SN_ZC_SEND && opcode != SN_ZC_WRITE && opcode != SN_ZC_WRITE_IMM)
			continue;
		h = header(); h.opcode = opcode; h.total = 8 * SN_FRAME;
		if (opcode != SN_ZC_SEND) h.rkey = 7;
		h.offset = 4 * SN_FRAME; assert(sn_header_valid(&h));
		assert(!sn_encode(p, sizeof(p), &h) && !sn_decode(&got, p, SN_HEADER));
		assert(got.offset == 4 * SN_FRAME);
		h.offset = 4 * SN_FRAME + 1; assert(!sn_header_valid(&h));	/* not a frame boundary */
		h.offset = 8 * SN_FRAME; assert(!sn_header_valid(&h));	/* leaves no framed part */
		h.offset = 0; assert(sn_header_valid(&h));			/* not striped */
	}
	h = header(); h.opcode = SN_ZC_READ; h.total = 8 * SN_FRAME; h.rkey = 7;
	h.offset = 4 * SN_FRAME; assert(!sn_header_valid(&h));		/* READs never stripe */
	h = header(); h.opcode = SN_STRIPE; h.total = SN_MAX_MESSAGE;
	h.offset = SN_MAX_MESSAGE - 100; h.length = 100;
	memset(p + SN_HEADER, 0x3c, h.length);
	assert(!sn_encode(p, sizeof(p), &h) && !sn_decode(&got, p, SN_HEADER + h.length));
	assert(!memcmp(&got, &h, sizeof(h)));
	h.length = 0; assert(!sn_header_valid(&h)); h.length = 100;
	h.offset = 0; assert(!sn_header_valid(&h));			/* never at 0 */
	h.offset = SN_MAX_MESSAGE - 99; assert(!sn_header_valid(&h));	/* past total */
	h.offset = SN_FRAME; h.rkey = 1; assert(!sn_header_valid(&h)); h.rkey = 0;
	h.address = 1; assert(!sn_header_valid(&h)); h.address = 0;
	h.imm = 1; assert(!sn_header_valid(&h)); h.imm = 0;
	h.total = SN_MAX_MESSAGE + 1; assert(!sn_header_valid(&h));
	puts("ok 13 - striping: a frame-aligned split point on zero-copy SEND/WRITE descriptors only; SN_STRIPE from it on");
}
/* v4: attempts on every request and reply, the dead-nonce payload of a
 * superseding attempt, and the per-link incarnation handshake. */
static void test_v4(void)
{
	static const unsigned int requests[] = { SN_SEND, SN_WRITE, SN_WRITE_IMM,
		SN_READ_REPLY, SN_READ, SN_ZC_SEND, SN_ZC_WRITE, SN_ZC_WRITE_IMM,
		SN_ZC_READ, SN_STRIPE, SN_READ_PROBE };
	struct sn_header h, got;
	sn_u8 p[SN_FRAME];
	unsigned int i;

	for (i = 0; i < sizeof(requests) / sizeof(requests[0]); i++) {
		unsigned int op = requests[i];

		h = header(); h.opcode = op; h.total = 2 * SN_FRAME;
		if (sn_write_opcode(op) || op == SN_READ || op == SN_ZC_WRITE ||
		    op == SN_ZC_WRITE_IMM || op == SN_ZC_READ) h.rkey = 7;
		if (op == SN_SEND || sn_write_opcode(op) || op == SN_READ_REPLY) h.length = 100;
		if (op == SN_STRIPE) { h.offset = SN_FRAME; h.length = 100; }
		assert(sn_header_valid(&h));
		h.ack_sequence = SN_ATTEMPT_MAX; assert(sn_header_valid(&h));
		h.ack_sequence = SN_ATTEMPT_MAX + 1; assert(!sn_header_valid(&h));
		h.ack_sequence = 0; assert(!sn_header_valid(&h));
	}
	/* The dead nonce: exactly 8 bytes, only on a superseding attempt, only
	 * where no message bytes travel. */
	for (i = 0; i < sizeof(requests) / sizeof(requests[0]); i++) {
		unsigned int op = requests[i];

		if (op != SN_READ && op != SN_ZC_SEND && op != SN_ZC_WRITE &&
		    op != SN_ZC_WRITE_IMM && op != SN_ZC_READ) continue;
		h = header(); h.opcode = op; h.total = 1; h.ack_sequence = 3;
		if (op != SN_ZC_SEND) h.rkey = 7;
		h.length = SN_DEAD_NONCE_BYTES; assert(sn_header_valid(&h));	/* not bounded by total */
		sn_put64(p + SN_HEADER, 0x1122334455667788ULL);
		assert(!sn_encode(p, sizeof(p), &h) && !sn_decode(&got, p, SN_HEADER + h.length));
		assert(!memcmp(&got, &h, sizeof(h)) && sn_get64(p + SN_HEADER) == 0x1122334455667788ULL);
		h.length = SN_DEAD_NONCE_BYTES - 1; assert(!sn_header_valid(&h));
		h.length = SN_DEAD_NONCE_BYTES + 1; assert(!sn_header_valid(&h));
		h.length = SN_DEAD_NONCE_BYTES; h.ack_sequence = 1; assert(!sn_header_valid(&h));
	}
	h = header(); h.opcode = SN_ZC_READY; h.sequence = 0; h.offset = SN_ATTEMPT_MAX;
	assert(sn_header_valid(&h));
	h.offset = SN_ATTEMPT_MAX + 1; assert(!sn_header_valid(&h));
	h.offset = 0; assert(!sn_header_valid(&h));
	h = header(); h.opcode = SN_ACK; h.sequence = 0; h.status = SN_RNR;
	h.offset = 0; assert(sn_header_valid(&h));			/* a retained result */
	h.offset = SN_ATTEMPT_MAX; assert(sn_header_valid(&h));
	h.offset = SN_ATTEMPT_MAX + 1; assert(!sn_header_valid(&h));
	h = header(); h.opcode = SN_READ_ACK; h.sequence = 0; h.offset = 1; assert(!sn_header_valid(&h));
	/* SN_LINK_HELLO: token, incarnation, echoed peer incarnation, caps; nothing else. */
	h = (struct sn_header){0}; h.opcode = SN_LINK_HELLO;
	h.sequence = 0x0123456789abcdefULL; h.ack_sequence = 0xfedcba9876543210ULL;
	h.src_epoch = 11; h.total = SN_CAPS_KNOWN;
	assert(sn_header_valid(&h));					/* echo 0: peer not known yet */
	h.dst_epoch = 12; assert(sn_header_valid(&h));
	assert(!sn_encode(p, sizeof(p), &h) && !sn_decode(&got, p, SN_HEADER));
	assert(!memcmp(&got, &h, sizeof(h)));
	got = h; got.src_epoch = 0; assert(!sn_header_valid(&got));
	got = h; got.sequence = got.ack_sequence = 0; assert(!sn_header_valid(&got));
	got = h; got.sequence = 0; assert(sn_header_valid(&got));	/* either half nonzero */
	got = h; got.total = SN_CAPS_KNOWN << 1; assert(!sn_header_valid(&got));
	got = h; got.src_qpn = 1; assert(!sn_header_valid(&got));
	got = h; got.dst_generation = 1; assert(!sn_header_valid(&got));
	got = h; got.offset = 1; assert(!sn_header_valid(&got));
	got = h; got.length = 1; assert(!sn_header_valid(&got));
	got = h; got.address = 1; assert(!sn_header_valid(&got));
	got = h; got.rkey = 1; assert(!sn_header_valid(&got));
	got = h; got.status = 1; assert(!sn_header_valid(&got));
	got = h; got.imm = 1; assert(!sn_header_valid(&got));
	/* SN_LINK_DOWN: the dead pairing, the token, notice or acknowledgement. */
	h = (struct sn_header){0}; h.opcode = SN_LINK_DOWN;
	h.sequence = 5; h.src_epoch = 11; h.dst_epoch = 12;
	assert(sn_header_valid(&h));
	h.status = SN_LINK_ACKED; assert(sn_header_valid(&h));
	assert(!sn_encode(p, sizeof(p), &h) && !sn_decode(&got, p, SN_HEADER));
	assert(!memcmp(&got, &h, sizeof(h)));
	got = h; got.status = SN_LINK_ACKED + 1; assert(!sn_header_valid(&got));
	got = h; got.src_epoch = 0; assert(!sn_header_valid(&got));
	got = h; got.dst_epoch = 0; assert(!sn_header_valid(&got));
	got = h; got.sequence = 0; assert(!sn_header_valid(&got));
	got = h; got.total = 1; assert(!sn_header_valid(&got));
	got = h; got.src_qpn = 1; assert(!sn_header_valid(&got));
	puts("ok 14 - v4: attempts on requests, READY and ACK; the dead nonce only on a superseding descriptor or READ; LINK_HELLO and LINK_DOWN carry nothing QP-scoped");
}
int main(void)
{
	unsigned int id;

	puts("1..14");
	test_codec(); test_admission(); test_opcodes(); test_zc_descriptors();
	assert(sn_crc((const sn_u8 *)"123456789", 9) == 0xe3069283U);
	for (id = 0; id <= 0xffff; id++) {
		assert(sn_supported_nhi(0x1022, id) == (id == 0x158d || id == 0x158e));
		assert(sn_supported_nhi(id, 0x158e) == (id == 0x1022));
	}
	puts("ok 8 - CRC32C reference vector and exhaustive admitted PCI identity predicate");
	test_zc_read_descriptor(); test_wire_version(); test_read_probe();
	test_write_imm(); test_striping(); test_v4();
	return 0;
}
