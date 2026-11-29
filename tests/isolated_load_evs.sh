#!/bin/bash
# load a codec_amr.so in a throw-away Asterisk instance (own dirs, no SIP); exit 0 if it registers within 20 s
set -e; D=${TMPDIR:-/tmp}/amrtest.$$; rm -rf $D; mkdir -p $D/etc $D/run $D/log $D/lib $D/spool
cp "$1" $D/codec_evs.so
cp /opt/asterisk/asterisk-24.0.0-evs/res/res_format_attr_evs.so $D/; for m in codec_resample codec_g722; do ln -s /usr/lib/asterisk/modules/$m.so $D/; done
printf '[directories]\nastetcdir => %s/etc\nastmoddir => %s\nastvarlibdir => %s/lib\nastdbdir => %s/lib\nastkeydir => %s/lib\nastdatadir => %s/lib\nastagidir => %s/lib\nastspooldir => %s/spool\nastrundir => %s/run\nastlogdir => %s/log\n' $D $D $D $D $D $D $D $D $D $D > $D/etc/asterisk.conf
printf '[modules]\nautoload=no\nload => res_format_attr_evs.so\nload => codec_resample.so\nload => codec_g722.so\nload => codec_evs.so\n' > $D/etc/modules.conf
(cd $D; timeout 25 ${ASTBIN:-/usr/sbin/asterisk} -C $D/etc/asterisk.conf -f -n -q > $D/out.log 2>&1 &)
ok=1
for i in $(seq 1 20); do
  if [ -S $D/run/asterisk.ctl ] && ${ASTBIN:-/usr/sbin/asterisk} -C $D/etc/asterisk.conf -rx "core show translation paths evs" 2>/dev/null | grep -q g722; then ok=0; break; fi
  sleep 1
done
${ASTBIN:-/usr/sbin/asterisk} -C $D/etc/asterisk.conf -rx "core stop now" >/dev/null 2>&1 || true
sleep 1; pkill -f "asterisk -C $D/etc" || true; rm -rf $D
[ $ok = 0 ] && echo "isolated load OK after ${i}s" || echo "isolated load FAILED"
exit $ok
