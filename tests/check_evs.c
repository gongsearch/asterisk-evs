/* Check EVS RTP payloads (file from sip_amr_test.py recv:): unpack with the leg's format handling,
   count Compact/Header-Full, decode with the 3GPP reference decoder (like lib_dec/EvsRXlib.c),
   level and 1 kHz share; optionally write the frames for repack_evs.
   usage: check_evs <hf_only 0|1> <payload file> [<frames out>]   (2026-11-29) */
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
	int hf_only = atoi(argv[1]);
	FILE *in = fopen(argv[2], "rb"), *fo = argc > 3 ? fopen(argv[3], "wb") : NULL;
	if (!in) { printf("no file\n"); return 2; }
	Decoder_State *st = calloc(1, sizeof(*st));
	st->output_Fs = 16000; st->bitstreamformat = VOIP_RTPDUMP; st->amrwb_rfc4867_flag = 0; st->sdp_hf_only = 1;
	init_decoder(st); st->codec_mode = 0;
	unsigned char h[6], pl[2048]; float out[L_FRAME48k]; short pcm[320];
	int pk = 0, bad = 0, compact = 0, frames = 0, types[2][16] = {{0}}, rf[8] = {0};
	double e = 0, g = 0; long ns = 0;
	while (fread(h, 1, 6, in) == 6) {
		size_t len = h[0] << 8 | h[1];
		if (fread(pl, 1, len, in) != len) break;
		struct evs_frame fr[EVS_MAX_FRAMES]; unsigned char cmr; unsigned a, b;
		int n = evs_unpack(pl, len, hf_only, &cmr, fr, EVS_MAX_FRAMES); pk++;
		if (n < 0) { bad++; continue; }
		if (!hf_only && evs_compact_size(len, &a, &b) && !(len == 7 && (pl[0] & 0x80))) compact++;
		for (int i = 0; i < n; i++) {
			frames++; types[fr[i].amrwb][fr[i].ft]++;
			if (!fr[i].amrwb && fr[i].bits == 264) { short t = 0, o = 0; evs_dec_previewFrame(fr[i].data, 264, &t, &o); if (t && o > 0 && o < 8) rf[o]++; }
			if (fo) fwrite(&fr[i], sizeof(fr[i]), 1, fo);
			int nb = (fr[i].amrwb && fr[i].ft == 9) ? 35 : fr[i].bits;
			if (fr[i].bits) {
				if (st->codec_mode == 0) { st->ini_frame = 0; st->prev_use_partial_copy = 0; init_decoder(st); }
				read_indices_from_djb(st, fr[i].data, nb, fr[i].amrwb, fr[i].ft, fr[i].q, 0, 0);
			} else if (st->codec_mode) read_indices_from_djb(st, NULL, 0, 0, 0, 0, 0, 0);
			if (st->codec_mode == MODE1) { if (st->Opt_AMR_WB) amr_wb_dec(st, out); else evs_dec(st, out, FRAMEMODE_NORMAL); }
			else if (st->codec_mode == MODE2) evs_dec(st, out, st->bfi == 0 ? FRAMEMODE_NORMAL : st->bfi == 2 ? FRAMEMODE_FUTURE : FRAMEMODE_MISSING);
			else continue;
			syn_output(out, 320, pcm);
			if (st->ini_frame < MAX_FRAME_COUNTER) st->ini_frame++;
			if (frames > 10) {
				double s1 = 0, s2 = 0, k = 2 * cos(2 * M_PI * 1000 / 16000.0);
				for (int j = 0; j < 320; j++) { double s0 = pcm[j] + k * s1 - s2; s2 = s1; s1 = s0; e += (double) pcm[j] * pcm[j]; }
				g += s1 * s1 + s2 * s2 - k * s1 * s2; ns += 320;
			}
		}
	}
	printf("hf_only=%d: %d packets (%d Compact), %d unparsable, %d frames:", hf_only, pk, compact, bad, frames);
	for (int m = 0; m < 2; m++) for (int t = 0; t < 16; t++) if (types[m][t]) printf(" %s%d=%d", m ? "IO" : "P", t, types[m][t]);
	for (int o = 1; o < 8; o++) if (rf[o]) printf(" partial-copy-offset%d=%d", o, rf[o]);
	printf("; decoded RMS %.0f, 1 kHz share %.2f\n", ns ? sqrt(e / ns) : 0, e > 0 ? g / (e * 320 / 2) : 0);
	if (fo) fclose(fo);
	return bad != 0;
}
