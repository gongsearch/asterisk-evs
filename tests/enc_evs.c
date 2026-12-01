/* Encode 16 kHz mono s16le speech with the 3GPP EVS reference encoder (WB, no DTX) into frames for repack_evs,
   plain or in channel-aware mode (partial redundancy at 13.2 kbit/s), like codec_evs does. (2026-12-01)
   usage: enc_evs <rate index: 4 = 13.2, 6 = 24.4 kbit/s, ...> <channel-aware offset: 0 = off, 2, 3, 5, 7> <in.raw> <frames out>
   then:  repack_evs <frames out> 1 0 none <payload file>   (Compact payloads for sip_amr_test.py)
   cc -O2 -I/usr/include/3gpp-evs -iquote include/asterisk -o enc_evs tests/enc_evs.c -l3gpp-evs -lm   (from the repository root) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <typedef.h>
#include <cnst.h>
#include <prot.h>
#include <stat_enc.h>
#include <rom_com.h>
#include <mime.h>
#include "evs.h"

/* from codecs/codec_evs.c */
#define LOG_ERROR 0
#define ast_log(l, ...) fprintf(stderr, __VA_ARGS__)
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
		return -1; /* (codec_evs: AMR-WB IO modes, not used here) */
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

int main(int argc, char **argv)
{
	if (argc != 5) {
		fprintf(stderr, "usage: enc_evs <rate index> <ca offset 0|2|3|5|7> <in.raw> <frames out>\n");
		return 2;
	}
	const int rate = atoi(argv[1]), ca = atoi(argv[2]);
	FILE *in = fopen(argv[3], "rb"), *o = fopen(argv[4], "wb");
	if (!in || !o) return 2;
	Encoder_State *st = calloc(1, sizeof(*st));
	static Indice ind[MAX_NUM_INDICES];
	st->ind_list = ind;
	st->input_Fs = 16000;
	st->Opt_DTX_ON = 0;
	st->var_SID_rate_flag = 1;
	st->Opt_AMR_WB = 0;
	st->Opt_RF_ON = ca > 0;
	st->rf_fec_offset = ca > 0 ? ca : 0;
	st->rf_fec_indicator = 1; /* HI */
	st->Opt_SC_VBR = 0;
	st->max_bwidth = WB;
	st->total_brate = PRIMARYmode2rate[ca > 0 ? PRIMARY_13200 : rate];
	st->codec_mode = select_mode(0, st->Opt_RF_ON, st->total_brate);
	st->last_codec_mode = st->codec_mode;
	init_encoder(st);
	short pcm[320];
	int n = 0;
	while (fread(pcm, 2, 320, in) == 320) {
		struct evs_frame f;
		Word16 bits; (void) bits;
		memset(&f, 0, sizeof(f));
		evs_enc(st, pcm, 320);
		f.ft = rate2EVSmode(st->nb_bits_tot * 50);
		f.bits = st->nb_bits_tot;
		f.q = 1;
		indices_to_serial(st, f.data, &bits);
		reset_indices_enc(st);
		fwrite(&f, sizeof(f), 1, o);
		n++;
	}
	destroy_encoder(st);
	fclose(o);
	printf("%d frames, %.1f kbit/s%s\n", n, st->total_brate / 1000.0, ca > 0 ? " channel-aware" : "");
	return 0;
}
