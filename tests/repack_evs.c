/* Repack EVS frames (from check_evs) into RTP payloads for sip_amr_test.py.
   usage: repack_evs <frames> <frames per packet N> <hf_only 0|1> <cmr hex or none> <out> [channels] [red]
   red (N=1): every packet also carries the previous frame, like res_rtp_asterisk's EVS redundancy (2026-12-01)
   N=1 with hf_only=0 gives Compact payloads where allowed (A.2.3.1). (2026-11-29) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "evs.h"

int main(int argc, char **argv)
{
	FILE *in = fopen(argv[1], "rb"), *o = fopen(argv[5], "wb");
	int N = atoi(argv[2]), hf = atoi(argv[3]), ch = argc > 6 ? atoi(argv[6]) : 1;
	const int red = argc > 7 && !strcmp(argv[7], "red") && N == 1 && ch == 1;
	unsigned char cmr = strcmp(argv[4], "none") ? (unsigned char) strtol(argv[4], NULL, 16) : EVS_CMR_NONE;
	static struct evs_frame fr[4000];
	int n = 0;
	if (!in || !o) return 2;
	while (n < 4000 && fread(&fr[n], sizeof(fr[n]), 1, in) == 1) n++;
	for (int i = 0; i + N <= n; i += N) {
		unsigned char pl[4096];
		struct evs_frame mc[EVS_MAX_FRAMES]; int m = 0;
		unsigned idx = i;
		if (red && i > 0) { mc[m++] = fr[i - 1]; idx = i - 1; } /* the previous frame first, its index */
		for (int j = 0; j < N; j++) for (int k = 0; k < ch; k++) mc[m++] = fr[i + j]; /* A.2.5.3: block j, channels 1..ch */
		size_t len = evs_pack(pl, sizeof(pl), 0, hf, cmr, mc, m);
		fputc(len >> 8, o); fputc(len & 255, o);
		fputc(idx >> 24, o); fputc((idx >> 16) & 255, o); fputc((idx >> 8) & 255, o); fputc(idx & 255, o);
		fwrite(pl, 1, len, o);
	}
	fclose(o);
	printf("%d frames -> %d packets\n", n, n / N);
	return 0;
}
