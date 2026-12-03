# 3GPP EVS for Asterisk 24

**Transcoding and pass-through of 3GPP Enhanced Voice Services (EVS, "HD Voice+", the VoLTE codec) for Asterisk
24 – the complete RTP payload format of TS 26.445 Annex A, loss concealment, redundancy adapted to the reported loss,
channel-aware mode, and EVS AMR-WB IO <-> AMR-WB without transcoding.**

> This repository (branch `asterisk-24`) is based on the work of **Alexander Traud**,
> [traud/asterisk-evs](https://github.com/traud/asterisk-evs) – ported to Asterisk 24 and the 3GPP reference
> implementation TS 26.443 v19.0.0 (codec version 16.3.0), and extended. Like the original it is released into
> the **public domain** ([Unlicense](LICENSE)); the EVS codec itself is **not** part of it (see
> [Legal note](#legal-note)). Tested with Asterisk 24.0.0 (Debian 13, x86_64), including calls through a German
> VoLTE network (o2).

## Part of a set

Five repositories for Asterisk 24 that are used together on a production system (VoLTE and SIP trunks, DECT
phones, softphones). Each one also works on its own; [asterisk-hd-voice](https://github.com/gongsearch/asterisk-hd-voice)
builds, tests and installs all of them with one script.

[![build](https://github.com/gongsearch/asterisk-evs/actions/workflows/build.yml/badge.svg)](https://github.com/gongsearch/asterisk-evs/actions/workflows/build.yml)
(every push: Asterisk 24.0.0 with the whole set built and tested)

| Repository | What it adds |
|---|---|
| [asterisk-amr](https://github.com/gongsearch/asterisk-amr) (branch `asterisk-24`) | AMR and AMR-WB: transcoding and pass-through, the complete RFC 4867 payload format, redundancy and CMR rate adaptation |
| **asterisk-evs** (this repository) (branch `asterisk-24`) | 3GPP EVS (the VoLTE codec): transcoding and pass-through, channel-aware mode, CMR, EVS AMR-WB IO <-> AMR-WB |
| [asterisk-opus](https://github.com/gongsearch/asterisk-opus) (branch `asterisk-24`) | open-source Opus transcoding with libopus 1.6: FEC, DRED, deep PLC, FEC adapted to the reported loss |
| [asterisk-plc](https://github.com/gongsearch/asterisk-plc) | packet loss concealment for G.711 and G.722 |
| [asterisk-codec-align](https://github.com/gongsearch/asterisk-codec-align) | re-INVITEs bridged call legs to a common codec, so Asterisk does not transcode; comfort noise for DTX legs, RTCP quality samples |
| [asterisk-hd-voice](https://github.com/gongsearch/asterisk-hd-voice) | `compile.sh`: builds, tests and installs Asterisk 24 with all five |

**Packet loss across the set:** every decoder conceals lost packets itself (no jitter buffer needed), so
Asterisk's `genericplc` can stay off.

| Codec | Recovery and concealment |
|---|---|
| Opus | in-band FEC of the next packet, then Deep REDundancy (DRED, up to 1 s from later packets), then the neural deep PLC of libopus; the FEC strength follows the loss the peer reports via RTCP |
| EVS | redundant frames (switched on by the reported loss; partial copies of a peer's channel-aware mode are used), then the concealment of the 3GPP decoder; comfort noise in DTX pauses |
| AMR, AMR-WB | redundant frames (RFC 4867, switched on by the reported loss), then the concealment of the OpenCORE decoder; CMR asks the peer for a lower bit rate (against congestion) |
| G.711, G.722 | waveform substitution in the spirit of ITU-T G.711 Appendix I, at 8 and 16 kHz |

Which protection pays off at which loss was measured with ViSQOL: [measured speech quality](https://github.com/gongsearch/asterisk-hd-voice#measured-speech-quality).

## What this repository contains

| File | Purpose |
|---|---|
| `codec_evs.patch` | Asterisk core: the format `evs`, sample counting, the RTP payload conversion in `res_rtp_asterisk` (canonical form, Compact/Header-Full, redundancy, several frames per packet) |
| `build_evs.patch` | `configure`/menuselect checks for the 3GPP reference implementation |
| `codecs/codec_evs.c` | the transcoding module (EVS <-> signed linear 8–48 kHz, EVS AMR-WB IO <-> AMR-WB) |
| `res/res_format_attr_evs.c` | the SDP parameters (`fmtp`) and their negotiation |
| `include/asterisk/evs.h` | one RTP payload parser/packer for Compact and Header-Full |
| `tests/` | unit tests against the reference depacker and live tests against a running Asterisk |

It applies to plain Asterisk 24 on its own. Together with [asterisk-amr](https://github.com/gongsearch/asterisk-amr)
(branch `asterisk-24`, applied before or after) it also gets the EVS AMR-WB IO <-> AMR-WB translators.

## Features

**Codec and SDP**
* EVS Primary (5.9–128 kbit/s, narrowband to fullband) and EVS AMR-WB IO, pass-through and transcoding with the
  floating-point 3GPP reference implementation (TS 26.443).
* The decoder follows the receiver of the reference implementation (`lib_dec/EvsRXlib.c`): frames as on the wire
  (`VOIP_RTPDUMP`), native concealment and comfort noise.
* All TS 26.445 SDP parameters are negotiated (`br`, `bw`, `ch-aw-recv`, `cmr`, `dtx`, `hf-only`, `max-red`,
  `mode-set`, `evs-mode-switch`, channels …). Without `br` in the peer's SDP the encoder starts with 24.4 kbit/s
  (as VoLTE networks do), not with the highest rate of the bandwidth.
* A CMR from the peer is applied **within the negotiated limits**: bit-rate within `br`, bandwidth within `bw` and
  the rates that bandwidth has, channel-aware mode only where 13.2 kbit/s in WB/SWB is allowed (else plain 13.2);
  a request outside gets the next lower allowed value, else the next higher. In AMR-WB IO mode the `mode-set`,
  `mode-change-period` and `mode-change-neighbor` apply (as for AMR-WB in RFC 4867 8.1).

**RTP payload format (TS 26.445 Annex A)**
* **Canonical form inside Asterisk:** `res_rtp_asterisk` converts every received payload into Header-Full and back into
  the format of each call leg: Compact or Header-Full (`hf-only`), size collision padding (A.2.2.1.4.2, incl. the 56-bit
  AMR-WB IO SID case), Compact AMR-WB IO with 3-bit CMR and the d(1)..d(K-1), d(0) bit order. Pass-through between legs
  with different formats works without transcoding.
* Several frames per packet (received and – when the leg's framing is 40 ms or more, `a=ptime` with pjsip's
  `use_ptime=yes` – sent), malformed payloads treated as lost, sample counting of all frames.
* Multi-channel sessions (A.2.5): channel 1 of a received multi-channel payload is used (Asterisk is mono); for a peer
  that wants several channels, NO_DATA frames are sent for channels 2..N.

**Packet loss**
* Loss detection from the RTP sequence number and timestamp, concealment by the EVS decoder itself; interpolated frames of
  Asterisk's jitter buffer (`JITTERBUFFER()`) are decoded the same way, which also gives comfort noise in DTX pauses.
* **Channel-aware mode (partial redundancy):** the encoder sends partial copies when the peer asks for them
  (`ch-aw-recv=2/3/5/7`, or a CA CMR); the decoder decodes with a look-ahead of the partial copy offset, so a lost
  frame is decoded from its copy, like the jitter buffer of the reference implementation.
* **Automatic channel-aware mode: off since 2026-12-01** (`EVS_AUTO_CA` in `codec_evs.c` brings it back). Measured with
  ViSQOL (German speech, random loss), 13.2 kbit/s channel-aware is worse than plain 24.4 kbit/s at every loss rate up to
  20 % (MOS 3.80/3.53/3.12 vs 4.48/4.09/3.39 at 0/10/20 %), and 24.4 kbit/s with redundancy is better than both
  ([measurements](https://github.com/gongsearch/asterisk-hd-voice#measured-speech-quality)). When it is switched on, the
  peer's reported loss makes our encoder use channel-aware mode, and loss we see makes our CMR ask the peer for it.
* **Redundancy:** while the peer reports 3 % loss or more (off below 1 %; was 10 % before the measurements) the frame
  before each packet is sent once more, unless `max-red` is below 20 ms: MOS 4.47/4.41/4.26 instead of 4.20/4.09/3.39
  at 5/10/20 % loss. Received copies of frames
  already delivered are removed before a jitter buffer, so it sees ordinary 20 ms packets.
* **`evs show`** (CLI): what the loss handling did since the module was loaded – lost frames concealed and decoded from partial copies, empty jitter-buffer frames filled, malformed packets, the peer's mode requests followed, channel-aware mode switched on, our CMR requests for channel-aware mode and loss windows ignored as implausible – and
  the encoders/decoders in use (like `opus show`).

**Interworking**
* **EVS AMR-WB IO <-> AMR-WB (A.2.4) without transcoding:** two translators repack the bit-identical frames and ask the
  EVS side for AMR-WB IO mode in the CMR byte; EVS Primary frames that arrive before the switch are decoded and encoded
  with AMR-WB. Only built together with asterisk-amr.
* Interoperability: calls to a mobile phone through o2's VoLTE network ran end to end in EVS without transcoding
  (Compact and Header-Full, 24.4 kbit/s, SID/DTX from the network).

**Fixes of the original code:** a CMR from the peer was never applied (H bit); decoder output buffer overflow for
32/48 kHz; the encoder never sent channel-aware frames; multi-channel offers were refused.

## Legal note

This repository contains only patches and glue code for Asterisk (public domain, see `LICENSE`).
The EVS codec itself is the **3GPP/ETSI reference implementation (TS 26.443)**, which you download from
ETSI/3GPP yourself; it is copyrighted by its authors and not covered by an open-source license.
EVS is subject to patents (licensing pool). Check whether your use is permitted before you build
and run the transcoding module. Pass-through (format module only) does not need the reference code.

## Installing

Asterisk 24.0.0, plain or with asterisk-amr; the two patch sets can be applied in either order (one hunk of
`codec_evs.patch` applies with fuzz 1 after asterisk-amr). With asterisk-amr (its `include/asterisk/amr.h`,
`codecs/ex_amr.h` and the VisualOn AMR-WB encoder found by `configure` – recommended from git with the overflow fix, see
asterisk-amr's README), `codec_evs` also has the EVS AMR-WB IO <->
AMR-WB translators.

	cd /usr/src/asterisk-24.0.0
	git clone --branch asterisk-24 https://github.com/gongsearch/asterisk-evs.git
	cp --verbose --recursive ./asterisk-evs/codecs ./asterisk-evs/include ./asterisk-evs/res ./
	patch -p0 <./asterisk-evs/codec_evs.patch
	patch -p0 <./asterisk-evs/build_evs.patch

Reference implementation (floating point, TS 26.443 **v19.0.0**, the newest package as of 2026-11). Its source archive
(`26443-i00-ANSI-C_source_code.zip`, Nov 2021) is the codec version **16.3.0**: 3GPP has not changed the C code since
then, so the packages 16.3.0 to 19.0.0 build the same codec. The fixed-point TS 26.442 has a different API and is not
supported:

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

Or link it statically into `codec_evs.so`, so there is no shared library to install or keep (this is what
[asterisk-hd-voice](https://github.com/gongsearch/asterisk-hd-voice) does): instead of the last two lines

	ar rcs lib3gpp-evs.a $(ls *.o | grep -vE '^(decoder|encoder)\.o$')
	sudo cp ./lib3gpp-evs.a /usr/lib/

Then, in the Asterisk source tree:

	./bootstrap.sh
	./configure
	make && sudo make install

With `autoload=no` in `modules.conf`, load `res_format_attr_evs.so` and `codec_evs.so` (and the AMR modules), and allow
`evs` on the endpoints, e.g. `allow = g722,evs,amrwb,alaw,ulaw` on a VoLTE trunk.

## Tests

`tests/` contains the tests used for this branch (the live tests use `sip_amr_test.py` and `uas.py` from asterisk-amr's
`tests/`):

* `test_evs.c` – unit tests of `include/asterisk/evs.h` against the official depacker of the reference implementation
  (`evsPayload_unpackFrame`): every frame type of EVS Primary and AMR-WB IO, CMR variants, Compact/Header-Full rules,
  collision padding, `hf-only`, multi-frame incl. NO_DATA/SPEECH_LOST, truncation (1.2 million checks; build with
  `-fsanitize=address,undefined`).
* `test_evs_mode.sh` – unit test of the encoder's mode rules (`br`, `bw`, rates per bandwidth, channel-aware mode,
  AMR-WB IO `mode-set`/`mode-change-period`/`mode-change-neighbor`).
* `check_evs.c`, `repack_evs.c` – check payloads sent by Asterisk (format, frame types, partial copies, decoded level) and
  repack frames into other formats, loss and channel counts for the decoder tests.
* `mk_rtpdump.py` – the same packets with the same loss for the reference decoder
  (`EVS_dec -VOIP_hf_only=0 16 in.rtpdump out.pcm`) as ground truth.
* `passthrough_evs.sh` – pass-through between call legs with different formats.
* `evs_items_test.sh` – channel-aware mode, jitter buffer (native PLC), EVS <-> AMR-WB and multi-channel against a running
  Asterisk.
* `bw_evs.c` – coded audio bandwidth (NB/WB/SWB/FB, from the decoder) and energy per band of recorded EVS payloads.
* `isolated_load_evs.sh` – load a changed `codec_evs.so` in a throw-away Asterisk instance first (a hang there would hang
  the live one).

## What is still missing

* Channel-aware mode was verified against the reference decoder with a test tone only; with a pure tone, partial copies
  give a worse result than plain concealment in both implementations. A speech quality measurement (PESQ/POLQA) was not
  done.
* Comfort noise in DTX pauses needs Asterisk's jitter buffer on the channel (`func_jitterbuffer`), otherwise the pauses
  are silent ([asterisk-codec-align](https://github.com/gongsearch/asterisk-codec-align) sets one when transcoding stays).
  Its adaptive mode interpolated more frames than were lost in our tests; use the fixed mode.
* Asterisk is mono: channels 2..N of a multi-channel session are discarded; Asterisk itself never interleaves frames of
  several channels.

## Background (from the original README)

This is an implementation of 3GPP TS 26.445 [Annex A](http://webapp.etsi.org/key/key.asp?GSMSpecPart1=26&GSMSpecPart2=445).
Sometimes, 3GPP Enhanced Voice Services (EVS) are called
[Full-HD Voice](http://www.iis.fraunhofer.de/en/ff/amm/prod/kommunikation/komm/evs.html); Qualcomm calls it Ultra HD Voice.
Research papers comparing EVS with other audio codecs were published at
[ICASSP 2015](http://dx.doi.org/10.1109/ICASSP.2015.7178954). Further
[examples…](http://www.full-hd-voice.com/en/convince-yourself.html)

A format module alone (m=, rtpmap and fmtp) allows pass-through only: both call legs must support EVS, and the
pre-recorded voice and music files of Asterisk cannot be heard, because they are not in EVS but in slin. Therefore, this
repository adds a transcoding module as well.

The original listed as missing – all of which this branch now has: compound payloads (several frames per payload),
packet-loss concealment ([ASTERISK-25629](http://issues.asterisk.org/jira/browse/ASTERISK-25629)), channel awareness /
RTCP interaction ([ASTERISK-26584](http://issues.asterisk.org/jira/browse/ASTERISK-26584)), the Compact format, and
AMR-WB IO without transcoding.

## Credits and license

* **Alexander Traud** wrote the original patches and the transcoding module
  ([traud/asterisk-evs](https://github.com/traud/asterisk-evs)); this repository is based on that work.
* Everyone who made the 3GPP EVS reference implementation possible.

Released into the public domain like the original, see [LICENSE](LICENSE) (Unlicense). This covers the patches and the
glue code only, not the 3GPP reference implementation (see [Legal note](#legal-note)).
