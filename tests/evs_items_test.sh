#!/bin/bash
# live tests of the EVS features (channel-aware, jitter buffer, EVS <-> AMR-WB, multi-channel) against a running
# Asterisk with asterisk-amr + asterisk-evs. Needs in this directory: sip_amr_test.py, uas.py, ana.py, check_rx
# (asterisk-amr/tests) and check_evs, repack_evs (this directory, built), packet files (see README).
# env: AMR_TEST_HOST, AMR_TEST_USER (caller endpoint, also used to reach the test UAS), AMR_TEST_CONTEXT
cd "$(dirname "$0")"; E=.; C=${AMR_TEST_CONTEXT:-default}; U=${AMR_TEST_USER:-amrtest}; H=${AMR_TEST_HOST:-127.0.0.1}
a() { asterisk -rx "$1" >/dev/null; }
for m in app_playtones app_record; do a "module load $m.so"; done
a "dialplan add extension 9995,1,Answer() into $C"; a "dialplan add extension 9995,2,Playtones(1000) into $C"; a "dialplan add extension 9995,3,Wait(8) into $C"
a "dialplan add extension 9997,1,Answer() into $C"; a "dialplan add extension 9997,2,Record(/tmp/amrrec.wav16,0,8,qk) into $C"; a "dialplan add extension 9997,3,Hangup() into $C"
a "dialplan add extension 9994,1,Answer() into $C"; a "dialplan add extension 9994,2,Set(JITTERBUFFER(adaptive)=default) into $C"; a "dialplan add extension 9994,3,Record(/tmp/amrrec.wav16,0,8,qk) into $C"; a "dialplan add extension 9994,4,Hangup() into $C"
a "dialplan add extension 9996,1,Set(CODEC_ALIGN=no) into $C"; a "dialplan add extension 9996,2,Dial(PJSIP/$U/sip:uas@$H:5099,10,b($C^noalign^1)) into $C"
a "dialplan add extension noalign,1,Set(CODEC_ALIGN=no) into $C"; a "dialplan add extension noalign,2,Return() into $C"
rec() { rm -f /tmp/amrrec.wav16; timeout 30 python3 -I sip_amr_test.py $1 $2 /tmp/$3 $4 $5 >/dev/null; sleep 1; python3 -I ana.py /tmp/amrrec.wav16 2>&1 | tail -1; }
uas() { pkill -f "[u]as.py 5099"; while ss -uln | grep -q ":5099 "; do sleep 0.2; done; rm -f /tmp/uas.bin; timeout 25 python3 -I uas.py 5099 $1 /tmp/uas.bin 4 > /tmp/uas.log 2>&1 & U=$!; sleep 0.5; timeout 30 python3 -I sip_amr_test.py 9996 $2 /tmp/$3 20 0 | grep -oE "RTP: [0-9]+ packets" | tr "\n" " "; wait $U; tr "\n" " " < /tmp/uas.log; }
echo "### item 1: channel-aware (ch-aw-recv=3) vs plain 13.2 kbit/s, same loss"
timeout 30 python3 -I sip_amr_test.py 9995 evsrf recv:/tmp/rx-rf.bin 20 0 >/dev/null; $E/check_evs 0 /tmp/rx-rf.bin /tmp/fr-rf.bin
timeout 30 python3 -I sip_amr_test.py 9995 evswb13 recv:/tmp/rx-13.bin 20 0 >/dev/null; $E/check_evs 0 /tmp/rx-13.bin /tmp/fr-13.bin
$E/repack_evs /tmp/fr-rf.bin 1 0 none /tmp/p-rf.bin >/dev/null; $E/repack_evs /tmp/fr-13.bin 1 0 none /tmp/p-13.bin >/dev/null
for d in 0 7 4; do printf "  RF    drop1/%s: " $d; rec 9997 evs p-rf.bin 20 $d; printf "  plain drop1/%s: " $d; rec 9997 evs p-13.bin 20 $d; done
echo "### item 2: jitter buffer (interpolated frames -> native PLC/CNG), drop 1/7"
a "logger add channel /var/log/asterisk/jbtest debug"; a "core set debug 3 codec_evs.so"
printf "  JB    drop1/7: "; rec 9994 evs p-compact.bin 20 7; echo "    interpolated frames decoded: $(grep -c "interpolated frame" /var/log/asterisk/jbtest)"
a "core set debug 0 codec_evs.so"; a "logger remove channel /var/log/asterisk/jbtest"; rm -f /var/log/asterisk/jbtest
printf "  no JB drop1/7: "; rec 9997 evs p-compact.bin 20 7
echo "### item 3: EVS -> AMR-WB (callee AMR-WB only)"
printf "  EVS Primary in : "; uas be evs p-compact.bin; ./check_rx be /tmp/uas.bin
printf "  EVS AMR-WB IO in: "; uas be evs p-io-compact.bin; ./check_rx be /tmp/uas.bin
echo "### item 4: multi-channel"
printf "  callee ch-recv=2: "; uas evs2 evs p-compact.bin; $E/check_evs 1 /tmp/uas.bin
$E/repack_evs /tmp/evs-frames-evs.bin 1 1 none /tmp/p-st.bin 2 >/dev/null
printf "  caller ch-send=2 (stereo packets): "; rec 9997 evsst p-st.bin 20 0
for e in 9994 9995 9996 9997 noalign; do a "dialplan remove extension $e@$C"; done; for m in app_playtones app_record; do a "module unload $m.so"; done
asterisk -rx "core show channels count" | head -1
