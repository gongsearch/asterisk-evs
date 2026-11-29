#!/bin/bash
# EVS pass-through: caller (sip_amr_test.py) -> Asterisk -> callee (uas.py), checks what the callee receives
# usage: passthrough_evs.sh "<caller variant> <packet file> <callee variant> <callee hf_only> <ptime>" ...
cd "$(dirname "$0")"
H=${AMR_TEST_HOST:-127.0.0.1}; U=${AMR_TEST_USER:-amrtest}; C=${AMR_TEST_CONTEXT:-default}; CHECK=${EVS_CHECK:-./check_evs}
asterisk -rx "dialplan add extension 9996,1,Dial(PJSIP/$U/sip:uas@$H:5099,10) into $C" >/dev/null
for t in "$@"; do
  set -- $t
  pkill -f "[u]as.py 5099" 2>/dev/null; while ss -uln | grep -q ":5099 "; do sleep 0.2; done
  rm -f /tmp/uas.bin
  timeout 25 python3 -I uas.py 5099 $3 /tmp/uas.bin 4 > /tmp/uas.log 2>&1 &
  uas=$!
  sleep 0.5
  printf "A %-5s -> B %-5s: " $1 $3
  timeout 30 python3 -I sip_amr_test.py 9996 $1 $2 $5 0 | grep -oE "RTP: [0-9]+ packets" | tr "\n" " "
  wait $uas
  tr "\n" " " < /tmp/uas.log
  $CHECK $4 /tmp/uas.bin
done
asterisk -rx "dialplan remove extension 9996@$C" >/dev/null
