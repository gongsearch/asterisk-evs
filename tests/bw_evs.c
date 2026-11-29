/* Bandwidth of EVS RTP payloads: decode with the 3GPP reference decoder at 48 kHz and report
   (1) the coded audio bandwidth per frame (decoder state bwidth: NB/WB/SWB/FB) and
   (2) the share of signal energy in 0-4, 4-8, 8-16 and 16-24 kHz (frames with speech only).
   usage: bw_evs <payload file: uint16 len, uint32 idx, payload ...>   (2026-11-29) */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <typedef.h>
#include <cnst.h>
#include <prot.h>
#include <stat_dec.h>
#include "evs.h"

int main(int argc, char **argv)
{
	FILE *in = fopen(argv[1], "rb");
	if (!in) { printf("no file\n"); return 2; }
	Decoder_State *st = calloc(1, sizeof(*st));
	st->output_Fs = 48000; st->bitstreamformat = VOIP_RTPDUMP; st->amrwb_rfc4867_flag = 0; st->sdp_hf_only = 1;
	init_decoder(st); st->codec_mode = 0;
	static const char *bwn[4] = { "NB", "WB", "SWB", "FB" };
	int bw[4] = {0}, frames = 0, pk = 0, rate[16] = {0}, io = 0, sid = 0;
	double band[4] = {0}; int speech = 0;
	unsigned char h[6], pl[2048]; float out[L_FRAME48k]; short pcm[960];
	static double cs[480][960], sn[480][960]; static int init = 0;
	if (!init) { for (int k = 0; k < 480; k++) for (int n = 0; n < 960; n++) { cs[k][n] = cos(2 * M_PI * k * n / 960.0); sn[k][n] = sin(2 * M_PI * k * n / 960.0); } init = 1; }
	while (fread(h, 1, 6, in) == 6) {
		size_t len = h[0] << 8 | h[1]; if (fread(pl, 1, len, in) != len) break;
		struct evs_frame fr[EVS_MAX_FRAMES]; unsigned char cmr;
		int n = evs_unpack(pl, len, 0, &cmr, fr, EVS_MAX_FRAMES); pk++;
		for (int i = 0; i < n; i++) {
			if (!fr[i].bits) continue;
			int nb = (fr[i].amrwb && fr[i].ft == 9) ? 35 : fr[i].bits;
			if (st->codec_mode == 0) { st->ini_frame = 0; st->prev_use_partial_copy = 0; init_decoder(st); }
			read_indices_from_djb(st, fr[i].data, nb, fr[i].amrwb, fr[i].ft, fr[i].q, 0, 0);
			if (st->codec_mode == MODE1) { if (st->Opt_AMR_WB) amr_wb_dec(st, out); else evs_dec(st, out, FRAMEMODE_NORMAL); }
			else evs_dec(st, out, st->bfi == 0 ? FRAMEMODE_NORMAL : st->bfi == 2 ? FRAMEMODE_FUTURE : FRAMEMODE_MISSING);
			syn_output(out, 960, pcm);
			if (st->ini_frame < MAX_FRAME_COUNTER) st->ini_frame++;
			frames++;
			if (fr[i].amrwb) io++;
			if ((!fr[i].amrwb && fr[i].ft == 12) || (fr[i].amrwb && fr[i].ft == 9)) { sid++; continue; }
			rate[fr[i].ft & 15]++;
			if (!fr[i].amrwb && st->bwidth >= 0 && st->bwidth < 4) bw[st->bwidth]++;
			double e = 0; for (int k = 0; k < 960; k++) e += (double) pcm[k] * pcm[k];
			if (sqrt(e / 960) < 300) continue; /* speech frames only for the spectrum */
			speech++;
			for (int k = 1; k < 480; k++) { /* bins of 50 Hz */
				double re = 0, im = 0;
				for (int t = 0; t < 960; t++) { re += pcm[t] * cs[k][t]; im += pcm[t] * sn[k][t]; }
				double p = re * re + im * im; int f = k * 50;
				band[f < 4000 ? 0 : f < 8000 ? 1 : f < 16000 ? 2 : 3] += p;
			}
		}
	}
	double tot = band[0] + band[1] + band[2] + band[3];
	printf("%d packets, %d frames (%d SID, %d AMR-WB IO)\n  coded bandwidth (EVS Primary speech frames):", pk, frames, sid, io);
	for (int b = 0; b < 4; b++) if (bw[b]) printf(" %s=%d", bwn[b], bw[b]);
	printf("\n  frame types:"); for (int r = 0; r < 16; r++) if (rate[r]) printf(" FT%d=%d", r, rate[r]);
	printf("\n  energy of %d speech frames: 0-4 kHz %.1f%%, 4-8 kHz %.2f%%, 8-16 kHz %.3f%%, 16-24 kHz %.4f%%\n", speech,
		tot ? 100 * band[0] / tot : 0, tot ? 100 * band[1] / tot : 0, tot ? 100 * band[2] / tot : 0, tot ? 100 * band[3] / tot : 0);
	return 0;
}
