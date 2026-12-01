/*** MODULEINFO
	<depend>evs</depend>
	<use type="external">amr_wb_encoder</use>
***/

#include "asterisk.h"

#include <math.h>                       /* for log10, floor */

#include "asterisk/astobj2.h"           /* for ao2_ref */
#include "asterisk/codec.h"             /* for AST_MEDIA_TYPE_AUDIO */
#include "asterisk/frame.h"             /* for ast_frame, etc */
#include "asterisk/linkedlists.h"       /* for AST_LIST_NEXT, etc */
#include "asterisk/logger.h"            /* for ast_log, ast_debug, etc */
#include "asterisk/module.h"
#include "asterisk/translate.h"         /* for ast_trans_pvt, etc */
#include "asterisk/channel.h"           /* for ast_channel_writetrans, iterators */
#include "asterisk/cli.h"               /* for ast_cli_entry (evs show) */
#include "asterisk/lock.h"              /* for ast_mutex_t, ast_cond_t */
#include "asterisk/rtp_engine.h"        /* for ast_rtp_instance_get_stats */
#include "asterisk/utils.h"             /* for ast_pthread_create_background */

#include "asterisk/evs.h"               /* for evs_attr */

#undef NO_DATA                          /* already defined in <netdb.h> */
#include <3gpp-evs/cnst.h>              /* for MAX_BITS_PER_FRAME, etc */
#include <3gpp-evs/prot.h>              /* for amr_wb_enc, etc */
#include <3gpp-evs/stat_com.h>          /* for FRAMEMODE_NORMAL */
#include <3gpp-evs/typedef.h>           /* for UWord8, UWord16, Word16 */
#include <3gpp-evs/mime.h>              /* for AMRWB_IOmode2rate, etc */
/* mime.h must come last because typedef.h (Word16, Word32) missing */

#define BUFFER_SAMPLES (16 * L_FRAME48k) /* 2026-11-29: 16 frames at 48 kHz (was 5760 = 6 frames) */
#define BUFFER_BYTES   (MAX_BITS_PER_FRAME + 7) / 8
#define EVS_MAX_CONCEAL 5 /* lost frames (100 ms) we conceal at most per gap */

/* 2026-12-01: statistics since the module was loaded, for "evs show" (like "opus show") */
static struct evs_usage {
	int decoders;            /* decoders in use (encoders: tune_encoders) */
	int lost_concealed;      /* lost frames concealed by the decoder (sequence gaps, frames marked lost) */
	int partial_copies;      /* lost frames decoded from a partial copy (channel-aware mode of the peer) */
	int jb_frames;           /* empty frames of a jitter buffer: comfort noise or concealment */
	int malformed;           /* malformed RTP payloads (treated as lost) */
	int peer_requests;       /* mode changes the peer requested (CMR) for our encoder */
	int ca_on;               /* our encoder switched to channel-aware mode (the peer reports loss) */
	int cmr_ca;              /* our CMR asked the peer for channel-aware mode (we see loss) */
	int implausible;         /* loss windows ignored as implausible (broken receiver report, sequence jump) */
} usage;
#define EVS_RF_SLOTS 32   /* look-ahead buffer of the channel-aware mode (frames) */
#define	EVS_SAMPLES    320

/* Sample frame data */
#include "asterisk/slin.h"
#include "ex_evs.h"

/*
 * 2026-11-29: EVS AMR-WB IO <-> AMR-WB without transcoding (TS 26.445 A.2.4). Optional: only built
 * together with asterisk-amr (include/asterisk/amr.h, codecs/ex_amr.h, the amrwb format) and the
 * VisualOn AMR-WB encoder; without them codec_evs has the EVS <-> slin translators only.
 */
#if defined(HAVE_AMR_WB_ENCODER) && __has_include("asterisk/amr.h") && __has_include("ex_amr.h")
#define EVS_WITH_AMRWB 1
#include <vo-amrwbenc/enc_if.h>         /* for E_IF_encode (only for EVS Primary frames) */
#include "asterisk/amr.h"               /* canonical AMR-WB payload */
#include "ex_amr.h"                     /* amrwb_sample */
static struct ast_frame *(*const evs_unused_amr_sample)(void) __attribute__((unused)) = amr_sample; /* ex_amr.h has both samples */
#endif

struct evs_coder_pvt {
	Encoder_State *encoder;
	Decoder_State *decoder;
	short buf[BUFFER_SAMPLES];
	float con[L_FRAME48k]; /* 2026-11-29: one decoded frame at up to 48 kHz (was BUFFER_BYTES = 320) */
	unsigned char fra[BUFFER_BYTES];
	Indice ind_list[MAX_NUM_INDICES];
	/* decoder only (2026-11-29): loss/redundancy tracking */
	int have_seq;
	unsigned short last_seq;
	int last_nframes;
	int have_ts;
	long next_ts; /* ms, timestamp of the next frame we expect */
	unsigned int bad_packets;
	int plc_frames; /* frames concealed for empty (interpolated) frames since the last packet */
	/* 2026-11-29: channel-aware mode (partial redundancy): decode with a look-ahead of the
	 * largest partial copy offset, so a lost frame can be decoded from its partial copy */
	int rf_mode;
	int rf_delay;                        /* frames held back (2, 3, 5 or 7) */
	long rf_out_ts;                      /* ms, next frame to decode */
	unsigned short rf_last_seq;
	int rf_have_seq;
	unsigned char rf_present[EVS_RF_SLOTS];
	long rf_slot_ts[EVS_RF_SLOTS];
	struct evs_frame rf_slot[EVS_RF_SLOTS];
	/* 2026-11-30: loss adaptation (tuner thread, under the channel lock) */
	int auto_ca;                /* encoder: channel-aware mode on, because the peer reports loss (RTCP) */
	int io_mode;                /* encoder: AMR-WB IO mode in use (-1: none yet), see evs_allowed_mode() */
	unsigned int io_frames;
	unsigned char cmr_req;      /* encoder: CMR byte content (T+D bits) we send, EVS_CMR_NONE = none */
	int cmr_ca;                 /* encoder: our CMR asks the peer for channel-aware mode (we see loss) */
	int cmr_release;            /* encoder: packets that still carry the request back to rx_mode */
	unsigned char rx_mode;      /* decoder: T+D code of the last received non-CA EVS Primary frame */
	int have_stats;
	unsigned int tx_count, tx_ploss, rx_count, rx_ploss;
	double tx_loss, rx_loss;    /* percent, smoothed */
};

static int tune_encoders; /* encoders in use (only then the thread looks at the channels) */
static Word16 rate2AMRWB_IOmode(Word32 rate);
static Word16 rate2EVSmode(Word32 rate);
static short select_mode(short Opt_AMR_WB, short Opt_RF_ON, long total_brate);
static int select_bit_rate(int bit_rate, int max_bandwidth);

static Word16 rate2AMRWB_IOmode(Word32 rate)
{
	switch (rate) {
	/* EVS AMR-WB IO modes */
	case SID_1k75:
		return AMRWB_IO_SID;
	case ACELP_6k60:
		return AMRWB_IO_6600;
	case ACELP_8k85:
		return AMRWB_IO_8850;
	case ACELP_12k65:
		return AMRWB_IO_1265;
	case ACELP_14k25:
		return AMRWB_IO_1425;
	case ACELP_15k85:
		return AMRWB_IO_1585;
	case ACELP_18k25:
		return AMRWB_IO_1825;
	case ACELP_19k85:
		return AMRWB_IO_1985;
	case ACELP_23k05:
		return AMRWB_IO_2305;
	case ACELP_23k85:
		return AMRWB_IO_2385;
	default:
		return -1;
	}
}

static Word16 rate2EVSmode(Word32 rate)
{
	switch (rate) {
	/* EVS Primary modes */
	case FRAME_NO_DATA :
		return NO_DATA;
	case SID_2k40:
		return PRIMARY_SID;
	case PPP_NELP_2k80:
		return PRIMARY_2800;
	case ACELP_7k20:
		return PRIMARY_7200;
	case ACELP_8k00:
		return PRIMARY_8000;
	case ACELP_9k60:
		return PRIMARY_9600;
	case ACELP_13k20:
		return PRIMARY_13200;
	case ACELP_16k40:
		return PRIMARY_16400;
	case ACELP_24k40:
		return PRIMARY_24400;
	case ACELP_32k:
		return PRIMARY_32000;
	case ACELP_48k:
		return PRIMARY_48000;
	case ACELP_64k:
		return PRIMARY_64000;
	case HQ_96k:
		return PRIMARY_96000;
	case HQ_128k:
		return PRIMARY_128000;
	default:
		return rate2AMRWB_IOmode(rate);
	}
}

/* Copy & Paste from lib_enc/io_enc.c:io_ini_enc */
static short select_mode(short Opt_AMR_WB, short Opt_RF_ON, long total_brate)
{
	if (Opt_AMR_WB) {
		return MODE1;
	}

	switch (total_brate) {
	case 2800:
		return MODE1;
	case 7200:
		return MODE1;
	case 8000:
		return MODE1;
	case 9600:
		return MODE2;
	case 13200:
		if (Opt_RF_ON) {
			return MODE2;
		} else {
			return MODE1;
		}
	case 16400:
		return MODE2;
	case 24400:
		return MODE2;
	case 32000:
		return MODE1;
	case 48000:
		return MODE2;
	case 64000:
		return MODE1;
	case 96000:
		return MODE2;
	case 128000:
		return MODE2;
	}

	ast_log(LOG_ERROR, "unexpected bit-rate %ld\n", total_brate);
	return 0;
}

static int select_bit_rate(int bit_rate, int max_bandwidth)
{
	switch (max_bandwidth) {
	case NB:
		return MIN(bit_rate, PRIMARY_24400);
	default:
		return bit_rate;
	}
}

static int lintoevs_new(struct ast_trans_pvt *pvt)
{
	struct evs_coder_pvt *apvt = pvt->pvt;
	const unsigned int sample_rate = pvt->t->src_codec.sample_rate;

	struct evs_attr *attr = pvt->explicit_dst ?
		ast_format_get_attribute_data(pvt->explicit_dst) : NULL;
	/* 2026-11-29: the peer's ch-aw-recv (stored as ch_aw_send) alone decides whether we send partial
	 * redundancy (was MIN with our own receive preference, which is 0 by default -> never) */
	const int channel_aware = attr ? attr->ch_aw_send : -2;
	const unsigned int dtx_on = attr ? MIN(attr->dtx, attr->dtx_send) : 0;
	const int amr_wb = attr ? attr->evs_mode_switch : -1;
	const int max_bandwidth = attr ? /* WB matches all bit-rates */
		floor(log10(attr->bw_send) / log10(2)) - 1 : WB;
	int bit_rate_evs = attr ? /* 16.4 is available in all bandwidths */
		floor(log10(attr->br_send) / log10(2)) - 1 : PRIMARY_16400;
	int bit_rate_amr;

	/* 2026-11-30: no br in the peer's SDP (all bit-rates allowed): start with 24.4 kbit/s, as VoLTE
	 * networks do, not with the highest rate of the bandwidth (128 kbit/s); a CMR can still ask for more */
	if (attr && (attr->br_send & 0x1ffe) == 0x1ffe && !(attr->br_send & 0x0001)) {
		bit_rate_evs = MIN(bit_rate_evs, PRIMARY_24400);
	}

	apvt->encoder = ast_malloc(sizeof(*apvt->encoder));
	if (NULL == apvt->encoder) {
		ast_log(LOG_ERROR, "Error creating the 3GPP EVS encoder\n");
		return -1;
	}

	if (attr && 0 < attr->mode_set) {
		bit_rate_amr = floor(log10(attr->mode_set) / log10(2));
	} else {
		bit_rate_amr = AMRWB_IO_2385;
	}

	apvt->cmr_req = EVS_CMR_NONE;
	apvt->io_mode = -1;
	apvt->encoder->ind_list = apvt->ind_list;
	apvt->encoder->input_Fs = sample_rate;
	/* Value range:  0..2, see res/res_format_attr_evs.c */
	apvt->encoder->Opt_DTX_ON = (0 < dtx_on);
	apvt->encoder->var_SID_rate_flag = 1; /* Automatic interval */
	/* Value range: -1..1, see res/res_format_attr_evs.c */
	apvt->encoder->Opt_AMR_WB = (0 < amr_wb);
	/* Value range: -2..7, see res/res_format_attr_evs.c */
	apvt->encoder->Opt_RF_ON = (0 < channel_aware);
	if (apvt->encoder->Opt_RF_ON) {
		/* EVS library crashed with higher values */
		apvt->encoder->rf_fec_offset = MIN(channel_aware, MAX_RF_FEC_OFFSET);
	} else {
		/* Must be set although it should follow Opt_RF_ON */
		apvt->encoder->rf_fec_offset = 0;
	}
	apvt->encoder->rf_fec_indicator = 1; /* Frame-erasure-rate indicator = HI */

	/* Variable bit-rate (SC-VBR) requires DTX according to the 3GPP EVS
	 * library "lib_enc/io_enc.c:io_ini_enc" cases:
	 * 1) st->Opt_SC_VBR && !st->Opt_DTX_ON
	 * 2) st->total_brate == ACELP_5k90 */
	apvt->encoder->Opt_SC_VBR = (0 == bit_rate_evs);
	if (sample_rate <= 8000 || max_bandwidth == NB) {
		apvt->encoder->max_bwidth = NB;
	} else if (sample_rate <= 16000 || max_bandwidth == WB || apvt->encoder->Opt_SC_VBR) {
		apvt->encoder->max_bwidth = WB;
	} else if (sample_rate <= 32000 || max_bandwidth == SWB) {
		apvt->encoder->max_bwidth = SWB;
	} else {
		apvt->encoder->max_bwidth = FB;
	}
	if (apvt->encoder->Opt_AMR_WB) {
		apvt->encoder->total_brate = AMRWB_IOmode2rate[bit_rate_amr];
	} else if (apvt->encoder->Opt_SC_VBR) {
		apvt->encoder->total_brate = PRIMARYmode2rate[PRIMARY_7200];
	} else {
		bit_rate_evs = select_bit_rate(bit_rate_evs, apvt->encoder->max_bwidth);
		apvt->encoder->total_brate = PRIMARYmode2rate[bit_rate_evs];
	}
	apvt->encoder->codec_mode = select_mode(apvt->encoder->Opt_AMR_WB,
		apvt->encoder->Opt_RF_ON, apvt->encoder->total_brate);
	apvt->encoder->last_codec_mode = apvt->encoder->codec_mode;

	/* After setting the above parameters (some set other parameters) */
	init_encoder(apvt->encoder);
	ast_debug(1, "EVS encoder: channel_aware=%d Opt_RF_ON=%d rf_fec_offset=%d max_bwidth=%d total_brate=%ld codec_mode=%d\n",
		channel_aware, apvt->encoder->Opt_RF_ON, apvt->encoder->rf_fec_offset, apvt->encoder->max_bwidth,
		(long) apvt->encoder->total_brate, apvt->encoder->codec_mode);

	if (attr) {
		/* 2026-11-29: CA offset code (Table A.3, D bits): 0..3 = offset 2, 3, 5, 7; +4 = HI */
		const int ca_code = (apvt->encoder->rf_fec_offset <= 2 ? 0 : apvt->encoder->rf_fec_offset <= 3 ? 1
			: apvt->encoder->rf_fec_offset <= 5 ? 2 : 3) | (apvt->encoder->rf_fec_indicator ? 4 : 0);

		if (apvt->encoder->Opt_AMR_WB) {
			attr->mode_current = 0x10 + bit_rate_amr;
		} else if (apvt->encoder->Opt_RF_ON) {
			/* 2026-11-29: keep the channel-aware mode in frameout (was reset to plain WB/SWB) */
			attr->mode_current = (apvt->encoder->max_bwidth >= SWB ? 0x60 : 0x50) + ca_code;
		} else if (apvt->encoder->max_bwidth ==  NB) {
			attr->mode_current = 0x00 + bit_rate_evs;
		} else if (apvt->encoder->max_bwidth ==  WB) {
			attr->mode_current = 0x20 + bit_rate_evs;
		} else if (apvt->encoder->max_bwidth == SWB) {
			attr->mode_current = 0x30 + bit_rate_evs;
		} else { /* FB */
			attr->mode_current = 0x40 + bit_rate_evs;
		}
	}

	ast_atomic_fetchadd_int(&tune_encoders, +1);
	ast_debug(3, "Created encoder (3GPP EVS) with sample rate %d\n", sample_rate);
	return 0;
}

static int evstolin_new(struct ast_trans_pvt *pvt)
{
	struct evs_coder_pvt *apvt = pvt->pvt;
	const unsigned int sample_rate = pvt->t->dst_codec.sample_rate;

	apvt->decoder = ast_calloc(1, sizeof(*apvt->decoder));
	if (NULL == apvt->decoder) {
		ast_log(LOG_ERROR, "Error creating the 3GPP EVS decoder\n");
		return -1;
	}

	/* 2026-11-29: like the receiver of the reference implementation (lib_dec/EvsRXlib.c, 16.3.0):
	 * frames as on the wire (A.2.2.1.3), decoder initialised with the first received frame */
	apvt->decoder->output_Fs = sample_rate;
	apvt->decoder->bitstreamformat = VOIP_RTPDUMP;
	apvt->decoder->amrwb_rfc4867_flag = 0;
	apvt->decoder->sdp_hf_only = 1; /* canonical form inside Asterisk */
	init_decoder(apvt->decoder);
	apvt->decoder->codec_mode = 0;
	apvt->have_seq = 0;
	apvt->last_nframes = 1;
	apvt->have_ts = 0;
	apvt->bad_packets = 0;
	apvt->rx_mode = 0xff; /* not known yet */

	ast_debug(3, "Created decoder (3GPP EVS) with sample rate %d\n", sample_rate);
	ast_atomic_fetchadd_int(&usage.decoders, +1);
	return 0;
}

static int lintoevs_framein(struct ast_trans_pvt *pvt, struct ast_frame *f)
{
	struct evs_coder_pvt *apvt = pvt->pvt;

	/* XXX We should look at how old the rest of our stream is, and if it
	 is too old, then we should overwrite it entirely, otherwise we can
	 get artifacts of earlier talk that do not belong */
	memcpy(apvt->buf + pvt->samples, f->data.ptr, f->datalen);
	pvt->samples += f->samples;

	return 0;
}

/* EVS_MODE_RULES_BEGIN (extracted by tests/test_evs_mode.sh) */
/*
 * 2026-11-30: the mode (CMR code: T and D bits, TS 26.445 Table A.3) the encoder may use, from the start
 * mode or a CMR of the peer: within the negotiated br and bw (bit masks: bit (rate index + 1), bit
 * (bandwidth + 1); no bit = no limit) and the rates a bandwidth has (NB 5.9-24.4, WB 5.9-128, SWB
 * 9.6-128, FB 16.4-128 kbit/s); channel-aware mode only with 13.2 kbit/s in WB/SWB, else plain 13.2.
 * A bandwidth or rate outside: the next lower allowed one, else the next higher. AMR-WB IO: within the
 * mode-set, a change only at every mode-change-period-th frame, with mode-change-neighbor=1 only to
 * the neighbouring mode of the set (as RFC 4867 8.1 for AMR-WB).
 */
static const int evs_rate_lo[4] = { 0, 0, 3, 5 }, evs_rate_hi[4] = { 6, 11, 11, 11 };

static int evs_rate_ok(unsigned int br, int bwi, int r)
{
	return r >= evs_rate_lo[bwi] && r <= evs_rate_hi[bwi] && (!(br & 0x1ffe) || (br & (1u << (r + 1))));
}

static int evs_bw_ok(unsigned int bw, int bwi)
{
	return !(bw & 0x1e) || (bw & (1u << (bwi + 1)));
}

static int evs_ca_ok(unsigned int br, unsigned int bw, int bwi)
{
	return (bwi == 1 || bwi == 2) && evs_bw_ok(bw, bwi) && evs_rate_ok(br, bwi, 4);
}

static unsigned char evs_allowed_mode(unsigned int br, unsigned int bw, unsigned int mode_set,
	unsigned int period, unsigned int neighbor, unsigned char mode, int *io_mode, unsigned int *io_frames)
{
	static const unsigned char bw_code[4] = { 0x00, 0x20, 0x30, 0x40 };
	int t = mode & 0x70, d = mode & 0x0f, bwi, r, m;

	if (mode > 0x7f || t == 0x70) {
		return mode; /* no request, reserved */
	}
	if (t == 0x10) { /* AMR-WB IO */
		const unsigned int set = mode_set & 0x1ff ? mode_set & 0x1ff : 0x1ff;
		int target = d > 8 ? 8 : d;

		if (!(set & (1u << target))) {
			for (m = target; m >= 0 && !(set & (1u << m)); m--) {
			}
			if (m < 0) {
				for (m = 0; m <= 8 && !(set & (1u << m)); m++) {
				}
			}
			target = m <= 8 ? m : 8;
		}
		if (*io_mode < 0) {
			*io_mode = target;
		} else if (target != *io_mode && (period <= 1 || *io_frames % period == 0)) {
			if (neighbor) {
				const int dir = target > *io_mode ? 1 : -1;

				for (m = *io_mode + dir; m >= 0 && m <= 8 && !(set & (1u << m)); m += dir) {
				}
				if (m >= 0 && m <= 8) {
					*io_mode = m;
				}
			} else {
				*io_mode = target;
			}
		}
		(*io_frames)++;
		return 0x10 | *io_mode;
	}
	*io_mode = -1;
	if (t == 0x50 || t == 0x60) {
		bwi = t == 0x50 ? 1 : 2;
		if (evs_ca_ok(br, bw, bwi)) {
			return mode;
		}
		t = bw_code[bwi]; /* plain 13.2 kbit/s instead */
		d = 4;
	}
	bwi = t == 0x00 ? 0 : t == 0x20 ? 1 : t == 0x30 ? 2 : 3;
	if (!evs_bw_ok(bw, bwi)) {
		for (m = bwi - 1; m >= 0 && !evs_bw_ok(bw, m); m--) {
		}
		if (m < 0) {
			for (m = bwi + 1; m <= 3 && !evs_bw_ok(bw, m); m++) {
			}
		}
		if (m >= 0 && m <= 3) {
			bwi = m;
		}
	}
	if (!evs_rate_ok(br, bwi, d)) {
		for (r = d - 1; r >= 0 && !evs_rate_ok(br, bwi, r); r--) {
		}
		if (r < 0) {
			for (r = d + 1; r <= 11 && !evs_rate_ok(br, bwi, r); r++) {
			}
		}
		if (r < 0 || r > 11) { /* no allowed rate in this bandwidth: its nearest valid one */
			r = d < evs_rate_lo[bwi] ? evs_rate_lo[bwi] : d > evs_rate_hi[bwi] ? evs_rate_hi[bwi] : d;
		}
		d = r;
	}
	return bw_code[bwi] | d;
}
/* EVS_MODE_RULES_END */

static struct ast_frame *lintoevs_frameout(struct ast_trans_pvt *pvt)
{
	struct evs_coder_pvt *apvt = pvt->pvt;
	const unsigned int sample_rate = pvt->t->src_codec.sample_rate;
	const unsigned int max_bandwidth = ((sample_rate / 8000) >> 1);
	const short n_samples = sample_rate / 50;
	struct ast_frame *result = NULL;
	struct ast_frame *last = NULL;
	int samples = 0; /* Output samples */

	struct evs_attr *attr = ast_format_get_attribute_data(pvt->f.subclass.format);
	/* 2026-11-30: the start mode or the peer's CMR, within the negotiated limits (evs_allowed_mode()) */
	const int mode = attr ? evs_allowed_mode(attr->br_send, attr->bw_send, attr->mode_set, attr->mode_change_period,
			attr->mode_change_neighbor, attr->mode_current, &apvt->io_mode, &apvt->io_frames) :
		((0x20 >> apvt->encoder->Opt_AMR_WB) + PRIMARY_16400); /* 0x20 is WB */
	const int cmr = attr ? attr->cmr : 0;
	/* 2026-11-30: channel-aware mode while the peer reports loss (offset 3, HI), from WB/SWB/FB - if allowed */
	const int ca_bwi = (mode & 0x70) >= 0x30 ? 2 : 1;
	const int mode_eff = apvt->auto_ca && (mode & 0x70) >= 0x20 && (mode & 0x70) <= 0x40
		&& (!attr || evs_ca_ok(attr->br_send, attr->bw_send, ca_bwi))
		? (ca_bwi == 2 ? 0x60 : 0x50) | 0x05 : mode;
	const int bandwidth = (mode_eff & 0x70);
	unsigned int bit_rate = (mode_eff & 0x0f);

	if (0x10 == bandwidth) {
		apvt->encoder->Opt_AMR_WB = 1;
		apvt->encoder->total_brate = AMRWB_IOmode2rate[bit_rate];
	} else if (mode_eff <= 0x7f) { /* 0xff = NO_REQ */
		apvt->encoder->Opt_AMR_WB = 0;
		apvt->encoder->total_brate = PRIMARYmode2rate[bit_rate];
		apvt->encoder->Opt_SC_VBR = 0;
		apvt->encoder->Opt_RF_ON = 0;
		if (0x00 == bandwidth) {
			apvt->encoder->max_bwidth = MIN(max_bandwidth,  NB);
			if (0 == bit_rate) {
				apvt->encoder->Opt_SC_VBR = 1;
				apvt->encoder->total_brate = PRIMARYmode2rate[PRIMARY_7200];
			}
		} else if (0x20 == bandwidth) {
			apvt->encoder->max_bwidth = MIN(max_bandwidth,  WB);
			if (0 == bit_rate) {
				apvt->encoder->Opt_SC_VBR = 1;
				apvt->encoder->total_brate = PRIMARYmode2rate[PRIMARY_7200];
			}
		} else if (0x30 == bandwidth) {
			apvt->encoder->max_bwidth = MIN(max_bandwidth, SWB);
		} else if (0x40 == bandwidth) {
			apvt->encoder->max_bwidth = MIN(max_bandwidth,  FB);
		} else if (0x50 == bandwidth || 0x60 == bandwidth) {
			/* channel-aware 13.2 kbit/s; D bits: offset 2/3/5/7 (bits 0-1) and HI/LO (bit 2) */
			static const short offsets[4] = { 2, 3, 5, 7 };

			apvt->encoder->Opt_RF_ON = 1;
			apvt->encoder->total_brate = PRIMARYmode2rate[PRIMARY_13200];
			apvt->encoder->max_bwidth = MIN(max_bandwidth, 0x50 == bandwidth ? WB : SWB);
			if (bit_rate <= 7) {
				apvt->encoder->rf_fec_offset = MIN(offsets[bit_rate & 3], MAX_RF_FEC_OFFSET);
				apvt->encoder->rf_fec_indicator = (bit_rate & 4) ? 1 : 0;
			}
		} /* else (0x70) is reserved; do nothing */
	}
	apvt->encoder->codec_mode = select_mode(apvt->encoder->Opt_AMR_WB,
		apvt->encoder->Opt_RF_ON, apvt->encoder->total_brate);

	while (pvt->samples >= n_samples) {
		struct ast_frame *current;
		unsigned char *out = pvt->outbuf.uc;
		const short *in = apvt->buf + samples;
		int datalen = 0;

		if (apvt->encoder->Opt_AMR_WB) {
			amr_wb_enc(apvt->encoder, in, n_samples);
		} else {
			evs_enc(apvt->encoder, in, n_samples);
		}

		samples += n_samples;
		pvt->samples -= n_samples;

		bit_rate = rate2EVSmode(apvt->encoder->nb_bits_tot * 50);
		if (bit_rate == NO_DATA) {
			continue; /* happens in case of DTX */
		} else if (bit_rate < 0) {
			ast_log(LOG_ERROR, "Error encoding the 3GPP EVS frame (code: %d)\n", apvt->encoder->nb_bits_tot);
			continue;
		}

		/* Change Mode Request (CMR); 2026-11-30: our request to the peer (channel-aware mode while
		 * we see loss, then back) - needs Header-Full, which res_rtp_asterisk keeps for a CMR */
		if (apvt->cmr_req != EVS_CMR_NONE && !apvt->encoder->Opt_AMR_WB && cmr >= 0) {
			out[0] = 0x80 | apvt->cmr_req;
			datalen = datalen + 1;
			out++;
			if (apvt->cmr_release && --apvt->cmr_release == 0) {
				apvt->cmr_req = EVS_CMR_NONE; /* the peer had time to switch back */
			}
		} else if (apvt->encoder->Opt_AMR_WB || 1 == cmr) {
			out[0] = 0x7f; /* NO_REQ = no change in mode requested */
			out[0] = out[0] | 0x80; /* Header Type identification bit */
			datalen = datalen + 1;
			out++;
		}

		/* Table of Content (ToC), see lib_com/bitstream.c:write_indices */
		out[0] = 0x00; /* Header Type identification and Followed bit */
		out[0] |= (apvt->encoder->Opt_AMR_WB << 5); /* EVS mode bit */
		out[0] |= (apvt->encoder->Opt_AMR_WB << 4); /* Quality bit */
		out[0] |= bit_rate;
		datalen = datalen + 1;
		out++;

		/* Payload: fill rest of buffer, which is going to be send via RTP */
		indices_to_serial(apvt->encoder, out, &apvt->encoder->nb_bits_tot);

		/* Convert bits into bytes, +7 is for rounding-up */
		datalen = datalen + ((apvt->encoder->nb_bits_tot + 7) / 8);
		/* out was and is still part of pvt->outbuf.uc */
		current = ast_trans_frameout(pvt, datalen, EVS_SAMPLES);

		/* Everything used, therefore reset hidden index pointers */
		reset_indices_enc(apvt->encoder);

		if (!current) {
			continue;
		} else if (last) {
			AST_LIST_NEXT(last, frame_list) = current;
		} else {
			result = current;
		}
		last = current;
	}

	/* Move the data at the end of the buffer to the front */
	if (samples) {
		memmove(apvt->buf, apvt->buf + samples, pvt->samples * 2);
	}

	return result;
}

/*
 * Decode one frame (or conceal one, frame == NULL), following lib_dec/EvsRXlib.c of the
 * reference implementation 16.3.0: read_indices_from_djb() parses the frame as on the wire
 * (AMR-WB IO bits are sorted back, SID STI/CMI read, Q=0 -> bad frame), no frame -> the RI
 * decides between concealment (SPEECH_LOST) and comfort noise (NO_DATA) from its CNG state.
 */
static void evs_decode_ex(struct ast_trans_pvt *pvt, struct evs_frame *frame, int partial, short next_coder_type)
{
	struct evs_coder_pvt *apvt = pvt->pvt;
	Decoder_State *st = apvt->decoder;
	const short n_samples = pvt->t->dst_codec.sample_rate / 50;

	if (frame && frame->bits) {
		/* AMR-WB IO SID: 35 bits, the STI bit and the 4 CMI bits follow (read by the RI) */
		const int num_bits = (frame->amrwb && frame->ft == 9) ? 35 : frame->bits;

		if (st->codec_mode != 0) {
			read_indices_from_djb(st, frame->data, num_bits, frame->amrwb, frame->ft, frame->q, partial, next_coder_type);
			if (partial) { /* like lib_dec/EvsRXlib.c */
				st->codec_mode = MODE2;
				st->use_partial_copy = 1;
			}
		} else if (!partial) { /* initialise the decoder with the first received frame */
			st->ini_frame = 0;
			st->prev_use_partial_copy = 0;
			init_decoder(st);
			read_indices_from_djb(st, frame->data, num_bits, frame->amrwb, frame->ft, frame->q, 0, 0);
		}
	} else if (st->codec_mode != 0) {
		read_indices_from_djb(st, NULL, 0, 0, 0, 0, 0, 0);
	}

	if (st->codec_mode == MODE1) {
		if (st->Opt_AMR_WB) {
			amr_wb_dec(st, apvt->con);
		} else {
			evs_dec(st, apvt->con, FRAMEMODE_NORMAL);
		}
	} else if (st->codec_mode == MODE2) {
		if (st->bfi == 0) {
			evs_dec(st, apvt->con, FRAMEMODE_NORMAL);
		} else if (st->bfi == 2) {
			evs_dec(st, apvt->con, FRAMEMODE_FUTURE);
		} else {
			evs_dec(st, apvt->con, FRAMEMODE_MISSING);
		}
	}
	if (st->codec_mode == MODE1 || st->codec_mode == MODE2) {
		syn_output(apvt->con, n_samples, pvt->outbuf.i16 + pvt->samples);
		if (st->ini_frame < MAX_FRAME_COUNTER) {
			st->ini_frame++;
		}
	} else { /* no frame received yet */
		memset(pvt->outbuf.i16 + pvt->samples, 0, n_samples * sizeof(short));
	}
	pvt->samples += n_samples;
	pvt->datalen += n_samples * 2;
}

static void evs_decode_one(struct ast_trans_pvt *pvt, struct evs_frame *frame)
{
	evs_decode_ex(pvt, frame, 0, 0);
}

/* --- channel-aware mode: look-ahead buffer (like the partial copy handling of lib_dec/jbm_jb4sb.c) */
static struct evs_frame *rf_get(struct evs_coder_pvt *apvt, long ts)
{
	const int i = (int) (((ts / 20) % EVS_RF_SLOTS + EVS_RF_SLOTS) % EVS_RF_SLOTS);

	return (apvt->rf_present[i] && apvt->rf_slot_ts[i] == ts) ? &apvt->rf_slot[i] : NULL;
}

static void rf_put(struct evs_coder_pvt *apvt, long ts, const struct evs_frame *f)
{
	const int i = (int) (((ts / 20) % EVS_RF_SLOTS + EVS_RF_SLOTS) % EVS_RF_SLOTS);

	apvt->rf_slot[i] = *f;
	apvt->rf_slot_ts[i] = ts;
	apvt->rf_present[i] = 1;
}

static void rf_drop(struct evs_coder_pvt *apvt, long ts)
{
	apvt->rf_present[(int) (((ts / 20) % EVS_RF_SLOTS + EVS_RF_SLOTS) % EVS_RF_SLOTS)] = 0;
}

/* partial copy offset of a received frame (0: none) */
static short rf_offset(struct evs_frame *f)
{
	short type = 0, offset = 0;

	if (!f || f->amrwb || f->bits != 264) { /* partial copies only at 13.2 kbit/s */
		return 0;
	}
	evs_dec_previewFrame(f->data, f->bits, &type, &offset);
	return type != RF_NO_DATA ? offset : 0;
}

/* decode all frames up to (including) ts from the look-ahead buffer */
static void rf_decode_until(struct ast_trans_pvt *pvt, long ts)
{
	struct evs_coder_pvt *apvt = pvt->pvt;
	const short n_samples = pvt->t->dst_codec.sample_rate / 50;

	while (apvt->rf_out_ts <= ts && pvt->samples + n_samples <= pvt->t->buffer_samples) {
		struct evs_frame *f = rf_get(apvt, apvt->rf_out_ts), *next = rf_get(apvt, apvt->rf_out_ts + 20);
		short nct = INACTIVE;

		if (next && next->bits && !next->amrwb) {
			get_NextCoderType(next->data, &nct);
		}
		if (f) {
			evs_decode_ex(pvt, f->bits ? f : NULL, 0, nct);
		} else {
			static const short offsets[] = { 2, 3, 5, 7 };
			struct evs_frame *pc = NULL;
			unsigned int k;

			for (k = 0; k < sizeof(offsets) / sizeof(offsets[0]) && !pc; k++) {
				struct evs_frame *g = rf_get(apvt, apvt->rf_out_ts + 20 * offsets[k]);

				if (g && rf_offset(g) == offsets[k]) {
					pc = g;
				}
			}
			if (pc) {
				evs_decode_ex(pvt, pc, 1, nct); /* lost frame from its partial copy (FRAMEMODE_FUTURE) */
				ast_atomic_fetchadd_int(&usage.partial_copies, 1);
			} else {
				evs_decode_ex(pvt, NULL, 0, 0); /* conceal / comfort noise */
				ast_atomic_fetchadd_int(&usage.lost_concealed, 1);
			}
		}
		rf_drop(apvt, apvt->rf_out_ts);
		apvt->rf_out_ts += 20;
		apvt->next_ts = apvt->rf_out_ts;
	}
}

/* channel-aware path of evstolin_framein: returns 1 if the frames were handled here */
static int rf_framein(struct ast_trans_pvt *pvt, struct ast_frame *f, struct evs_frame *fr, int n)
{
	struct evs_coder_pvt *apvt = pvt->pvt;
	const int has_ts = ast_test_flag(f, AST_FRFLAG_HAS_TIMING_INFO);
	long newest;
	int i, contiguous;

	if (!has_ts) {
		return 0;
	}
	for (i = 0; i < n; i++) {
		const short o = rf_offset(&fr[i]);

		if (o > apvt->rf_delay && o <= 7) {
			if (!apvt->rf_mode) {
				apvt->rf_mode = 1;
				apvt->rf_out_ts = f->ts + 20 * i; /* everything before was decoded already */
				ast_debug(1, "EVS decoder: channel-aware mode, look-ahead %d frames\n", o);
			}
			apvt->rf_delay = o;
		}
	}
	if (!apvt->rf_mode) {
		return 0;
	}
	contiguous = apvt->rf_have_seq && (unsigned short) (f->seqno - apvt->rf_last_seq) == 1;
	apvt->rf_last_seq = f->seqno;
	apvt->rf_have_seq = 1;
	if (f->ts < apvt->rf_out_ts - 20 * EVS_RF_SLOTS || f->ts > apvt->rf_out_ts + 20 * (EVS_RF_SLOTS + 50 * 60)) {
		apvt->rf_out_ts = f->ts; /* new stream: resync */
		memset(apvt->rf_present, 0, sizeof(apvt->rf_present));
	}
	newest = f->ts + 20 * (n - 1);
	if (contiguous && f->ts > apvt->rf_out_ts + 20 * apvt->rf_delay + 20) {
		/* end of a DTX pause (no loss): decode what is buffered, do not fill the pause */
		rf_decode_until(pvt, apvt->rf_out_ts + 20 * (EVS_RF_SLOTS - 1));
		apvt->rf_out_ts = f->ts;
	}
	for (i = 0; i < n; i++) {
		const long ts = f->ts + 20 * i;

		if (ts >= apvt->rf_out_ts) {
			rf_put(apvt, ts, &fr[i]);
		}
	}
	if (newest - apvt->rf_out_ts >= 20 * EVS_RF_SLOTS) { /* buffer full (long loss): catch up */
		rf_decode_until(pvt, newest - 20 * (EVS_RF_SLOTS - 1));
	}
	rf_decode_until(pvt, newest - 20 * apvt->rf_delay);
	return 1;
}

static int evstolin_framein(struct ast_trans_pvt *pvt, struct ast_frame *f)
{
	/* 2026-11-29: canonical Header-Full form (include/asterisk/evs.h), several frames per packet,
	 * redundancy, malformed packets, packet loss (native concealment of the EVS decoder) */
	struct evs_coder_pvt *apvt = pvt->pvt;
	const short n_samples = pvt->t->dst_codec.sample_rate / 50;
	struct evs_attr *attr = ast_format_get_attribute_data(f->subclass.format);
	const int has_ts = ast_test_flag(f, AST_FRFLAG_HAS_TIMING_INFO);
	struct evs_frame fr[EVS_MAX_FRAMES];
	unsigned char cmr = EVS_CMR_NONE;
	int n, i, lost = 0;

	if (!f->datalen || !f->data.ptr) {
		/* 2026-11-29: native PLC - an interpolated frame of the jitter buffer (JITTERBUFFER() on the
		 * channel), e.g. during DTX: the decoder produces comfort noise or conceals (RI CNG state) */
		if (apvt->rf_mode) {
			return 0; /* the look-ahead buffer conceals (or uses partial copies) itself */
		}
		if (pvt->samples + n_samples <= pvt->t->buffer_samples) {
			ast_debug(3, "EVS decoder: interpolated frame from the jitter buffer -> native PLC/CNG\n");
			evs_decode_one(pvt, NULL);
			apvt->plc_frames++;
			ast_atomic_fetchadd_int(&usage.jb_frames, 1);
			if (apvt->have_ts) {
				apvt->next_ts += 20;
			}
		}
		return 0;
	}
	n = evs_unpack(f->data.ptr, f->datalen, 1, &cmr, fr, EVS_MAX_FRAMES);
	if (n < 0) {
		ast_atomic_fetchadd_int(&usage.malformed, 1);
		if (apvt->bad_packets++ % 500 == 0) {
			ast_log(LOG_WARNING, "malformed EVS RTP payload (%d bytes), treated as lost (%u so far)\n",
				f->datalen, apvt->bad_packets);
		}
	} else if (attr && cmr != EVS_CMR_NONE && (cmr & 0x7f) != 0x7f) {
		if (attr->mode_current != (cmr & 0x7f)) {
			ast_atomic_fetchadd_int(&usage.peer_requests, 1);
		}
		attr->mode_current = cmr & 0x7f; /* change-mode request (T and D bits) for our encoder */
	}

	/* channel-aware mode (partial copies in the frames): look-ahead decoding */
	if (n > 0 && rf_framein(pvt, f, fr, n)) {
		return 0;
	}

	/* packet loss and reordering, from the RTP sequence number; only for frames from RTP
	 * (the sample frames of the translator cost calculation all carry seqno 0) */
	if (has_ts && apvt->have_seq) {
		const short d = (short) ((unsigned short) f->seqno - apvt->last_seq);

		if (d <= 0 && d > -100) {
			return 0; /* duplicate or late packet: its time has passed */
		}
		if (d > 1 && d <= 1 + EVS_MAX_CONCEAL) {
			lost = (d - 1) * apvt->last_nframes;
		}
	}
	if (has_ts) {
		apvt->have_seq = 1;
		apvt->last_seq = f->seqno;
	}
	if (n < 0) {
		lost += apvt->last_nframes;
	}
	/* frames already concealed for interpolated frames of the jitter buffer */
	lost = lost > apvt->plc_frames ? lost - apvt->plc_frames : 0;
	apvt->plc_frames = 0;
	if (n > 0 && has_ts && apvt->have_ts) {
		const long gap = (f->ts - apvt->next_ts) / 20;

		if (gap < -(EVS_MAX_FRAMES + 5) || gap > 3000) {
			apvt->have_ts = 0; /* timestamp jump (new stream): resync */
		} else if (lost > gap) {
			lost = gap > 0 ? gap : 0; /* redundant copies of the lost frames are in this packet */
		}
	}
	if (lost > EVS_MAX_CONCEAL) {
		lost = EVS_MAX_CONCEAL;
	}

	for (i = 0; i < lost; i++) {
		if (pvt->samples + n_samples > pvt->t->buffer_samples) {
			break;
		}
		evs_decode_one(pvt, NULL);
		ast_atomic_fetchadd_int(&usage.lost_concealed, 1);
		if (apvt->have_ts) {
			apvt->next_ts += 20;
		}
	}
	for (i = 0; i < n; i++) {
		const long ts = f->ts + 20 * i;

		if (has_ts && apvt->have_ts && ts < apvt->next_ts - 10) {
			continue; /* redundant copy of a frame we already decoded */
		}
		if (pvt->samples + n_samples > pvt->t->buffer_samples) {
			ast_log(LOG_WARNING, "EVS decoder: out of buffer space, %d frames dropped\n", n - i);
			break;
		}
		/* SPEECH_LOST and NO_DATA entries carry no data: the decoder decides (concealment or CNG) */
		evs_decode_one(pvt, fr[i].bits ? &fr[i] : NULL);
		if (has_ts) {
			apvt->next_ts = ts + 20;
			apvt->have_ts = 1;
		}
	}
	if (n > 0) {
		apvt->last_nframes = n;
		/* 2026-11-30: the mode the peer sends (T+D code), to ask for it again after channel-aware mode */
		if (!fr[n - 1].amrwb && fr[n - 1].bits && !rf_offset(&fr[n - 1]) && fr[n - 1].ft <= 11) {
			static const unsigned char bw_code[4] = { 0x00, 0x20, 0x30, 0x40 };

			apvt->rx_mode = bw_code[apvt->decoder->bwidth & 3] | fr[n - 1].ft;
		}
	}

	return 0;
}

static void lintoevs_destroy(struct ast_trans_pvt *pvt)
{
	struct evs_coder_pvt *apvt = pvt->pvt;

	if (NULL == apvt || NULL == apvt->encoder) {
		return;
	}

	destroy_encoder(apvt->encoder);
	ast_free(apvt->encoder);
	apvt->encoder = NULL;
	ast_atomic_fetchadd_int(&tune_encoders, -1);

	ast_debug(3, "Destroyed encoder (3GPP EVS)\n");
}

static void evstolin_destroy(struct ast_trans_pvt *pvt)
{
	struct evs_coder_pvt *apvt = pvt->pvt;

	if (NULL == apvt || NULL == apvt->decoder) {
		return;
	}

	destroy_decoder(apvt->decoder);
	ast_free(apvt->decoder);
	apvt->decoder = NULL;
	ast_atomic_fetchadd_int(&usage.decoders, -1);

	ast_debug(3, "Destroyed decoder (3GPP EVS)\n");
}

static struct ast_translator evstolin = {
	.table_cost = AST_TRANS_COST_LY_LL_ORIGSAMP,
	.name = "evstolin",
	.src_codec = {
		.name = "evs",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 16000,
	},
	.dst_codec = {
		.name = "slin",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 8000,
	},
	.format = "slin",
	.newpvt = evstolin_new,
	.framein = evstolin_framein,
	.native_plc = 1,
	.destroy = evstolin_destroy,
	.sample = evs_sample,
	.desc_size = sizeof(struct evs_coder_pvt),
	.buffer_samples = BUFFER_SAMPLES,
	.buf_size = BUFFER_SAMPLES * 2,
};

static struct ast_translator lintoevs = {
	.table_cost = AST_TRANS_COST_LL_LY_ORIGSAMP,
	.name = "lintoevs",
	.src_codec = {
		.name = "slin",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 8000,
	},
	.dst_codec = {
		.name = "evs",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 16000,
	},
	.format = "evs",
	.newpvt = lintoevs_new,
	.framein = lintoevs_framein,
	.frameout = lintoevs_frameout,
	.destroy = lintoevs_destroy,
	.sample = slin8_sample,
	.desc_size = sizeof(struct evs_coder_pvt),
	.buffer_samples = BUFFER_SAMPLES,
	.buf_size = BUFFER_SAMPLES * 2,
};

static struct ast_translator evstolin16 = {
	.table_cost = AST_TRANS_COST_LY_LL_ORIGSAMP - 1,
	.name = "evstolin16",
	.src_codec = {
		.name = "evs",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 16000,
	},
	.dst_codec = {
		.name = "slin",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 16000,
	},
	.format = "slin16",
	.newpvt = evstolin_new,
	.framein = evstolin_framein,
	.native_plc = 1,
	.destroy = evstolin_destroy,
	.sample = evs_sample,
	.desc_size = sizeof(struct evs_coder_pvt),
	.buffer_samples = BUFFER_SAMPLES,
	.buf_size = BUFFER_SAMPLES * 2,
};

static struct ast_translator lin16toevs = {
	.table_cost = AST_TRANS_COST_LL_LY_ORIGSAMP - 1,
	.name = "lin16toevs",
	.src_codec = {
		.name = "slin",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 16000,
	},
	.dst_codec = {
		.name = "evs",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 16000,
	},
	.format = "evs",
	.newpvt = lintoevs_new,
	.framein = lintoevs_framein,
	.frameout = lintoevs_frameout,
	.destroy = lintoevs_destroy,
	.sample = slin16_sample,
	.desc_size = sizeof(struct evs_coder_pvt),
	.buffer_samples = BUFFER_SAMPLES,
	.buf_size = BUFFER_SAMPLES * 2,
};

static struct ast_translator evstolin32 = {
	.table_cost = AST_TRANS_COST_LY_LL_ORIGSAMP - 2,
	.name = "evstolin32",
	.src_codec = {
		.name = "evs",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 16000,
	},
	.dst_codec = {
		.name = "slin",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 32000,
	},
	.format = "slin32",
	.newpvt = evstolin_new,
	.framein = evstolin_framein,
	.native_plc = 1,
	.destroy = evstolin_destroy,
	.sample = evs_sample,
	.desc_size = sizeof(struct evs_coder_pvt),
	.buffer_samples = BUFFER_SAMPLES,
	.buf_size = BUFFER_SAMPLES * 2,
};

static struct ast_translator lin32toevs = {
	.table_cost = AST_TRANS_COST_LL_LY_ORIGSAMP - 2,
	.name = "lin32toevs",
	.src_codec = {
		.name = "slin",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 32000,
	},
	.dst_codec = {
		.name = "evs",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 16000,
	},
	.format = "evs",
	.newpvt = lintoevs_new,
	.framein = lintoevs_framein,
	.frameout = lintoevs_frameout,
	.destroy = lintoevs_destroy,
	.desc_size = sizeof(struct evs_coder_pvt),
	.buffer_samples = BUFFER_SAMPLES,
	.buf_size = BUFFER_SAMPLES * 2,
};

static struct ast_translator evstolin48 = {
	.table_cost = AST_TRANS_COST_LY_LL_ORIGSAMP - 4,
	.name = "evstolin48",
	.src_codec = {
		.name = "evs",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 16000,
	},
	.dst_codec = {
		.name = "slin",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 48000,
	},
	.format = "slin48",
	.newpvt = evstolin_new,
	.framein = evstolin_framein,
	.native_plc = 1,
	.destroy = evstolin_destroy,
	.sample = evs_sample,
	.desc_size = sizeof(struct evs_coder_pvt),
	.buffer_samples = BUFFER_SAMPLES,
	.buf_size = BUFFER_SAMPLES * 2,
};

static struct ast_translator lin48toevs = {
	.table_cost = AST_TRANS_COST_LL_LY_ORIGSAMP - 4,
	.name = "lin48toevs",
	.src_codec = {
		.name = "slin",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 48000,
	},
	.dst_codec = {
		.name = "evs",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 16000,
	},
	.format = "evs",
	.newpvt = lintoevs_new,
	.framein = lintoevs_framein,
	.frameout = lintoevs_frameout,
	.destroy = lintoevs_destroy,
	.desc_size = sizeof(struct evs_coder_pvt),
	.buffer_samples = BUFFER_SAMPLES,
	.buf_size = BUFFER_SAMPLES * 2,
};

#ifdef EVS_WITH_AMRWB
/*
 * 2026-11-29: EVS <-> AMR-WB translators (TS 26.445 A.2.4: backward interoperability with AMR-WB).
 * EVS AMR-WB IO frames are bit-identical to AMR-WB frames (sorted d(0)..d(K-1), SID as in
 * TS 26.201), so the payload is only repacked. Towards the EVS side we request EVS AMR-WB IO
 * in the CMR byte (A.2.2.1.1: the media sender "shall use the EVS AMR-WB IO mode"); EVS Primary
 * frames that still arrive (before the peer switched) are decoded and encoded with AMR-WB.
 */
struct evsamr_pvt {
	Decoder_State *decoder;  /* EVS Primary fallback (lazy) */
	void *amrwb_enc;         /* VisualOn AMR-WB encoder (lazy) */
	float con[L_FRAME48k];
	short pcm[L_FRAME16k];
	unsigned char amr_cmr;   /* last CMR of the AMR-WB side (0..8, 15 = none) */
	unsigned int transcoded; /* EVS Primary frames transcoded */
};

static int evstoamrwb_new(struct ast_trans_pvt *pvt)
{
	struct evsamr_pvt *apvt = pvt->pvt;

	memset(apvt, 0, sizeof(*apvt));
	apvt->amr_cmr = 15;
	return 0;
}

static void evstoamrwb_destroy(struct ast_trans_pvt *pvt)
{
	struct evsamr_pvt *apvt = pvt->pvt;

	if (apvt->decoder) {
		destroy_decoder(apvt->decoder);
		ast_free(apvt->decoder);
	}
	if (apvt->amrwb_enc) {
		E_IF_exit(apvt->amrwb_enc);
	}
	if (apvt->transcoded) {
		ast_debug(1, "EVS -> AMR-WB: %u EVS Primary frames transcoded\n", apvt->transcoded);
	}
}

/* EVS Primary frame -> AMR-WB 23.85 frame (decode with the RI, encode with VisualOn) */
static int evs_primary_to_amrwb(struct evsamr_pvt *apvt, struct evs_frame *in, struct amr_frame *out)
{
	unsigned char st[1 + 61];
	Decoder_State *dst;

	if (!apvt->decoder) {
		if (!(apvt->decoder = ast_calloc(1, sizeof(*apvt->decoder)))) {
			return -1;
		}
		apvt->decoder->output_Fs = 16000;
		apvt->decoder->bitstreamformat = VOIP_RTPDUMP;
		apvt->decoder->amrwb_rfc4867_flag = 0;
		apvt->decoder->sdp_hf_only = 1;
		init_decoder(apvt->decoder);
		apvt->decoder->codec_mode = 0;
	}
	if (!apvt->amrwb_enc && !(apvt->amrwb_enc = E_IF_init())) {
		return -1;
	}
	dst = apvt->decoder;
	if (dst->codec_mode == 0) {
		dst->ini_frame = 0;
		dst->prev_use_partial_copy = 0;
		init_decoder(dst);
	}
	read_indices_from_djb(dst, in->data, in->bits, 0, in->ft, 1, 0, 0);
	if (dst->codec_mode == MODE1) {
		evs_dec(dst, apvt->con, FRAMEMODE_NORMAL);
	} else {
		evs_dec(dst, apvt->con, dst->bfi ? FRAMEMODE_MISSING : FRAMEMODE_NORMAL);
	}
	syn_output(apvt->con, L_FRAME16k, apvt->pcm);
	if (dst->ini_frame < MAX_FRAME_COUNTER) {
		dst->ini_frame++;
	}
	if (E_IF_encode(apvt->amrwb_enc, 8, apvt->pcm, st, 0) <= 0) {
		return -1;
	}
	apvt->transcoded++;
	return amr_frame_from_storage(1, st, out);
}

static int evstoamrwb_framein(struct ast_trans_pvt *pvt, struct ast_frame *f)
{
	struct evsamr_pvt *apvt = pvt->pvt;
	struct evs_frame in[EVS_MAX_FRAMES];
	struct amr_frame out[AMR_MAX_FRAMES];
	const struct amr_cfg canonical = { 0, };
	unsigned char cmr = EVS_CMR_NONE;
	int n, i, m = 0;
	size_t len;

	if (!f->datalen || !f->data.ptr) {
		return 0;
	}
	n = evs_unpack(f->data.ptr, f->datalen, 1, &cmr, in, EVS_MAX_FRAMES);
	if (n < 0) {
		return 0; /* malformed: the AMR-WB receiver sees a gap */
	}
	if (cmr != EVS_CMR_NONE && (cmr & 0x70) == 0x10 && (cmr & 0x0f) <= 8) {
		apvt->amr_cmr = cmr & 0x0f; /* EVS AMR-WB IO request = AMR-WB CMR */
	}
	for (i = 0; i < n && m < AMR_MAX_FRAMES; i++) {
		memset(&out[m], 0, sizeof(out[m]));
		if (in[i].amrwb || !in[i].bits) {
			/* AMR-WB IO frame, or SPEECH_LOST / NO_DATA: same frame types in AMR-WB */
			out[m].ft = in[i].ft;
			out[m].q = in[i].q;
			out[m].bits = in[i].bits;
			memcpy(out[m].data, in[i].data, (in[i].bits + 7) / 8);
		} else if (evs_primary_to_amrwb(apvt, &in[i], &out[m])) {
			out[m].ft = AMR_FT_SPEECH_LOST;
			out[m].q = 1;
			out[m].bits = 0;
		}
		m++;
	}
	len = amr_pack(pvt->outbuf.uc + pvt->datalen, pvt->t->buf_size - pvt->datalen, 1, &canonical,
		apvt->amr_cmr, 0, 0, out, m);
	if (!len) {
		return 0;
	}
	pvt->datalen += len;
	pvt->samples += 320 * m;
	return 0;
}

static int amrwbtoevs_new(struct ast_trans_pvt *pvt)
{
	return 0;
}

static int amrwbtoevs_framein(struct ast_trans_pvt *pvt, struct ast_frame *f)
{
	struct amr_frame in[AMR_MAX_FRAMES];
	struct evs_frame out[EVS_MAX_FRAMES];
	const struct amr_cfg canonical = { 0, };
	unsigned int cmr = 15, ill, ilp;
	int n, i;
	size_t len;

	if (!f->datalen || !f->data.ptr) {
		return 0;
	}
	n = amr_unpack(f->data.ptr, f->datalen, 1, &canonical, &cmr, &ill, &ilp, in, AMR_MAX_FRAMES);
	if (n < 0) {
		return 0;
	}
	for (i = 0; i < n; i++) {
		memset(&out[i], 0, sizeof(out[i]));
		out[i].amrwb = 1;
		out[i].ft = in[i].ft;
		out[i].q = in[i].q;
		out[i].bits = in[i].bits;
		memcpy(out[i].data, in[i].data, (in[i].bits + 7) / 8);
	}
	/* ask the EVS peer for EVS AMR-WB IO (the mode the AMR-WB side requested, else 23.85) */
	len = evs_pack(pvt->outbuf.uc + pvt->datalen, pvt->t->buf_size - pvt->datalen, 1, 1,
		0x80 | 0x10 | (cmr <= 8 ? cmr : 8), out, n);
	if (!len) {
		return 0;
	}
	pvt->datalen += len;
	pvt->samples += 320 * n;
	return 0;
}

static struct ast_translator evstoamrwb = {
	.table_cost = AST_TRANS_COST_LY_LY_ORIGSAMP - 100,
	.name = "evstoamrwb",
	.src_codec = {
		.name = "evs",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 16000,
	},
	.dst_codec = {
		.name = "amrwb",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 16000,
	},
	.format = "amrwb",
	.newpvt = evstoamrwb_new,
	.framein = evstoamrwb_framein,
	.destroy = evstoamrwb_destroy,
	.sample = evs_sample,
	.desc_size = sizeof(struct evsamr_pvt),
	.buffer_samples = BUFFER_SAMPLES,
	.buf_size = 4096,
};

static struct ast_translator amrwbtoevs = {
	.table_cost = AST_TRANS_COST_LY_LY_ORIGSAMP - 100,
	.name = "amrwbtoevs",
	.src_codec = {
		.name = "amrwb",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 16000,
	},
	.dst_codec = {
		.name = "evs",
		.type = AST_MEDIA_TYPE_AUDIO,
		.sample_rate = 16000,
	},
	.format = "evs",
	.newpvt = amrwbtoevs_new,
	.framein = amrwbtoevs_framein,
	.sample = amrwb_sample,
	.desc_size = 1,
	.buffer_samples = BUFFER_SAMPLES,
	.buf_size = 4096,
};
#endif /* EVS_WITH_AMRWB */

/*
 * 2026-11-30: loss adaptation. Every 2 s, for each channel with our EVS encoder in its write path:
 * - the peer reports loss of our stream via RTCP (txploss/txcount, 10 s windows): our encoder switches
 *   to channel-aware mode (partial redundancy, 13.2 kbit/s, offset 3, HI) from EVS_CA_ON percent on,
 *   back from EVS_CA_OFF on - unless the peer said ch-aw-recv=-1;
 * - we see loss of the peer's stream (rxploss/rxcount): our CMR asks the peer for channel-aware mode
 *   (TS 26.114 adaptation; Header-Full packets), and for the mode it sent before when the loss is
 *   gone - unless the peer does not take CMR (cmr=-1) or we said ch-aw-recv=-1.
 * Under the channel lock, like ast_write()/ast_read() which run the translators.
 */
#define EVS_TUNE_MS     2000
#define EVS_TUNE_WINDOW 5      /* polls per window (10 s): RTCP reports arrive every ~5 s */
/* 2026-12-01: channel-aware mode (ours and the CMR asking the peer for it) switched off - measured with ViSQOL
 * (German speech, random loss 0-20 %), 13.2 kbit/s channel-aware is worse than plain 24.4 kbit/s at every loss
 * rate (MOS 3.80/3.63/3.53/3.12 vs 4.48/4.20/4.09/3.39 at 0/5/10/20 %), and 24.4 with redundancy (res_rtp_asterisk,
 * from 3 % reported loss) is better still (4.48/4.47/4.41/4.26). EVS_AUTO_CA 1 brings it back (e.g. for tests
 * with bursty radio loss). */
#define EVS_AUTO_CA     0
#define EVS_CA_ON       5.0    /* percent loss */
#define EVS_CA_OFF      2.0
#define EVS_CMR_RELEASE 100    /* packets that carry the request back to the old mode */

static pthread_t tune_thread_id = AST_PTHREADT_NULL;
AST_MUTEX_DEFINE_STATIC(tune_lock);
static ast_cond_t tune_cond;
static int tune_stop;

/*
 * Loss in percent of one window, or -1 if implausible (2026-12-01): sent (tx) - the peer cannot lose more
 * packets than we sent; seen once from a VoLTE network: +41279 lost in one receiver report, then 0 %.
 * Received (rx) - more packets lost plus received than 20 ms packets fit into the window twice
 * (a sequence number jump). Such a window is ignored and the previous loss kept.
 */
#define EVS_WINDOW_PKTS (EVS_TUNE_WINDOW * EVS_TUNE_MS / 20)
static double loss_window(unsigned int count, unsigned int last_count, unsigned int lost, unsigned int last_lost, int tx)
{
	const unsigned int n = count - last_count;
	const int l = (int) (lost - last_lost);

	if (l > 0 && (tx ? (unsigned int) l > n : n + l > 2 * EVS_WINDOW_PKTS)) {
		return -1.0;
	}
	return n && l > 0 ? 100.0 * l / (n + l) : 0.0;
}

static void evs_tune_channel(struct ast_channel *chan)
{
	struct ast_trans_pvt *p, *enc_pvt = NULL;
	struct evs_coder_pvt *enc = NULL, *dec = NULL;
	struct ast_rtp_glue *glue;
	struct ast_rtp_instance *rtp = NULL;
	struct ast_rtp_instance_stats stats;
	struct evs_attr *attr;

	ast_channel_lock(chan);
	for (p = ast_channel_writetrans(chan); p; p = p->next) {
		if (p->t && p->t->newpvt == lintoevs_new) {
			enc_pvt = p;
			enc = p->pvt;
		}
	}
	for (p = ast_channel_readtrans(chan); p; p = p->next) {
		if (p->t && p->t->newpvt == evstolin_new) {
			dec = p->pvt;
		}
	}
	if (!enc || !enc->encoder) {
		goto done;
	}
	glue = ast_rtp_instance_get_glue(ast_channel_tech(chan)->type);
	if (glue && glue->get_rtp_info) {
		glue->get_rtp_info(chan, &rtp);
	}
	memset(&stats, 0, sizeof(stats));
	if (!rtp || ast_rtp_instance_get_stats(rtp, &stats, AST_RTP_INSTANCE_STAT_ALL)) {
		goto done;
	}
	if (!enc->have_stats) {
		enc->have_stats = 1;
	} else if (++enc->have_stats > EVS_TUNE_WINDOW) {
		const int first = enc->tx_count == 0 && enc->rx_count == 0;
		const double tx = loss_window(stats.txcount, enc->tx_count, stats.txploss, enc->tx_ploss, 1);
		const double rx = loss_window(stats.rxcount, enc->rx_count, stats.rxploss, enc->rx_ploss, 0);

		if (tx < 0 || rx < 0) {
			ast_atomic_fetchadd_int(&usage.implausible, 1);
			ast_debug(1, "EVS %s: implausible loss window (%s), ignored\n", ast_channel_name(chan),
				tx < 0 ? "sent: more lost than sent" : "received: sequence jump");
		}
		if (tx >= 0) {
			enc->tx_loss = first ? tx : (enc->tx_loss + tx) / 2;
		}
		if (rx >= 0) {
			enc->rx_loss = first ? rx : (enc->rx_loss + rx) / 2;
		}
		enc->have_stats = 1;
		attr = ast_format_get_attribute_data(enc_pvt->f.subclass.format);
		if (!attr && enc_pvt->explicit_dst) {
			attr = ast_format_get_attribute_data(enc_pvt->explicit_dst);
		}

		/* our encoder: channel-aware mode while the peer reports loss */
		if (EVS_AUTO_CA && !enc->auto_ca && enc->tx_loss >= EVS_CA_ON && (!attr || attr->ch_aw_send != -1)
			&& !enc->encoder->Opt_AMR_WB) {
			enc->auto_ca = 1;
			ast_atomic_fetchadd_int(&usage.ca_on, 1);
			ast_log(LOG_NOTICE, "EVS %s: peer reports %.1f%% loss -> channel-aware mode\n", ast_channel_name(chan), enc->tx_loss);
		} else if (enc->auto_ca && enc->tx_loss <= EVS_CA_OFF) {
			enc->auto_ca = 0;
			ast_log(LOG_NOTICE, "EVS %s: peer reports %.1f%% loss -> channel-aware mode off\n", ast_channel_name(chan), enc->tx_loss);
		}

		/* the peer's encoder: ask for channel-aware mode (CMR) while we see loss */
		if (!attr || (attr->cmr >= 0 && attr->ch_aw_recv != -1)) {
			const unsigned char rx_mode = dec ? dec->rx_mode : 0xff; /* no decoder: nobody reads the audio */

			if (EVS_AUTO_CA && !enc->cmr_ca && enc->rx_loss >= EVS_CA_ON) {
				const int swb = rx_mode != 0xff && (rx_mode & 0x70) >= 0x30;

				enc->cmr_ca = 1;
				ast_atomic_fetchadd_int(&usage.cmr_ca, 1);
				enc->cmr_release = 0;
				enc->cmr_req = (swb ? 0x60 : 0x50) | 0x05; /* CA, offset 3, HI */
				ast_log(LOG_NOTICE, "EVS %s: %.1f%% loss received -> CMR asks the peer for channel-aware mode\n",
					ast_channel_name(chan), enc->rx_loss);
			} else if (enc->cmr_ca && enc->rx_loss <= EVS_CA_OFF) {
				enc->cmr_ca = 0;
				if (rx_mode != 0xff) {
					enc->cmr_req = rx_mode;
					enc->cmr_release = EVS_CMR_RELEASE;
				} else {
					enc->cmr_req = EVS_CMR_NONE;
				}
				ast_log(LOG_NOTICE, "EVS %s: %.1f%% loss received -> CMR asks the peer for its mode again\n",
					ast_channel_name(chan), enc->rx_loss);
			}
		}
	} else {
		goto done; /* within the window: keep the counters of its start */
	}
	enc->tx_count = stats.txcount;
	enc->tx_ploss = stats.txploss;
	enc->rx_count = stats.rxcount;
	enc->rx_ploss = stats.rxploss;
done:
	ao2_cleanup(rtp);
	ast_channel_unlock(chan);
}

static void *evs_tune_thread(void *data)
{
	ast_mutex_lock(&tune_lock);
	while (!tune_stop) {
		struct timeval tv = ast_tvadd(ast_tvnow(), ast_samp2tv(EVS_TUNE_MS, 1000));
		struct timespec ts = { .tv_sec = tv.tv_sec, .tv_nsec = tv.tv_usec * 1000 };

		ast_cond_timedwait(&tune_cond, &tune_lock, &ts);
		if (tune_stop) {
			break;
		}
		if (tune_encoders > 0) {
			struct ast_channel_iterator *it;
			struct ast_channel *chan;

			ast_mutex_unlock(&tune_lock);
			if ((it = ast_channel_iterator_all_new())) {
				while ((chan = ast_channel_iterator_next(it))) {
					evs_tune_channel(chan);
					ast_channel_unref(chan);
				}
				ast_channel_iterator_destroy(it);
			}
			ast_mutex_lock(&tune_lock);
		}
	}
	ast_mutex_unlock(&tune_lock);
	return NULL;
}

static char *handle_cli_evs_show(struct ast_cli_entry *e, int cmd, struct ast_cli_args *a)
{
	struct evs_usage u;

	switch (cmd) {
	case CLI_INIT:
		e->command = "evs show";
		e->usage =
			"Usage: evs show\n"
			"       Displays EVS encoder/decoder utilization and what the loss handling did since the module was loaded.\n";
		return NULL;
	case CLI_GENERATE:
		return NULL;
	}
	if (a->argc != 2) {
		return CLI_SHOWUSAGE;
	}
	u = usage;
	ast_cli(a->fd, "%d/%d encoders/decoders are in use.\n", tune_encoders, u.decoders);
	ast_cli(a->fd, "Lost frames:        %d concealed, %d decoded from partial copies (channel-aware mode of the peer)\n",
		u.lost_concealed, u.partial_copies);
	ast_cli(a->fd, "Jitter buffer:      %d empty frames filled (comfort noise in DTX pauses or concealment)\n", u.jb_frames);
	ast_cli(a->fd, "Malformed packets:  %d (treated as lost)\n", u.malformed);
	ast_cli(a->fd, "Our encoder:        %d mode requests (CMR) of the peer followed, channel-aware mode %d times on (the peer reports loss)\n",
		u.peer_requests, u.ca_on);
	ast_cli(a->fd, "The peer's encoder: asked %d times for channel-aware mode (we see loss)\n", u.cmr_ca);
	ast_cli(a->fd, "Loss windows:       %d ignored as implausible (broken receiver report, sequence jump)\n", u.implausible);
	ast_cli(a->fd, "Redundancy:         switched by res_rtp_asterisk, see the NOTICE \"EVS: peer reports ... redundancy on/off\"\n");
	return CLI_SUCCESS;
}

static struct ast_cli_entry cli[] = {
	AST_CLI_DEFINE(handle_cli_evs_show, "Display EVS codec utilization and loss handling."),
};

static int unload_module(void)
{
	int res;

	ast_cli_unregister_multiple(cli, ARRAY_LEN(cli));

	res = ast_unregister_translator(&evstolin);
	res |= ast_unregister_translator(&lintoevs);
	res |= ast_unregister_translator(&evstolin16);
	res |= ast_unregister_translator(&lin16toevs);
	res |= ast_unregister_translator(&evstolin32);
	res |= ast_unregister_translator(&lin32toevs);
	res |= ast_unregister_translator(&evstolin48);
	res |= ast_unregister_translator(&lin48toevs);
#ifdef EVS_WITH_AMRWB
	res |= ast_unregister_translator(&evstoamrwb);
	res |= ast_unregister_translator(&amrwbtoevs);
#endif

	if (tune_thread_id != AST_PTHREADT_NULL) {
		ast_mutex_lock(&tune_lock);
		tune_stop = 1;
		ast_cond_signal(&tune_cond);
		ast_mutex_unlock(&tune_lock);
		pthread_join(tune_thread_id, NULL);
		tune_thread_id = AST_PTHREADT_NULL;
		ast_cond_destroy(&tune_cond);
	}
	return res;
}

static int load_module(void)
{
	int res;

	/* 2026-11-29: the sample counting (several frames per payload) is in main/codec_builtin.c now */
	res = ast_register_translator(&evstolin);
	res |= ast_register_translator(&lintoevs);
	res |= ast_register_translator(&evstolin16);
	res |= ast_register_translator(&lin16toevs);
	res |= ast_register_translator(&evstolin32);
	res |= ast_register_translator(&lin32toevs);
	res |= ast_register_translator(&evstolin48);
	res |= ast_register_translator(&lin48toevs);
#ifdef EVS_WITH_AMRWB
	res |= ast_register_translator(&evstoamrwb);
	res |= ast_register_translator(&amrwbtoevs);
#endif

	if (res) {
		unload_module();
		return AST_MODULE_LOAD_DECLINE;
	}
	ast_cli_register_multiple(cli, ARRAY_LEN(cli));
	tune_stop = 0;
	ast_cond_init(&tune_cond, NULL);
	if (ast_pthread_create_background(&tune_thread_id, NULL, evs_tune_thread, NULL)) {
		ast_log(LOG_WARNING, "EVS: no thread for the loss adaptation\n");
		tune_thread_id = AST_PTHREADT_NULL;
		ast_cond_destroy(&tune_cond);
	}

	return AST_MODULE_LOAD_SUCCESS;
}

AST_MODULE_INFO_STANDARD(ASTERISK_GPL_KEY, "3GPP EVS Coder/Decoder");
