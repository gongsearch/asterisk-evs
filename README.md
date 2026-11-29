# 3GPP EVS for Asterisk

> **This is a fork of [traud/asterisk-evs](https://github.com/traud/asterisk-evs), ported to Asterisk 24
> and the 3GPP reference implementation 16.3.0, and extended** (branch `asterisk-24`): Compact and
> Header-Full format, several frames per packet, packet loss concealment, channel-aware mode, DTX,
> multi-channel sessions, and EVS AMR-WB IO <-> AMR-WB without transcoding.
> It **builds on [asterisk-amr](https://github.com/gongsearch/asterisk-amr) (branch `asterisk-24`)** – apply that first.
> Tested with Asterisk 24.0.0 only, including calls through a German VoLTE network (o2).

This is an implementation of 3GPP TS 26.445 [Annex A](http://webapp.etsi.org/key/key.asp?GSMSpecPart1=26&GSMSpecPart2=445). Sometimes, 3GPP Enhanced Voice Services (EVS) are called [Full-HD Voice](http://www.iis.fraunhofer.de/en/ff/amm/prod/kommunikation/komm/evs.html). Qualcomm calls it Ultra HD Voice. Research papers comparing EVS with other audio codecs were published at [ICASSP 2015](http://dx.doi.org/10.1109/ICASSP.2015.7178954). Further [examples…](http://www.full-hd-voice.com/en/convince-yourself.html)

To add a codec for SIP/SDP (m=, rtmap, and ftmp), you create a format module in Asterisk: `codec_evs.patch` (for m= and rtmap) and `res/res_format_attr_evs.c` (for fmtp). However, this requires both call legs to support EVS (pass-through only). If one leg does not support EVS, the call has no audio. Or, if you use the pre-recorded voice and music files of Asterisk, these files cannot be heard, because they are not in EVS but in slin. Therefore, this repository adds not just a format module for the audio-codec EVS but a transcoding module as well: `build_evs.patch` and `codecs/codec_evs.c`.

## Legal note

This repository contains only patches and glue code for Asterisk (public domain, see `LICENSE`).
The EVS codec itself is the **3GPP/ETSI reference implementation (TS 26.443)**, which you download from
ETSI/3GPP yourself; it is copyrighted by its authors and not covered by an open-source license.
EVS is subject to patents (licensing pool). Check whether your use is permitted before you build
and run the transcoding module. Pass-through (format module only) does not need the reference code.

## Installing the patch

Asterisk 24.0.0 with [asterisk-amr](https://github.com/gongsearch/asterisk-amr) (branch `asterisk-24`)
applied first, because both extend the same places in the core and in `res_rtp_asterisk`, and the EVS
AMR-WB IO <-> AMR-WB translators use `include/asterisk/amr.h`.

	cd /usr/src/asterisk-24.0.0        # with asterisk-amr applied
	git clone --branch asterisk-24 https://github.com/gongsearch/asterisk-evs.git
	cp --verbose --recursive ./asterisk-evs/codecs ./asterisk-evs/include ./asterisk-evs/res ./
	patch -p0 <./asterisk-evs/codec_evs.patch
	patch -p0 <./asterisk-evs/build_evs.patch

Reference implementation (floating point, TS 26.443 **16.3.0** – the 3GPP packages 17.0 to 19.0
contain the same code; the fixed-point TS 26.442 has a different API and is not supported):

	wget https://www.3gpp.org/ftp/Specs/archive/26_series/26.443/26443-j00.zip
	unzip -qq 26443-j00.zip && unzip -qq 26443-*-ANSI-C_source_code.zip
	cd ./c-code
	chmod +r ./lib_*/*.h
	sudo mkdir -p /usr/include/3gpp-evs
	sudo cp --verbose --target-directory=/usr/include/3gpp-evs ./lib_*/*.h
	DEBUG=0 RELEASE=1 CFLAGS='-DNDEBUG -fPIC -O2' make
	cd ./build
	# the RI main programs define the debug counter 'frame'; the library needs it without them
	printf 'long frame = 0;\n' > frame_counter.c && cc -O2 -fPIC -c frame_counter.c
	cc -shared -o lib3gpp-evs.so $(ls *.o | grep -vE '^(decoder|encoder)\.o$') -lm
	sudo cp ./lib3gpp-evs.so /usr/lib/

Then, in the Asterisk source tree:

	./bootstrap.sh
	./configure
	make && sudo make install

With `autoload=no` in `modules.conf`, load `res_format_attr_evs.so` and `codec_evs.so` (and the AMR
modules), and allow `evs` on the endpoints, e.g. `allow = g722,evs,amrwb,alaw,ulaw` on a VoLTE trunk.

### Building a new Asterisk version

`tools/compile.sh` does all of the above for any Asterisk version: it downloads the tarball, fetches
asterisk-amr, asterisk-evs and [asterisk-codec-align](https://github.com/gongsearch/asterisk-codec-align)
from GitHub, dry-runs **every** patch first (nothing is changed if one does not apply, the rejects are
listed), applies them in order, builds with the module selection of the previous tree, runs the unit
tests of `amr.h`/`evs.h`, and loads `codec_amr`/`codec_evs` in a throw-away instance:

	ASTERISK_BUILD_BASE=/opt/asterisk tools/compile.sh 24.1.0             # build and test
	ASTERISK_BUILD_BASE=/opt/asterisk tools/compile.sh 24.1.0 --install   # backup, make install, codec_opus, restart

It needs the EVS reference implementation installed (`/usr/lib/lib3gpp-evs.so`, `/usr/include/3gpp-evs`)
and the OpenCORE/VisualOn development packages.

## Changes in this fork

* **Asterisk 24 and RI 16.3.0.** The decoder follows the receiver of the reference implementation
  (`lib_dec/EvsRXlib.c`): `read_indices_from_djb()` of 16.3 parses frames as on the wire
  (`VOIP_RTPDUMP`), decoder initialised with the first received frame, native concealment and
  comfort noise.
* **Canonical form inside Asterisk.** `res_rtp_asterisk` converts every received EVS payload into
  Header-Full without collision padding and back into the format of each call leg: Compact or
  Header-Full (`hf-only`), size collision padding (A.2.2.1.4.2, incl. the 56-bit AMR-WB IO SID case),
  Compact AMR-WB IO with 3-bit CMR and the d(1)..d(K-1), d(0) bit order. The native RTP bridge
  forwards packets unchanged only between legs with the same format.
* **Several frames per packet**, redundancy (frames already played are skipped), malformed payloads
  (treated as lost), sample counting of all frames (`main/codec_builtin.c`).
* **Packet loss:** gaps in the RTP sequence numbers are concealed by the EVS decoder itself.
  Interpolated frames of Asterisk's jitter buffer (`JITTERBUFFER()`) are decoded the same way, which also
  gives comfort noise during DTX pauses.
* **Channel-aware mode (partial redundancy):** the encoder sends partial copies when the peer asks
  for them (`ch-aw-recv=2/3/5/7`, or a CA CMR); the decoder detects them and decodes with a look-ahead
  of the partial copy offset, so a lost frame is decoded from its copy (`FRAMEMODE_FUTURE`), like the
  jitter buffer of the reference implementation.
* **Multi-channel sessions (A.2.5):** channel 1 of a received multi-channel payload is used (Asterisk is
  mono); for a peer that wants several channels, NO_DATA frames are sent for channels 2..N.
* **EVS AMR-WB IO <-> AMR-WB (A.2.4)** without transcoding: two translators repack the bit-identical
  frames and ask the EVS side for AMR-WB IO mode in the CMR byte; EVS Primary frames that arrive before
  the switch are decoded and encoded with AMR-WB (VisualOn encoder, as in asterisk-amr).
* **Fixes in the original code:** a CMR from the peer was never applied (H bit); decoder output buffer
  overflow for 32/48 kHz; the encoder never sent channel-aware frames (minimum with the own receive
  preference, and the start mode was reset to a plain bit-rate); multi-channel offers were refused.

## Testing

`tests/` contains the tests used for this branch (the live tests use `sip_amr_test.py` and `uas.py`
from asterisk-amr's `tests/`):

* `test_evs.c` – unit tests of `include/asterisk/evs.h` against the official depacker of the reference
  implementation (`evsPayload_unpackFrame`): every frame type of EVS Primary and AMR-WB IO, CMR variants,
  Compact/Header-Full rules, collision padding, `hf-only`, multi-frame incl. NO_DATA/SPEECH_LOST,
  truncation (1.2 million checks; build with `-fsanitize=address,undefined`).
* `check_evs.c`, `repack_evs.c` – check payloads sent by Asterisk (format, frame types, partial copies,
  decoded level) and repack frames into other formats, loss and channel counts for the decoder tests.
* `mk_rtpdump.py` – the same packets with the same loss for the reference decoder
  (`EVS_dec -VOIP_hf_only=0 16 in.rtpdump out.pcm`) as ground truth.
* `passthrough_evs.sh` – pass-through between call legs with different formats.
* `evs_items_test.sh` – channel-aware mode, jitter buffer (native PLC), EVS <-> AMR-WB and multi-channel against a running Asterisk.
* `bw_evs.c` – coded audio bandwidth (NB/WB/SWB/FB, from the decoder) and energy per band of recorded EVS payloads.
* `isolated_load_evs.sh` – load a changed `codec_evs.so` in a throw-away Asterisk instance first (a hang there would hang the live one).

Interoperability: calls to a mobile phone through a German VoLTE network (o2) ran end to end in EVS
without transcoding (Compact and Header-Full, 24.4 kbit/s, SID/DTX from the network).

## What is still missing

* Channel-aware mode was verified against the reference decoder with a test tone only; with a pure
  tone, partial copies give a worse result than plain concealment in both implementations. A speech
  quality measurement (PESQ/POLQA) was not done.
* Comfort noise in DTX pauses needs Asterisk's jitter buffer on the channel (`func_jitterbuffer`),
  otherwise the pauses are silent. Its adaptive mode interpolated more frames than were lost in our tests.
* Asterisk is mono: channels 2..N of a multi-channel session are discarded.
* Asterisk itself never interleaves frames of several channels or sends redundancy; the encoder sends
  one frame per packet.

## What was missing in the original (kept for reference)

Although this list is rather long, these features are disabled at SDP negotiation via the `force_limitations.patch` and should not create an interoperability issue.

* Compound payload: Several frames per payload, for example when FEC or a packetization time (ptime) longer than 20 ms are used. This is useful to lower the overall overhead (RTP, UDP, and IP).
* Packet-Loss Concealment (native PLC), see [ASTERISK-25629…](http://issues.asterisk.org/jira/browse/ASTERISK-25629)
* Channel Awareness (RTCP interaction), see [ASTERISK-26584…](http://issues.asterisk.org/jira/browse/ASTERISK-26584)
* Compact Format mode; not sure if that is possible with Asterisk, see `codec_evs.c:evs_sample_counter`
* AMR-WB IO without transcoding

The transcoding module works for me and contains everything I need. If you cannot code yourself, however, a feature is missing for you, please, [report](https://help.github.com/articles/creating-an-issue/) and send me at least a testing device.

## Thanks go to

everyone who made the 3GPP EVS Reference Implementation possible.
