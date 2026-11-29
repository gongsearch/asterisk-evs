#!/usr/bin/env python3
"""packet file (sip_amr_test format) -> rtpdump (rtpplay1.0) for EVS_dec -VOIP, with drops.
usage: mk_rtpdump.py <pkts> <out> <drop every n-th (0=none)> [pt]"""
import struct, sys
data = open(sys.argv[1], "rb").read(); drop = int(sys.argv[3]); pt = int(sys.argv[4]) if len(sys.argv) > 4 else 97
o = open(sys.argv[2], "wb")
o.write(b"#!rtpplay1.0 127.0.0.1/5000\n")
o.write(struct.pack(">IIIHH", 0, 0, 0, 0, 0))
off = idx = 0; seq = 1000; ts = 0
while off < len(data):
    n, fidx = struct.unpack(">HI", data[off:off + 6]); pl = data[off + 6:off + 6 + n]; off += 6 + n
    rtp = struct.pack(">BBHII", 0x80, pt, seq & 0xffff, (320 * fidx) & 0xffffffff, 0x1234) + pl
    if not (drop and idx % drop == drop - 1):
        o.write(struct.pack(">HHI", len(rtp) + 8, len(rtp), 20 * idx)); o.write(rtp)
    seq += 1; idx += 1
o.close()
