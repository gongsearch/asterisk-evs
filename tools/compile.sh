#!/bin/bash
# Build a new Asterisk version with asterisk-amr, asterisk-evs and res_codec_align applied.
#
#   compile.sh <version> [--install] [--force]
#     version    e.g. 24.1.0, or 24-current (downloads.asterisk.org tarball name without "asterisk-")
#     --install  after a successful build and test: back up, make install, codec_opus, restart;
#                if the tree of that version is already built, it is installed without rebuilding
#     --force    remove an existing build tree of that version first (rebuild)
#
# Patches (applied in this order, every patch dry-run first, nothing is changed if one fails):
#   https://github.com/gongsearch/asterisk-amr          branch asterisk-24
#   https://github.com/gongsearch/asterisk-evs          branch asterisk-24 (on top of asterisk-amr)
#   https://github.com/gongsearch/asterisk-codec-align  branch main (res/res_codec_align.c)
# Needs: /usr/lib/lib3gpp-evs.so + /usr/include/3gpp-evs (EVS reference implementation, see README),
#        libopencore-amr*-dev, libvo-amrwbenc-dev.
set -euo pipefail

BASE=${ASTERISK_BUILD_BASE:-/opt/asterisk}   # tarballs, build trees, patch sources, logs
SRC=$BASE/src
LOG=$BASE/build-logs
VER=""; INSTALL=0; FORCE=0
for a in "$@"; do
	case "$a" in
		--install) INSTALL=1 ;;
		--force) FORCE=1 ;;
		-h|--help) sed -n '2,16p' "$0"; exit 0 ;;
		*) VER="$a" ;;
	esac
done
[ -n "$VER" ] || { echo "usage: $0 <version|24-current> [--install] [--force]"; exit 1; }
mkdir -p "$SRC" "$LOG"
say() { echo "== $*"; }
die() { echo "!! $*" >&2; exit 1; }

# --- 1. source
TARBALL=$BASE/asterisk-$VER.tar.gz
if [ ! -f "$TARBALL" ]; then
	say "downloading asterisk-$VER.tar.gz"
	curl -fsS -o "$TARBALL.part" "https://downloads.asterisk.org/pub/telephony/asterisk/asterisk-$VER.tar.gz" \
		|| die "download failed (version $VER?)"
	mv "$TARBALL.part" "$TARBALL"
fi
TOP=$(set +o pipefail; tar tzf "$TARBALL" | head -1 | cut -d/ -f1)   # e.g. asterisk-24.1.0 (also for 24-current); head closes the pipe
REAL=${TOP#asterisk-}
TREE=$BASE/$TOP-patched
BUILD=1
if [ -e "$TREE" ]; then
	if [ "$FORCE" = 1 ]; then
		rm -rf "$TREE"
	elif [ "$INSTALL" = 1 ] && [ -f "$TREE/.compile-ok" ]; then
		BUILD=0
		say "$TREE is built and tested: installing it"
	else
		die "$TREE exists (--force rebuilds it; --install installs it if the build was complete)"
	fi
fi
if [ "$BUILD" = 1 ]; then
say "unpacking $TOP -> $TREE"
tmp=$(mktemp -d "$BASE/.unpack.XXXXXX")
tar xzf "$TARBALL" -C "$tmp"
mv "$tmp/$TOP" "$TREE"
rmdir "$tmp"

# --- 2. patches from GitHub
fetch() { # name branch
	if [ -d "$SRC/$1/.git" ]; then
		git -C "$SRC/$1" fetch -q origin "$2" && git -C "$SRC/$1" checkout -q "$2" && git -C "$SRC/$1" reset -q --hard "origin/$2"
	else
		git clone -q --branch "$2" "https://github.com/gongsearch/$1.git" "$SRC/$1"
	fi
	echo "   $1 $(git -C "$SRC/$1" log -1 --format='%h %ci %s' | cut -c1-90)"
}
say "patch sources"
fetch asterisk-amr asterisk-24
fetch asterisk-evs asterisk-24
fetch asterisk-codec-align main

# --- 3. apply (dry-run every step on a scratch copy first, then for real)
apply_layer() { # dir repo patches...
	local dir=$1 repo=$2; shift 2
	cp -r "$SRC/$repo/codecs" "$SRC/$repo/include" "$SRC/$repo/res" "$dir/"
	for p in "$@"; do
		if ! (cd "$dir" && patch -p0 --forward --batch -s < "$SRC/$repo/$p" > "$LOG/$TOP-$repo-$p.log" 2>&1); then
			echo "!! $repo/$p does not apply to $TOP:" >&2
			grep -E "FAILED|can't find|Reversed|rejects" "$LOG/$TOP-$repo-$p.log" | head -20 >&2
			return 1
		fi
		grep -E "offset|fuzz" "$LOG/$TOP-$repo-$p.log" | sed "s|^|   $repo/$p: |" | head -20 || true
	done
}
say "dry run of all patches"
check=$(mktemp -d "$BASE/.check.XXXXXX")
cp -a "$TREE/." "$check/"
if ! apply_layer "$check" asterisk-amr codec_amr.patch build_tools.patch \
	|| ! apply_layer "$check" asterisk-evs codec_evs.patch build_evs.patch; then
	rm -rf "$check"
	die "patches do not apply to $TOP - port them first (logs in $LOG); nothing was changed in $TREE"
fi
# fuzz can put a hunk into the wrong place: every file the patches touch must compile, which the build checks
rm -rf "$check"
say "applying patches"
apply_layer "$TREE" asterisk-amr codec_amr.patch build_tools.patch >/dev/null
apply_layer "$TREE" asterisk-evs codec_evs.patch build_evs.patch >/dev/null
cp "$SRC/asterisk-codec-align/res_codec_align.c" "$TREE/res/"

# --- 4. build
say "bootstrap, configure, build (log: $LOG/$TOP-build.log)"
cd "$TREE"
{
	./bootstrap.sh
	./configure --disable-xmldoc --with-jansson-bundled
	make menuselect.makeopts
	# take over the module selection of the live tree (new modules keep their defaults)
	LIVE=$(ls -d $BASE/asterisk-*-evs $BASE/asterisk-*-patched 2>/dev/null | grep -v "^$TREE$" | tail -1 || true)
	if [ -n "$LIVE" ] && [ -f "$LIVE/menuselect.makeopts" ]; then
		cp "$LIVE/menuselect.makeopts" menuselect.makeopts
		./menuselect/menuselect --check-deps menuselect.makeopts
	fi
	nice make -j"$(nproc)"
} > "$LOG/$TOP-build.log" 2>&1 || { tail -30 "$LOG/$TOP-build.log"; die "build failed"; }
echo "   libraries: $(grep -E "^(AMR_NB|AMR_WB_DECODER|AMR_WB_ENCODER|EVS)=" build_tools/menuselect-deps | tr '\n' ' ' || true)"
for m in codecs/codec_amr.so codecs/codec_evs.so res/res_format_attr_amr.so res/res_format_attr_evs.so res/res_codec_align.so; do
	[ -f "$m" ] || die "$m was not built (missing library? see $LOG/$TOP-build.log)"
done
warn=$(grep -E "codec_(amr|evs)|res_format_attr_(amr|evs)|res_codec_align|res_rtp_asterisk|codec_builtin" "$LOG/$TOP-build.log" | grep -c "warning:" || true)
[ "$warn" = 0 ] || echo "   note: $warn compiler warnings in the patched files (see the build log)"

# --- 5. tests: payload unit tests + loading the codec modules in a throw-away instance
say "unit tests"
t=$(mktemp -d)
gcc -O1 -Wno-unused-function -fsanitize=address,undefined -o "$t/test_amr" "$SRC/asterisk-amr/tests/test_amr.c" \
	-I"$TREE/codecs" -iquote "$TREE/include/asterisk" -lopencore-amrwb -lvo-amrwbenc -lopencore-amrnb -lm \
	&& "$t/test_amr" | tail -1
gcc -O1 -Wno-unused-function -fsanitize=address,undefined -o "$t/test_evs" "$SRC/asterisk-evs/tests/test_evs.c" \
	-iquote "$TREE/include/asterisk" -I/usr/include/3gpp-evs -l3gpp-evs -lm \
	&& "$t/test_evs" | tail -1
rm -rf "$t"
say "loading the codec modules in a throw-away instance"
iso() { # module
	local D; D=$(mktemp -d)
	mkdir -p "$D"/{etc,run,log,lib,spool}
	cp "$TREE/codecs/$1.so" "$D/"
	for m in res_sorcery_config res_format_attr_amr res_format_attr_evs codec_resample codec_g722; do
		cp "$TREE/res/$m.so" "$D/" 2>/dev/null || cp "$TREE/codecs/$m.so" "$D/" 2>/dev/null || true
	done
	printf '[directories]\nastetcdir => %s/etc\nastmoddir => %s\nastvarlibdir => %s/lib\nastdbdir => %s/lib\nastkeydir => %s/lib\nastdatadir => %s/lib\nastagidir => %s/lib\nastspooldir => %s/spool\nastrundir => %s/run\nastlogdir => %s/log\n' \
		"$D" "$D" "$D" "$D" "$D" "$D" "$D" "$D" "$D" "$D" > "$D/etc/asterisk.conf"
	printf '[modules]\nautoload=no\nload => res_sorcery_config.so\nload => res_format_attr_amr.so\nload => res_format_attr_evs.so\nload => codec_resample.so\nload => codec_g722.so\nload => %s.so\n' "$1" > "$D/etc/modules.conf"
	(cd "$D"; LD_LIBRARY_PATH="$TREE/main" timeout 25 "$TREE/main/asterisk" -C "$D/etc/asterisk.conf" -f -n -q > "$D/out.log" 2>&1 &)
	local ok=1 i
	for i in $(seq 1 20); do
		if [ -S "$D/run/asterisk.ctl" ] && "$TREE/main/asterisk" -C "$D/etc/asterisk.conf" -rx "module show like $1" 2>/dev/null | grep -q Running; then ok=0; break; fi
		sleep 1
	done
	"$TREE/main/asterisk" -C "$D/etc/asterisk.conf" -rx "core stop now" >/dev/null 2>&1 || true
	sleep 1; pkill -f "asterisk -C $D/etc" || true; rm -rf "$D"
	[ $ok = 0 ] && echo "   $1 loads (${i}s)" || die "$1 does not load or hangs - do not install"
}
iso codec_amr
iso codec_evs

date -Is > "$TREE/.compile-ok"
say "built: $TREE ($REAL)"
fi # BUILD
cd "$TREE"
[ "$INSTALL" = 1 ] || { echo "   install with: $0 $VER --install   (installs this tree, no rebuild)"; exit 0; }

# --- 6. install
n=$(asterisk -rx "core show channels count" 2>/dev/null | head -1 | cut -d" " -f1 || echo 0)
[ "${n:-0}" = 0 ] || die "$n active channels - try again later"
B=/root/asterisk-bak-$(date +%F-%H%M)-before-$REAL
say "backup -> $B"
mkdir -p "$B"
cp -a /usr/sbin/asterisk "$B/"
cp -a /usr/lib/asterisk/modules "$B/"
cp -a /usr/lib/libasterisk* "$B/" 2>/dev/null || true
say "make install"
make install > "$LOG/$TOP-install.log" 2>&1 || { tail -20 "$LOG/$TOP-install.log"; die "make install failed"; }
MAJOR=${REAL%%.*}
OPUS=$BASE/codec_opus-$MAJOR
if [ ! -f "$OPUS/codec_opus.so" ]; then
	say "codec_opus for Asterisk $MAJOR"
	mkdir -p "$OPUS"
	curl -fsS "https://downloads.digium.com/pub/telephony/codec_opus/asterisk-$MAJOR.0/x86-64/codec_opus-$MAJOR.0-current-x86_64.tar.gz" \
		| tar xz -C "$OPUS" --strip-components=1 || echo "   !! codec_opus for $MAJOR not available - Opus transcoding will be missing"
fi
[ -f "$OPUS/codec_opus.so" ] && install -m755 "$OPUS/codec_opus.so" /usr/lib/asterisk/modules/
say "restart"
systemctl restart asterisk
sleep 10
systemctl is-active asterisk
asterisk -rx "core show version"
asterisk -rx "module show like amr" | tail -1
asterisk -rx "module show like evs" | grep -c Running | sed 's/^/   evs modules running: /'
asterisk -rx "module show like codec_align" | tail -1
asterisk -rx "pjsip show registrations" | grep -E "Registered|Rejected|Unregistered|Failed" || true
echo "   rollback: cp -a $B/asterisk /usr/sbin/ && cp -a $B/modules/. /usr/lib/asterisk/modules/ && systemctl restart asterisk"
