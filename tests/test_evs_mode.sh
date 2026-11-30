#!/bin/bash
# unit test of evs_allowed_mode() (codecs/codec_evs.c): the peer's mode requests within br, bw, the rates
# per bandwidth, channel-aware mode, AMR-WB IO mode-set/period/neighbor (2026-11-30)
# usage: tests/test_evs_mode.sh   (from the repository root)
set -e; T=$(mktemp -d); trap 'rm -rf $T' EXIT
{
echo '#include <stdio.h>'
sed -n '/EVS_MODE_RULES_BEGIN/,/EVS_MODE_RULES_END/p' codecs/codec_evs.c
cat <<'EOF'
static int fails;
static void check(const char *what, unsigned char got, unsigned char want)
{
	if (got != want) {
		fails++;
		printf("FAIL %s: 0x%02x, want 0x%02x\n", what, got, want);
	}
}
#define M(br, bw, mode) evs_allowed_mode(br, bw, 0, 0, 0, mode, &io, &fr)
int main(void)
{
	int io = -1, i; unsigned int fr = 0; unsigned char seq[4];
	check("no limits: WB 128", M(0x1ffe, 0x1e, 0x2b), 0x2b);
	check("no limits (masks 0): SWB 24.4", M(0, 0, 0x36), 0x36);
	check("br 5.9-24.4: WB 128 -> WB 24.4", M(0xfe, 0x1e, 0x2b), 0x26);
	check("bw nb-wb: SWB 24.4 -> WB 24.4", M(0x1ffe, 0x06, 0x36), 0x26);
	check("bw swb only: NB 13.2 -> SWB 13.2", M(0x1ffe, 0x08, 0x04), 0x34);
	check("CA WB, br 24.4 only -> plain WB 24.4", M(0x80, 0x1e, 0x55), 0x26);
	check("CA WB allowed (br 13.2, bw wb)", M(0x20, 0x04, 0x55), 0x55);
	check("CA SWB, bw wb only -> WB 13.2", M(0x1ffe, 0x04, 0x65), 0x24);
	check("NB 32 (not in NB) -> NB 24.4", M(0x1ffe, 0x1e, 0x07), 0x06);
	check("FB 9.6 (not in FB) -> FB 16.4", M(0x1ffe, 0x1e, 0x43), 0x45);
	check("br 9.6-13.2: WB 5.9 -> WB 9.6 (next higher)", M(0x30, 0x1e, 0x20), 0x23);
	check("no request stays", M(0x1ffe, 0x1e, 0xff), 0xff);
	check("reserved stays", M(0x1ffe, 0x1e, 0x7f), 0x7f);
	/* AMR-WB IO: mode-set 0,2,4,8 */
	io = -1; fr = 0;
	check("IO start 8", evs_allowed_mode(0, 0, 0x115, 0, 0, 0x18, &io, &fr), 0x18);
	check("IO 3 not in set -> 2", evs_allowed_mode(0, 0, 0x115, 0, 0, 0x13, &io, &fr), 0x12);
	io = -1; fr = 0; evs_allowed_mode(0, 0, 0x115, 0, 1, 0x18, &io, &fr);
	for (i = 0; i < 4; i++) seq[i] = evs_allowed_mode(0, 0, 0x115, 0, 1, 0x10, &io, &fr);
	check("IO neighbor 1st step", seq[0], 0x14); check("IO neighbor 2nd step", seq[1], 0x12);
	check("IO neighbor 3rd step", seq[2], 0x10); check("IO neighbor stays", seq[3], 0x10);
	io = -1; fr = 0; evs_allowed_mode(0, 0, 0, 2, 0, 0x18, &io, &fr); /* frames 0 -> 1 */
	check("IO period 2: odd frame keeps 8", evs_allowed_mode(0, 0, 0, 2, 0, 0x11, &io, &fr), 0x18);
	check("IO period 2: even frame changes to 1", evs_allowed_mode(0, 0, 0, 2, 0, 0x11, &io, &fr), 0x11);
	printf("%s\n", fails ? "FAILED" : "all evs_allowed_mode checks passed");
	return fails != 0;
}
EOF
} > $T/t.c
cc -Wall -O1 -fsanitize=address,undefined -o $T/t $T/t.c && $T/t
