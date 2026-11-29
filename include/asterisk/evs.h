#ifndef _AST_FORMAT_EVS_H_
#define _AST_FORMAT_EVS_H_

struct evs_attr {
	/* EVS modes
	 * -1 primary mode; not included in SDP because default
	 *  0 primary mode; always included in SDP
	 *  1 AMR-WB IO mode */
	int evs_mode_switch;
	/* Formats
	 * -1 Header-Full and Compact; not included in SDP because default
	 *  0 Header-Full and Compact; always included in SDP
	 *  1 Header-Full only */
	int hf_only;
	/* Discontinuous Transmission
	 *  0 disabled
	 *  1 might happen; always included in SDP
	 *  2 might happen; not included in SDP because default */
	unsigned int dtx;
	/*  Asterisk as DTX sender
	 *  0 receiver told sender (Asterisk) not to do DTX
	 *  1 receiver allows DTX */
	unsigned int dtx_send;
	/*  Asterisk as DTX receiver
	 *  0 not able to handle DTX
	 *  1 wants to do DTX
	 *  2 wants to do DTX; not included in SDP because default */
	unsigned int dtx_recv;
	int max_red;
	/* Change-Mode Request
	 * -1 limited to AMR-WB
	 *  0 unlimited, might be present; always included in SDP
	 *  1 unlimited, present always */
	int cmr;
	unsigned int cmr_included;
	/* Bit-rates and Bandwitdhs
	 * the general flag "br" stores, whether "br" was sent in SDP
	 * same for send and recv; bit 0 stores, whether it was in SDP
	 * the remaining bit indicate the acceptable bit-rates/bandwidths */
	unsigned int br;
	unsigned int br_send:13;
	unsigned int br_recv:13;
	unsigned int bw;
	unsigned int bw_send:5;
	unsigned int bw_recv:5;
	/* Channels
	 * 0; mono channel; not included in SDP because default
	 * 1; mono channel; always included in SDP
	 * n(umber) of channels, like stereo and so on */
	unsigned int ch_send;
	unsigned int ch_recv;
	/* Aware of underlying RTP channel characteristics (RTCP)
	 * -2 not at start; not included in SDP because default
	 * -1 not aware, no link to RTCP
	 *  0 not at start
	 *  n partial redundancy */
	int ch_aw_send;
	int ch_aw_recv;
	unsigned int mode_set:9;
	unsigned int mode_change_period;
	unsigned int mode_change_neighbor;
	/* internal variables for transcoding module */
	unsigned char mode_current; /* see evs_clone for default */
};


/*
 * RTP payload format of 3GPP EVS (TS 26.445 Annex A), 2026-11-29.
 *
 * Inside Asterisk, every EVS frame carries the payload in one canonical form: Header-Full,
 * optional CMR byte, ToC, frames in time order, no padding for size collision avoidance.
 * res_rtp_asterisk converts from/to the format of each call leg (Compact or Header-Full,
 * hf-only, collision padding); codec_evs and the sample counting in main/codec_builtin.c
 * only see the canonical form.
 */

#include <stddef.h>
#include <string.h>

#define EVS_MAX_FRAMES 16
#define EVS_CMR_NONE 0xff     /* no CMR byte (H=1, T=111, D=1111 = NO_REQ) */
#define EVS_FT_SPEECH_LOST 14
#define EVS_FT_NO_DATA 15

/* one frame: EVS mode bit (AMR-WB IO), Q bit (AMR-WB IO only; 1 for EVS Primary), frame type,
 * bits as on the wire in Header-Full format (Primary: encoder order; AMR-WB IO: d(0).. sorted) */
struct evs_frame {
	unsigned char amrwb;
	unsigned char q;
	unsigned char ft;
	unsigned short bits;
	unsigned char data[320];
};

/* bits per frame type (Tables A.4, A.5); -1: for future use (payload invalid) */
static inline int evs_frame_bits(int amrwb, unsigned int ft)
{
	static const short primary[16] = { 56, 144, 160, 192, 264, 328, 488, 640, 960, 1280, 1920, 2560, 48, -1, 0, 0 };
	static const short io[16] = { 132, 177, 253, 285, 317, 365, 397, 461, 477, 40, -1, -1, -1, -1, 0, 0 };

	return (amrwb ? io : primary)[ft & 0x0f];
}

static inline unsigned int evs_getbit(const unsigned char *p, size_t pos)
{
	return (p[pos >> 3] >> (7 - (pos & 7))) & 1;
}

static inline void evs_setbit(unsigned char *p, size_t pos, unsigned int v)
{
	if (v) {
		p[pos >> 3] |= 0x80 >> (pos & 7);
	} else {
		p[pos >> 3] &= ~(0x80 >> (pos & 7));
	}
}

/*
 * Compact format (A.2.1): the payload size identifies the frame. Returns 1 and fills
 * amrwb/ft if size (in bytes) is a protected size (the 56-bit special case is checked by the caller).
 */
static inline int evs_compact_size(size_t len, unsigned int *amrwb, unsigned int *ft)
{
	static const struct { unsigned short bits; unsigned char amrwb, ft; } t[] = {
		{ 48, 0, 12 }, { 56, 0, 0 }, { 136, 1, 0 }, { 144, 0, 1 }, { 160, 0, 2 }, { 184, 1, 1 },
		{ 192, 0, 3 }, { 256, 1, 2 }, { 264, 0, 4 }, { 288, 1, 3 }, { 320, 1, 4 }, { 328, 0, 5 },
		{ 368, 1, 5 }, { 400, 1, 6 }, { 464, 1, 7 }, { 480, 1, 8 }, { 488, 0, 6 }, { 640, 0, 7 },
		{ 960, 0, 8 }, { 1280, 0, 9 }, { 1920, 0, 10 }, { 2560, 0, 11 },
	};
	unsigned int i;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		if (t[i].bits == len * 8) {
			*amrwb = t[i].amrwb;
			*ft = t[i].ft;
			return 1;
		}
	}
	return 0;
}

/* 3-bit CMR of the Compact AMR-WB IO format (Table A.2) <-> CMR byte (T=001) */
static inline unsigned char evs_cmr3_to_byte(unsigned int c)
{
	static const unsigned char mode[7] = { 0, 1, 2, 4, 5, 7, 8 };

	return c >= 7 ? EVS_CMR_NONE : (0x80 | 0x10 | mode[c]);
}

static inline int evs_cmr_byte_to_3(unsigned char cmr)
{
	static const signed char c[16] = { 0, 1, 2, -1, 3, 4, -1, 5, 6, -1, -1, -1, -1, -1, -1, -1 };

	if (cmr == EVS_CMR_NONE) {
		return 7;
	}
	return (cmr & 0x70) == 0x10 ? c[cmr & 0x0f] : -1; /* -1: not representable */
}

static inline int evs_unpack_hf(const unsigned char *p, size_t len, unsigned char *cmr, struct evs_frame *fr, int max)
{
	size_t pos = 0;
	int n = 0, i, follow;

	*cmr = EVS_CMR_NONE;
	if (len < 1) {
		return -1;
	}
	if (p[0] & 0x80) {
		*cmr = p[0];
		pos = 1;
	}
	do {
		int bits;

		if (n >= max || pos >= len || (p[pos] & 0x80)) {
			return -1; /* too many frames, truncated, or a second CMR byte */
		}
		follow = (p[pos] >> 6) & 1;
		fr[n].amrwb = (p[pos] >> 5) & 1;
		fr[n].q = fr[n].amrwb ? (p[pos] >> 4) & 1 : 1;
		fr[n].ft = p[pos] & 0x0f;
		pos++;
		if ((bits = evs_frame_bits(fr[n].amrwb, fr[n].ft)) < 0) {
			return -1;
		}
		fr[n++].bits = bits;
	} while (follow);
	for (i = 0; i < n; i++) {
		const size_t bytes = (fr[i].bits + 7) / 8;

		if (pos + bytes > len) {
			return -1;
		}
		memcpy(fr[i].data, p + pos, bytes);
		if (fr[i].bits & 7) {
			fr[i].data[bytes - 1] &= (unsigned char) (0xff00 >> (fr[i].bits & 7));
		}
		pos += bytes;
	}
	return n; /* anything after the frames is padding */
}

/*
 * Unpack an RTP payload. hf_only: 1 if the session uses only Header-Full (then no size detection).
 * Returns the number of frames or -1 if malformed/truncated.
 */
static inline int evs_unpack(const unsigned char *p, size_t len, int hf_only, unsigned char *cmr,
	struct evs_frame *fr, int max)
{
	unsigned int amrwb, ft;

	if (!p || max < 1 || max > EVS_MAX_FRAMES) {
		return -1;
	}
	if (hf_only != 1 && evs_compact_size(len, &amrwb, &ft) && !(len == 7 && (p[0] & 0x80))) {
		const unsigned int bits = evs_frame_bits(amrwb, ft);

		*cmr = EVS_CMR_NONE;
		fr[0].amrwb = amrwb;
		fr[0].q = 1;
		fr[0].ft = ft;
		fr[0].bits = bits;
		memset(fr[0].data, 0, sizeof(fr[0].data));
		if (!amrwb) { /* A.2.1.1: the frame as produced by the encoder */
			memcpy(fr[0].data, p, len);
		} else { /* A.2.1.2: 3-bit CMR, d(1)..d(K-1), d(0), zero padding */
			unsigned int k;

			*cmr = evs_cmr3_to_byte(p[0] >> 5);
			for (k = 1; k < bits; k++) {
				evs_setbit(fr[0].data, k, evs_getbit(p, 3 + k - 1));
			}
			evs_setbit(fr[0].data, 0, evs_getbit(p, 3 + bits - 1));
		}
		return 1;
	}
	return evs_unpack_hf(p, len, cmr, fr, max);
}

/*
 * Pack frames into an RTP payload. canonical: Header-Full without collision padding (the form
 * inside Asterisk). Otherwise hf_only=1: Header-Full; else Compact if allowed (A.2.3.1), or
 * Header-Full with collision padding. Returns the length, or 0 if it does not fit.
 */
static inline size_t evs_pack(unsigned char *out, size_t outlen, int canonical, int hf_only, unsigned char cmr,
	const struct evs_frame *fr, int n)
{
	unsigned int amrwb, ft;
	size_t pos = 0;
	int i, any_io = 0;

	if (n < 1 || n > EVS_MAX_FRAMES) {
		return 0;
	}
	if (!canonical && hf_only != 1 && n == 1) {
		if (!fr[0].amrwb && cmr == EVS_CMR_NONE && fr[0].ft <= 12) {
			const size_t bytes = fr[0].bits / 8; /* Primary frames are octet-aligned */

			if (bytes > outlen) {
				return 0;
			}
			memcpy(out, fr[0].data, bytes);
			return bytes;
		}
		if (fr[0].amrwb && fr[0].ft <= 8 && fr[0].q && evs_cmr_byte_to_3(cmr) >= 0) {
			const size_t bytes = (3 + fr[0].bits + 7) / 8;
			unsigned int k;

			if (bytes > outlen) {
				return 0;
			}
			memset(out, 0, bytes);
			out[0] = evs_cmr_byte_to_3(cmr) << 5;
			for (k = 1; k < fr[0].bits; k++) {
				evs_setbit(out, 3 + k - 1, evs_getbit(fr[0].data, k));
			}
			evs_setbit(out, 3 + fr[0].bits - 1, evs_getbit(fr[0].data, 0));
			return bytes;
		}
	}
	/* Header-Full */
	for (i = 0; i < n; i++) {
		any_io |= fr[i].amrwb;
	}
	/* A.2.2.1.1: the CMR byte is present for AMR-WB IO frames (NO_REQ = 0xff if nothing is requested) */
	if (cmr != EVS_CMR_NONE || any_io) {
		if (pos >= outlen) {
			return 0;
		}
		out[pos++] = cmr;
	}
	for (i = 0; i < n; i++) {
		if (pos >= outlen) {
			return 0;
		}
		out[pos++] = (i < n - 1 ? 0x40 : 0) | (fr[i].amrwb << 5) | ((fr[i].amrwb ? fr[i].q : 0) << 4) | (fr[i].ft & 0x0f);
	}
	for (i = 0; i < n; i++) {
		const size_t bytes = (fr[i].bits + 7) / 8;

		if (pos + bytes > outlen) {
			return 0;
		}
		memcpy(out + pos, fr[i].data, bytes);
		pos += bytes;
	}
	/* A.2.2.1.4.2: avoid the protected Compact sizes (not for hf-only=1; 56-bit AMR-WB IO SID allowed) */
	if (!canonical && hf_only != 1) {
		while (evs_compact_size(pos, &amrwb, &ft) && !(pos == 7 && (out[0] & 0x80) && n == 1 && fr[0].amrwb && fr[0].ft == 9)) {
			if (pos >= outlen) {
				return 0;
			}
			out[pos++] = 0;
		}
	}
	return pos;
}

#endif /* _AST_FORMAT_EVS_H */
