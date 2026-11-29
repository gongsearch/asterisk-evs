/* Tests of include/asterisk/evs.h against the depacker of the 3GPP EVS reference implementation
   (lib_dec/evs_rtp_payload.c, TS 26.443 16.3.0), 2026-11-29.
   cc -fsanitize=address,undefined test_evs.c -I<dir of evs.h> -I/usr/include/3gpp-evs -l3gpp-evs -lm */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <typedef.h>
#include <cnst.h>
#include <prot.h>
#include <evs_rtp_payload.h>
#include "evs.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; if (fails < 40) { printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static void rnd_frame(struct evs_frame *f, int amrwb, int ft)
{
	f->amrwb = amrwb; f->ft = ft; f->q = 1;
	f->bits = evs_frame_bits(amrwb, ft);
	memset(f->data, 0, sizeof(f->data));
	for (int i = 0; i < (f->bits + 7) / 8; i++) f->data[i] = rand();
	if (f->bits & 7) f->data[f->bits / 8] &= (unsigned char) (0xff00 >> (f->bits & 7));
	if (!amrwb && ft == 0) f->data[0] &= 0x7f; /* A.2.1.3: d(0) of Primary 2.8 is always 0 */
	if (amrwb && ft == 9) f->data[4] |= 0x08; /* SID: STI = 1 (SID_UPDATE) */
}

/* compare a frame with what the RI depacker returns for frameIndex */
static void ri_check(const unsigned char *pl, size_t len, int hf_only, int idx, const struct evs_frame *f, const char *what)
{
	bool io, follow, q; uint16_t ft, nbits; unsigned char ribuf[400] = {0}, *ptr = ribuf; /* RI writes Compact AMR-WB IO here */
	unsigned char copy[2048]; memcpy(copy, pl, len);
	bool ok = evsPayload_unpackFrame(hf_only, (const char *) copy, len, idx, &io, &follow, &ft, &q, &ptr, &nbits);
	CHECK(ok, "%s: RI depacker failed (frame %d)", what, idx);
	if (!ok) return;
	CHECK(io == f->amrwb && ft == f->ft && q == (f->amrwb ? f->q : 1), "%s: frame %d type io=%d/%d ft=%u/%d q=%d", what, idx, io, f->amrwb, ft, f->ft, q);
	/* RI counts AMR-WB IO SID as 35 bits (STI + CMI follow in the same 5 bytes) */
	unsigned int expect = (f->amrwb && f->ft == 9) ? 35 : f->bits;
	CHECK(nbits == expect, "%s: frame %d bits %u/%u", what, idx, nbits, expect);
	unsigned int cmpbits = (f->amrwb && f->ft == 9) ? 40 : f->bits;
	int same = 1;
	for (unsigned int k = 0; k < cmpbits && same; k++) same = evs_getbit(ptr, k) == evs_getbit(f->data, k);
	CHECK(same, "%s: frame %d data differs", what, idx);
}

static int same(const struct evs_frame *a, const struct evs_frame *b)
{
	return a->amrwb == b->amrwb && a->ft == b->ft && a->q == b->q && a->bits == b->bits && !memcmp(a->data, b->data, (a->bits + 7) / 8);
}

int main(void)
{
	srand(4711);
	struct { int io, ft; } types[] = {
		{0,0},{0,1},{0,2},{0,3},{0,4},{0,5},{0,6},{0,7},{0,8},{0,9},{0,10},{0,11},{0,12},
		{1,0},{1,1},{1,2},{1,3},{1,4},{1,5},{1,6},{1,7},{1,8},{1,9},
	};
	const int nt = sizeof(types) / sizeof(types[0]);
	const unsigned char cmrs[] = { EVS_CMR_NONE, 0x80 | 0x10 | 8, 0x80 | 0x10 | 3, 0x80 | 0x20 | 5, 0x80 | 0x30 | 6 };

	for (int rep = 0; rep < 20; rep++)
	for (int t = 0; t < nt; t++)
	for (unsigned ci = 0; ci < sizeof(cmrs); ci++) {
		struct evs_frame f, o[EVS_MAX_FRAMES]; unsigned char pl[2048], cmr; char what[96];
		rnd_frame(&f, types[t].io, types[t].ft);
		if (rep == 1 && f.amrwb) f.q = 0; /* damaged AMR-WB IO frame: never Compact */
		for (int mode = 0; mode < 3; mode++) { /* 0: default (Compact allowed), 1: hf-only=1, 2: canonical */
			size_t len = evs_pack(pl, sizeof(pl), mode == 2, mode == 1, cmrs[ci], &f, 1);
			snprintf(what, sizeof(what), "io=%d ft=%d cmr=%02x mode=%d", f.amrwb, f.ft, cmrs[ci], mode);
			CHECK(len > 0, "%s: pack failed", what);
			if (!len) continue;
			int hf = mode != 0;
			/* size collision avoidance: a default-mode Header-Full payload never has a protected size,
			   except the 56-bit AMR-WB IO SID with CMR byte (A.2.1.3) */
			unsigned int a, b;
			int compact = !hf && evs_compact_size(len, &a, &b) && !(len == 7 && (pl[0] & 0x80));
			if (!hf && compact) {
				int expect_compact = (!f.amrwb && cmrs[ci] == EVS_CMR_NONE) ||
					(f.amrwb && f.ft <= 8 && f.q && evs_cmr_byte_to_3(cmrs[ci]) >= 0);
				CHECK(expect_compact, "%s: Compact used where not allowed", what);
			}
			if (!hf && !compact) {
				int expect_compact = (!f.amrwb && cmrs[ci] == EVS_CMR_NONE) ||
					(f.amrwb && f.ft <= 8 && f.q && evs_cmr_byte_to_3(cmrs[ci]) >= 0);
				CHECK(!expect_compact, "%s: Header-Full used where Compact is required", what);
			}
			ri_check(pl, len, hf, 0, &f, what);
			int n = evs_unpack(pl, len, hf, &cmr, o, EVS_MAX_FRAMES);
			CHECK(n == 1 && same(&o[0], &f), "%s: own unpack differs (n=%d)", what, n);
			/* CMR: Compact Primary carries none; Compact AMR-WB IO the 3-bit CMR; Header-Full the byte
			   (AMR-WB IO in Header-Full always has a CMR byte, NO_REQ if nothing is requested) */
			CHECK(n != 1 || cmr == cmrs[ci], "%s: CMR %02x/%02x", what, cmr, cmrs[ci]);
			for (size_t tr = 0; tr < len; tr++) {
				int m = evs_unpack(pl, tr, hf, &cmr, o, EVS_MAX_FRAMES);
				/* a truncated payload may hit another protected size and parse as Compact: only check HF-only */
				if (hf) CHECK(m < 0, "%s: truncated %zu/%zu accepted", what, tr, len);
			}
		}
	}
	/* multi-frame Header-Full (incl. NO_DATA / SPEECH_LOST entries), default and hf-only, CMR yes/no */
	for (int rep = 0; rep < 3000; rep++) {
		int n = 2 + rand() % 5; struct evs_frame f[8], o[EVS_MAX_FRAMES]; unsigned char pl[4096], cmr;
		for (int i = 0; i < n; i++) {
			int t = rand() % (nt + 2);
			if (t < nt) rnd_frame(&f[i], types[t].io, types[t].ft);
			else { memset(&f[i], 0, sizeof(f[i])); f[i].ft = t == nt ? EVS_FT_NO_DATA : EVS_FT_SPEECH_LOST; f[i].q = 1; }
		}
		unsigned char c = cmrs[rand() % sizeof(cmrs)];
		for (int hf = 0; hf < 2; hf++) {
			size_t len = evs_pack(pl, sizeof(pl), 0, hf, c, f, n);
			CHECK(len > 0, "multi pack");
			unsigned int a, b;
			if (!hf) CHECK(!evs_compact_size(len, &a, &b) || (len == 7 && (pl[0] & 0x80)), "multi: protected size %zu", len);
			for (int i = 0; i < n; i++) if (f[i].bits) ri_check(pl, len, hf, i, &f[i], "multi");
			int m = evs_unpack(pl, len, hf, &cmr, o, EVS_MAX_FRAMES);
			CHECK(m == n, "multi unpack %d/%d", m, n);
			for (int i = 0; i < n && i < m; i++) CHECK(same(&o[i], &f[i]), "multi frame %d differs", i);
			if (hf) for (size_t tr = 0; tr + 1 < len; tr++) {
				/* only truncations that cut into a frame must fail (padding may be cut off) */
				size_t need = (c != EVS_CMR_NONE || 0) ? 1 : 0; int any_io = 0;
				for (int i = 0; i < n; i++) { need += 1 + (f[i].bits + 7) / 8; any_io |= f[i].amrwb; }
				if (any_io && c == EVS_CMR_NONE) need++;
				if (tr < need) CHECK(evs_unpack(pl, tr, 1, &cmr, o, EVS_MAX_FRAMES) < 0, "multi truncated %zu/%zu", tr, need);
			}
		}
	}
	/* 3-bit CMR mapping (Table A.2) */
	for (unsigned c3 = 0; c3 < 8; c3++) CHECK(evs_cmr_byte_to_3(evs_cmr3_to_byte(c3)) == (int) c3, "cmr3 %u", c3);
	CHECK(evs_cmr_byte_to_3(0x80 | 0x10 | 3) < 0 && evs_cmr_byte_to_3(0x80 | 0x10 | 6) < 0, "14.25/19.85 not in 3-bit CMR");
	/* malformed: second CMR byte, reserved FT, endless ToC */
	{ unsigned char pl[64], cmr; struct evs_frame o[EVS_MAX_FRAMES];
	  pl[0] = 0xff; pl[1] = 0xff; CHECK(evs_unpack(pl, 9, 1, &cmr, o, EVS_MAX_FRAMES) < 0, "second CMR accepted");
	  pl[0] = 13; CHECK(evs_unpack(pl, 9, 1, &cmr, o, EVS_MAX_FRAMES) < 0, "reserved FT accepted");
	  memset(pl, 0x4f, sizeof(pl)); CHECK(evs_unpack(pl, 64, 1, &cmr, o, EVS_MAX_FRAMES) < 0, "endless ToC accepted"); }
	printf("%s (%d checks, %d failures)\n", fails ? "FAILED" : "all tests passed", checks, fails);
	return fails != 0;
}
