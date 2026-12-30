#!/bin/bash
# Eigenstaendiges Bauskript fuer ein gewoehnliches Debian 12 (bookworm, amd64).
# Keine Abhaengigkeit von spezieller Bau-Infrastruktur oder proprietaerer Firmware.
#
# Aufruf:
#   ./build.sh deps       # Prueft benoetigte Debian-12-Pakete
#   ./build.sh public     # Baut das oeffentliche Festplatten-/OTA-Abbild (<slug>-<ver>-public.zst)
#   ./build.sh usb        # Baut zusaetzlich das bootfaehige USB-Stick-Abbild (<slug>-<ver>-usb.img)
#   ./build.sh sources    # Baut das GPL-Quelltextarchiv (<slug>-<ver>-quellen.tar.xz)
#   ./build.sh all        # Baut public + usb + sources + SHA256SUMS
#   ./build.sh check      # Fuehrt Unit-Tests, Datenschutz-/Lizenzpruefung & Doppelbau aus
set -euo pipefail

export PATH="$PATH:/usr/sbin:/sbin"
export LC_ALL=C
export LANG=C
export TZ=UTC
export SOURCE_DATE_EPOCH=0
export ZERO_AR_DATE=1
export GOPROXY=off
export CGO_ENABLED=0

ROOT=$(cd "$(dirname "$0")" && pwd)
SRC="$ROOT/src"
OUT_DIR=${OUT_DIR:-$ROOT/out}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 4)}
CACHE_DIR=${BUILD_CACHE_DIR:-$ROOT/.cache}
CMD=${1:-all}

# Produktname, Version und Adresse ausschliesslich aus produkt.json laden
eval "$(python3 -B -c '
import json, shlex, pathlib
p = json.loads(pathlib.Path("'"$ROOT/produkt.json"'").read_text(encoding="utf-8"))
for k in ("name", "slug", "subtitle", "version", "repo", "daten_dir", "daten_branch"):
    print(f"PROD_{k.upper()}={shlex.quote(str(p[k]))}")
')"

PUBLIC_IMG="${PROD_SLUG}-${PROD_VERSION}-public.zst"
USB_IMG="${PROD_SLUG}-${PROD_VERSION}-usb.img"
SOURCES_TAR="${PROD_SLUG}-${PROD_VERSION}-quellen.tar.xz"

check_deps() {
  local missing=()
  for bin in gcc g++ make patch pkg-config msgfmt strip readelf go python3 zstd gzip xz \
             busybox blkid blockdev ethtool e2fsck dumpe2fs fsck.fat sfdisk mkfs.fat mke2fs \
             syslinux mcopy mattrib mmd localedef nasm; do
    command -v "$bin" >/dev/null 2>&1 || missing+=("$bin")
  done
  for pc in freetype2 fontconfig libxml-2.0 libpng libcap zlib; do
    pkg-config --exists "$pc" 2>/dev/null || missing+=("pkg-config:$pc")
  done
  local kimg
  kimg=$(find_kernel_image || true)
  [[ -n "$kimg" ]] || missing+=("linux-image-amd64 (/boot/vmlinuz-*)")
  [[ -f /usr/share/fonts/truetype/lato/Lato-Regular.ttf ]] || missing+=("fonts-lato")
  [[ -f /usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf ]] || missing+=("fonts-dejavu-core")
  [[ -f /etc/ssl/certs/ca-certificates.crt ]] || missing+=("ca-certificates")

  if [[ ${#missing[@]} -gt 0 ]]; then
    echo "FEHLER: Fehlende Debian-12-Abhaengigkeiten:" >&2
    printf '  - %s\n' "${missing[@]}" >&2
    echo "Installation unter Debian 12 (bookworm):" >&2
    echo "  apt-get update && apt-get install -y build-essential pkg-config gettext patch python3 \\" >&2
    echo "    golang-go libfreetype-dev libfontconfig-dev libjpeg-dev libpng-dev libxml2-dev \\" >&2
    echo "    libcap-dev zlib1g-dev zstd xz-utils cpio nasm busybox util-linux fdisk ethtool e2fsprogs \\" >&2
    echo "    dosfstools syslinux syslinux-common mtools ca-certificates fonts-lato fonts-dejavu-core \\" >&2
    echo "    locales linux-image-amd64 dpkg-dev" >&2
    exit 1
  fi
  echo "[deps] Alle Debian-12-Bauabhaengigkeiten vorhanden (Kernel: $kimg, Go: $(go version | awk '{print $3}'))"
}

find_kernel_image() {
  local cand
  for cand in /boot/vmlinuz-6.1.*-amd64 /boot/vmlinuz-*-amd64; do
    if [[ -r "$cand" ]]; then
      echo "$cand"
      return 0
    fi
  done
  return 1
}

find_kernel_modules_dir() {
  local kimg="$1"
  local kver="${kimg#/boot/vmlinuz-}"
  if [[ -d "/lib/modules/$kver/kernel" ]]; then
    echo "/lib/modules/$kver/kernel"
    return 0
  fi
  for d in /lib/modules/*/kernel; do
    if [[ -d "$d" ]]; then
      echo "$d"
      return 0
    fi
  done
  return 1
}

copy_kernel_module() {
  local kmod_root="$1"
  local mod_name="$2"
  local dst_dir="$3"
  local required="${4:-0}"
  local found
  found=$(find "$kmod_root" -type f \( -name "$mod_name" -o -name "${mod_name}.xz" -o -name "${mod_name}.zst" \) | head -n 1 || true)
  if [[ -z "$found" ]]; then
    if [[ "$required" == "1" ]]; then
      echo "FEHLER: Pflicht-Kernelmodul $mod_name nicht in $kmod_root gefunden" >&2
      exit 1
    fi
    return 0
  fi
  case "$found" in
    *.xz)  xz -dc "$found" >"$dst_dir/$mod_name" ;;
    *.zst) zstd -dc -q "$found" >"$dst_dir/$mod_name" ;;
    *)     cp -f "$found" "$dst_dir/$mod_name" ;;
  esac
  chmod 0644 "$dst_dir/$mod_name"
}

build_minimal_reel_media() {
  local dst_bin="$1"
  local dst_doc="$2"
  local cached="$CACHE_DIR/reel-media"
  local cached_lic="$CACHE_DIR/COPYING.LGPLv2.1"

  if [[ -x "${REEL_MEDIA_BIN:-}" ]]; then
    cp -f "$REEL_MEDIA_BIN" "$dst_bin"
    chmod 0755 "$dst_bin"
    cp -f "$ROOT/LICENSES/LGPL-2.1.txt" "$dst_doc"
    return 0
  fi

  if [[ -x "$cached" && -f "$cached_lic" ]]; then
    cp -f "$cached" "$dst_bin"
    cp -f "$cached_lic" "$dst_doc"
    chmod 0755 "$dst_bin"
    return 0
  fi

  echo "[build] Baue minimales LGPL-ffmpeg (reel-media) aus Debian-12-Quellpaket..."
  mkdir -p "$CACHE_DIR"
  local ffwork
  ffwork=$(mktemp -d "${TMPDIR:-/tmp}/reel-media-XXXXXX")
  trap 'rm -rf "'"$ffwork"'"' RETURN

  if [[ -n "${FFMPEG_SRC_DIR:-}" && -f "$FFMPEG_SRC_DIR/configure" ]]; then
    cp -a "$FFMPEG_SRC_DIR/." "$ffwork/src/"
  else
    # Debian-12 deb-src aktivieren falls apt-get source genutzt wird
    (
      cd "$ffwork"
      if ! apt-get source --download-only ffmpeg >/dev/null 2>&1; then
        if [[ "$(id -u)" == "0" ]]; then
          apt-get update -qq >/dev/null 2>&1 || true
        fi
        apt-get source --download-only ffmpeg || {
          echo "FEHLER: Konnte Debian-12-Quellpaket 'ffmpeg' nicht laden (deb-src aktivieren oder FFMPEG_SRC_DIR setzen)" >&2
          exit 1
        }
      fi
      dpkg-source -x ffmpeg_*.dsc "$ffwork/src" >/dev/null
    )
  fi

  (
    cd "$ffwork/src"
    ./configure \
      --disable-autodetect --disable-doc --disable-debug --disable-stripping \
      --disable-shared --enable-static --disable-network --enable-x86asm \
      --disable-everything --disable-avdevice --disable-postproc \
      --disable-ffprobe --disable-ffplay --disable-swscale --disable-iconv \
      --enable-ffmpeg \
      --enable-protocol='pipe,file' \
      --enable-demuxer=mpegts \
      --enable-muxer='mpegts,mp2,adts,mp4,hls' \
      --enable-decoder='h264,aac,aac_latm,mp2,mp3,ac3' \
      --enable-encoder='mp2,aac' \
      --enable-parser='aac,aac_latm,h264,mpegaudio,ac3' \
      --enable-bsf='extract_extradata,h264_mp4toannexb,aac_adtstoasc' \
      --enable-filter='aresample,aformat,volume,anull,asetpts' \
      --extra-cflags="-march=x86-64 -mtune=generic -ffile-prefix-map=$ffwork/src=." \
      --extra-ldflags="-Wl,--build-id=none" >/dev/null
    make -j"$JOBS" -s ffmpeg
    strip --strip-all -o "$cached" ffmpeg
    cp -f COPYING.LGPLv2.1 "$cached_lic"
  )
  cp -f "$cached" "$dst_bin"
  cp -f "$cached_lic" "$dst_doc"
  chmod 0755 "$dst_bin"
}

populate_common_stage() {
  local stage="$1"
  local bdir="$2"
  local tools="$3"
  local kimg="$4"
  local kmod_root="$5"

  mkdir -p "$bdir" "$tools" \
    "$stage"/{bin,sbin,dev,proc,sys,tmp,run,root,aufnahme,modules/nas,fw,lib64} \
    "$stage"/lib/x86_64-linux-gnu \
    "$stage"/usr/{bin,sbin,lib/vdr,lib/locale,lib/gconv,share/fonts,share/doc/ffmpeg,share/locale/de_DE/LC_MESSAGES} \
    "$stage"/etc/{ssl/certs,vdr-daten,vdr/themes,vdr/plugins/epgsearch,vdr/plugins/streamdev-server}

  # Produktmetadaten & Themes ausschliesslich aus produkt.json + signal.json erzeugen
  python3 -B "$SRC/design/generate.py" --produkt "$ROOT/produkt.json" --emit-build "$bdir/produkt"
  local prod_inc="$bdir/produkt"
  local go_prod_ldflags
  go_prod_ldflags=$(cat "$bdir/produkt/go_ldflags.txt")

  printf '#!/bin/sh\nexec pkg-config "$@" freetype2\n' >"$tools/freetype-config"
  chmod +x "$tools/freetype-config"
  export PATH="$tools:$PATH"

  local prefix_flags="-ffile-prefix-map=$bdir=. -ffile-prefix-map=$ROOT=."
  local common_cflags="-O2 -fPIC -Wall $prefix_flags"
  local common_cxxflags="-O2 -fPIC -Wall -Wno-parentheses $prefix_flags"
  local common_ldflags="-Wl,--build-id=none"

  echo "[build] 1/9 VDR 2.8.4 (+ Patches)..."
  cp -a "$SRC/vdr/src" "$bdir/vdr"
  for pf in "$SRC/vdr/patches/"*.patch; do
    [[ -f "$pf" ]] || continue
    patch -d "$bdir/vdr" -p1 --batch -s <"$pf"
  done
  (
    cd "$bdir/vdr"
    make -j"$JOBS" -s \
      LOCDIR=/usr/share/locale RESDIR=/run/vdr/cfg LIBDIR=/usr/lib/vdr \
      VIDEODIR=/run/vdr/video CONFDIR=/run/vdr/cfg CACHEDIR=/run/vdr/cache \
      ARGSDIR=/etc/vdr/conf.d \
      CFLAGS="$common_cflags" CXXFLAGS="$common_cxxflags" LDFLAGS="$common_ldflags" \
      ARFLAGS="crD" vdr include-dir vdr.pc
    msgfmt -o "$stage/usr/share/locale/de_DE/LC_MESSAGES/vdr.mo" po/de_DE.po
    strip --strip-all -o "$stage/usr/bin/vdr" vdr
  )
  local vdr_inc="$bdir/vdr/include"
  local vdr_dir="$bdir/vdr"

  echo "[build] 2/9 libnetceiver & preflight..."
  cp -a "$SRC/netceiver/libnetceiver" "$bdir/libnetceiver"
  for pf in "$SRC/netceiver/libnetceiver-patches/"*.patch; do
    [[ -f "$pf" ]] || continue
    patch -d "$bdir/libnetceiver" -p1 --batch -s <"$pf"
  done
  (
    cd "$bdir/libnetceiver/lib"
    CFLAGS="$common_cflags" LDFLAGS="$common_ldflags" \
    make -j"$JOBS" -s \
      XML_INC="$(pkg-config --cflags libxml-2.0)" \
      XML_LIB="$(pkg-config --libs libxml-2.0)" \
      ARFLAGS="crD" libnetceiver.so.1.0.0
    strip --strip-unneeded -o "$stage/lib/x86_64-linux-gnu/libnetceiver.so.1" libnetceiver.so.1.0.0
  )
  mkdir -p "$bdir/netcv-pkg/include/netcv" "$bdir/netcv-pkg/lib/pkgconfig"
  cp -f "$bdir/libnetceiver/lib/"*.h "$bdir/netcv-pkg/include/netcv/"
  ln -sf netcv "$bdir/netcv-pkg/include/libnetceiver"
  ln -sf "$stage/lib/x86_64-linux-gnu/libnetceiver.so.1" "$bdir/netcv-pkg/lib/libnetceiver.so"
  cat >"$bdir/netcv-pkg/lib/pkgconfig/libnetceiver.pc" <<EOF
prefix=$bdir/netcv-pkg
libdir=\${prefix}/lib
includedir=\${prefix}/include
Name: libnetceiver
Description: NetCeiver client library
Version: 1.0.0
Libs: -L\${libdir} -lnetceiver
Cflags: -I\${includedir} -I\${includedir}/netcv
EOF

  cp -a "$SRC/netceiver/preflight" "$bdir/preflight"
  for pf in "$SRC/netceiver/patches/"*.patch; do
    [[ -f "$pf" ]] || continue
    patch -d "$bdir/preflight" -p1 --batch -s <"$pf"
  done
  (
    cd "$bdir/preflight"
    gcc $common_cflags $(pkg-config --cflags libxml-2.0 zlib) \
      preflight.c $common_ldflags $(pkg-config --libs libxml-2.0 zlib) -o preflight
    strip --strip-all -o "$stage/usr/bin/preflight" preflight
  )

  echo "[build] 3/9 ehd-ctl, ehd-replay, avgpanel, watchdog, bootctl..."
  local hdshm_inc="$SRC/ehd/upstream/hdshm3/src/include"
  local hdshm_src="$SRC/ehd/hdshm"
  cp -a "$SRC/ehd/src" "$bdir/ehd"
  for pf in "$SRC/ehd/patches/"*.patch; do
    [[ -f "$pf" ]] || continue
    patch -d "$bdir/ehd" -p1 --batch --fuzz=0 -s <"$pf"
  done
  gcc $common_cflags -Wextra -I"$hdshm_inc" -I"$hdshm_src" \
    "$bdir/ehd/ehd_ctl.c" "$hdshm_src/hdshmlib_pci.c" "$hdshm_src/hdchannel_safe.c" "$hdshm_src/hdshm_edid.c" \
    $common_ldflags $(pkg-config --libs libpng) -lpthread -o "$bdir/ehd-ctl"
  strip --strip-all -o "$stage/usr/bin/ehd-ctl" "$bdir/ehd-ctl"

  gcc $common_cflags -Wextra -I"$hdshm_inc" -I"$hdshm_src" \
    "$bdir/ehd/ehd_replay.c" "$hdshm_src/hdshmlib_pci.c" "$hdshm_src/hdchannel_safe.c" \
    $common_ldflags -lpthread -o "$bdir/ehd-replay"
  strip --strip-all -o "$stage/usr/bin/ehd-replay" "$bdir/ehd-replay"

  cp -a "$SRC/panel" "$bdir/panel"
  (
    cd "$bdir/panel"
    make -j"$JOBS" -s CC=gcc CFLAGS="$common_cflags -Wextra -Wshadow -std=gnu11" LDFLAGS="$common_ldflags" avgpanel
    strip --strip-all -o "$stage/usr/bin/avgpanel" avgpanel
  )

  gcc $common_cflags -Wextra -Werror -std=gnu11 "$SRC/watchdog/avg_watchdog.c" $common_ldflags -o "$bdir/avg-watchdog"
  strip --strip-all -o "$stage/usr/bin/avg-watchdog" "$bdir/avg-watchdog"
  gcc $common_cflags -Wextra -std=gnu11 "$SRC/watchdog/avg_lock.c" $common_ldflags -o "$bdir/avg-lock"
  strip --strip-all -o "$stage/usr/bin/avg-lock" "$bdir/avg-lock"
  gcc $common_cflags -Wextra -Werror -std=gnu11 "$SRC/bootctl/avg_bootctl.c" $common_ldflags -o "$bdir/avg-bootctl"
  strip --strip-all -o "$stage/usr/bin/avg-bootctl" "$bdir/avg-bootctl"

  echo "[build] 4/9 Go-Programme (avg-migrate-std, avgphone)..."
  (
    cd "$SRC/migrate"
    go build -trimpath -buildvcs=false -ldflags="-s -w -buildid=" -o "$stage/usr/bin/avg-migrate-std" .
  )
  (
    cd "$SRC/avgphone"
    go build -trimpath -buildvcs=false -ldflags="-s -w -buildid= $go_prod_ldflags" -o "$stage/usr/bin/avgphone" .
  )

  local vdr_plug_cxx="$common_cxxflags -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -D_LARGEFILE_SOURCE -D_LARGEFILE64_SOURCE -I$vdr_inc -I$prod_inc"

  echo "[build] 5/9 Plugin reelbox..."
  cp -a "$SRC/plugins/reelbox/src" "$bdir/reelbox"
  for pf in "$SRC/plugins/reelbox/patches/"*.patch; do
    [[ -f "$pf" ]] || continue
    patch -d "$bdir/reelbox" -p1 --batch -s <"$pf"
  done
  (
    cd "$bdir/reelbox"
    PKG_CONFIG_PATH="$vdr_dir:/usr/lib/x86_64-linux-gnu/pkgconfig:/usr/lib/pkgconfig" \
    CPLUS_INCLUDE_PATH="$vdr_inc" \
    make -j"$JOBS" -s VDRDIR="$vdr_dir" BSPSHM="$SRC/ehd/upstream/bspshm" \
      HDSHM="$SRC/ehd/upstream/hdshm3/src" HDSHM_PROBE="$SRC/ehd/hdshm" \
      PROBE_NO_LEGACY_AV=1 CXXFLAGS="$vdr_plug_cxx" LDFLAGS="$common_ldflags" libvdr-reelbox.so
    strip --strip-unneeded -o "$stage/usr/lib/vdr/libvdr-reelbox.so.14" libvdr-reelbox.so
    msgfmt -o "$stage/usr/share/locale/de_DE/LC_MESSAGES/vdr-reelbox.mo" po/de_DE.po
  )

  echo "[build] 6/9 Plugin mcli..."
  cp -a "$SRC/plugins/mcli/src" "$bdir/mcli"
  for pf in "$SRC/plugins/mcli/patches/"*.patch; do
    [[ -f "$pf" ]] || continue
    patch -d "$bdir/mcli" -p1 --batch -s <"$pf"
  done
  (
    cd "$bdir/mcli"
    PKG_CONFIG_PATH="$bdir/netcv-pkg/lib/pkgconfig:$vdr_dir:/usr/lib/x86_64-linux-gnu/pkgconfig:/usr/lib/pkgconfig" \
    make -j"$JOBS" -s VDRDIR="$vdr_dir" CFLAGS="$common_cflags" CXXFLAGS="$vdr_plug_cxx" LDFLAGS="$common_ldflags" \
      XML_INC="$(pkg-config --cflags libxml-2.0)" XML_LIB="$(pkg-config --libs libxml-2.0)" libvdr-mcli.so
    strip --strip-unneeded -o "$stage/usr/lib/vdr/libvdr-mcli.so.14" libvdr-mcli.so
    msgfmt -o "$stage/usr/share/locale/de_DE/LC_MESSAGES/vdr-mcli.mo" po/de_DE.po
  )

  echo "[build] 7/9 Plugins skinavg, tvguide, avgweb, avgsetup..."
  cp -a "$SRC/plugins/skinavg/src" "$bdir/skinavg"
  (
    cd "$bdir/skinavg"
    make -j"$JOBS" -s VDRINC="$vdr_inc" \
      CXXFLAGS="$vdr_plug_cxx -Wextra -std=gnu++17 -DPLUGIN_NAME_I18N='\"skinavg\"'" \
      LDFLAGS="$common_ldflags" libvdr-skinavg.so.14
    strip --strip-unneeded -o "$stage/usr/lib/vdr/libvdr-skinavg.so.14" libvdr-skinavg.so.14
  )
  cp -f "$bdir/produkt/avg-reelbox.theme" "$bdir/produkt/avg-default.theme" "$stage/etc/vdr/themes/"

  cp -a "$SRC/plugins/tvguide/src" "$bdir/tvguide"
  for pf in "$SRC/plugins/tvguide/patches/"*.patch; do
    [[ -f "$pf" ]] || continue
    patch -d "$bdir/tvguide" -p1 --batch -s <"$pf"
  done
  (
    cd "$bdir/tvguide"
    make -j"$JOBS" -s IMAGELIB=none CXXFLAGS="$vdr_plug_cxx -std=gnu++17" \
      LDFLAGS="$common_ldflags" INCLUDES="" LIBS="" libvdr-tvguide.so
    strip --strip-unneeded -o "$stage/usr/lib/vdr/libvdr-tvguide.so.14" libvdr-tvguide.so
  )
  cp -f "$bdir/produkt/tvguide-reelbox.theme" "$bdir/produkt/tvguide-default.theme" "$stage/etc/vdr/themes/"

  cp -a "$SRC/plugins/avgweb/src" "$bdir/avgweb"
  (
    cd "$bdir/avgweb"
    make -j"$JOBS" -s VDRINC="$vdr_inc" CXXFLAGS="$vdr_plug_cxx -Wextra -Werror -std=gnu++17 -DPLUGIN_NAME_I18N='\"avgweb\"'" \
      LDFLAGS="$common_ldflags" libvdr-avgweb.so.14
    strip --strip-unneeded -o "$stage/usr/lib/vdr/libvdr-avgweb.so.14" libvdr-avgweb.so.14
  )

  cp -a "$SRC/plugins/avgsetup/src" "$bdir/avgsetup"
  (
    cd "$bdir/avgsetup"
    make -j"$JOBS" -s VDRINC="$vdr_inc" CXXFLAGS="$vdr_plug_cxx -Wextra -Werror -std=gnu++17 -DPLUGIN_NAME_I18N='\"avgsetup\"'" \
      LDFLAGS="$common_ldflags" libvdr-avgsetup.so.14
    strip --strip-unneeded -o "$stage/usr/lib/vdr/libvdr-avgsetup.so.14" libvdr-avgsetup.so.14
  )

  echo "[build] 8/9 Plugins epgsearch, osdteletext, femon, streamdev-server..."
  cp -a "$SRC/plugins/epgsearch/src" "$bdir/epgsearch"
  (
    cd "$bdir/epgsearch"
    make -j"$JOBS" -s VDRDIR="$vdr_dir" AUTOCONFIG=0 \
      CXXFLAGS="$vdr_plug_cxx" INCLUDES="-I$vdr_inc" LDFLAGS="$common_ldflags" libvdr-epgsearch.so
    strip --strip-unneeded -o "$stage/usr/lib/vdr/libvdr-epgsearch.so.14" libvdr-epgsearch.so
    msgfmt -o "$stage/usr/share/locale/de_DE/LC_MESSAGES/vdr-epgsearch.mo" po/de_DE.po
  )
  cp -f "$SRC/plugins/epgsearch/cfg/epgsearchmenu.conf" "$stage/etc/vdr/plugins/epgsearch/epgsearchmenu.conf"

  cp -a "$SRC/plugins/osdteletext/src" "$bdir/osdteletext"
  for pf in "$SRC/plugins/osdteletext/patches/"*.patch; do
    [[ -f "$pf" ]] || continue
    patch -d "$bdir/osdteletext" -p1 --batch -s <"$pf"
  done
  (
    cd "$bdir/osdteletext"
    make -j"$JOBS" -s VDRDIR="$vdr_dir" CXXFLAGS="$vdr_plug_cxx" INCLUDES="-I$vdr_inc" LDFLAGS="$common_ldflags" libvdr-osdteletext.so
    strip --strip-unneeded -o "$stage/usr/lib/vdr/libvdr-osdteletext.so.14" libvdr-osdteletext.so
    msgfmt -o "$stage/usr/share/locale/de_DE/LC_MESSAGES/vdr-osdteletext.mo" po/de_DE.po
  )

  cp -a "$SRC/plugins/femon/src" "$bdir/femon"
  for pf in "$SRC/plugins/femon/patches/"*.patch; do
    [[ -f "$pf" ]] || continue
    patch -d "$bdir/femon" -p1 --batch -s <"$pf"
  done
  (
    cd "$bdir/femon"
    make -j"$JOBS" -s VDRDIR="$vdr_dir" CXXFLAGS="$vdr_plug_cxx" INCLUDES="-I$vdr_inc" LDFLAGS="$common_ldflags" \
      DEFINES='-DPLUGIN_NAME_I18N="\"femon\""' libvdr-femon.so
    strip --strip-unneeded -o "$stage/usr/lib/vdr/libvdr-femon.so.14" libvdr-femon.so
    msgfmt -o "$stage/usr/share/locale/de_DE/LC_MESSAGES/vdr-femon.mo" po/de_DE.po
  )

  cp -a "$SRC/plugins/streamdev/src" "$bdir/streamdev"
  for pf in "$SRC/plugins/streamdev/patches/"*.patch; do
    [[ -f "$pf" ]] || continue
    patch -d "$bdir/streamdev" -p1 --batch -s <"$pf"
  done
  (
    cd "$bdir/streamdev"
    make -j"$JOBS" -s VDRDIR="$vdr_dir" CFLAGS="$common_cflags -D_GNU_SOURCE -I$vdr_inc" \
      CXXFLAGS="$vdr_plug_cxx" LDFLAGS="$common_ldflags" ARFLAGS="crD" server
    strip --strip-unneeded -o "$stage/usr/lib/vdr/libvdr-streamdev-server.so.14" server/libvdr-streamdev-server.so
    if [[ -f "$bdir/streamdev/server/po/de_DE.po" ]]; then
      msgfmt -o "$stage/usr/share/locale/de_DE/LC_MESSAGES/vdr-streamdev-server.mo" "$bdir/streamdev/server/po/de_DE.po"
    fi
  )

  echo "[build] 9/9 Debian-12-Laufzeitkomponenten (BusyBox, Kernelmodule, Schriften, Locale, reel-media)..."
  build_minimal_reel_media "$stage/usr/bin/reel-media" "$stage/usr/share/doc/ffmpeg/COPYING.LGPLv2.1"

  cp -f "$(command -v busybox)" "$stage/usr/bin/busybox"
  cp -f "$(command -v blockdev)" "$stage/usr/sbin/blockdev"
  cp -f "$(command -v blkid)" "$stage/usr/sbin/blkid"
  cp -f "$(command -v ethtool)" "$stage/usr/sbin/ethtool"
  cp -f "$(command -v e2fsck)" "$stage/usr/sbin/e2fsck"
  cp -f "$(command -v dumpe2fs)" "$stage/usr/sbin/dumpe2fs"
  cp -f "$(command -v fsck.fat)" "$stage/usr/sbin/fsck.fat"
  cp -f /usr/share/fonts/truetype/lato/Lato-Regular.ttf "$stage/usr/share/fonts/"
  cp -f /usr/share/fonts/truetype/lato/Lato-Heavy.ttf "$stage/usr/share/fonts/"
  cp -f /usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf "$stage/usr/share/fonts/"
  cp -f /etc/ssl/certs/ca-certificates.crt "$stage/etc/ssl/certs/ca-certificates.crt"

  # Locale de_DE.utf8 & minimale gconv-Tabellen aus Debian 12
  localedef --no-archive -i de_DE -f UTF-8 "$stage/usr/lib/locale/de_DE.utf8"
  local gconv_src="/usr/lib/x86_64-linux-gnu/gconv"
  cp -f "$gconv_src/gconv-modules" "$stage/usr/lib/gconv/"
  [[ -d "$gconv_src/gconv-modules.d" ]] && cp -a "$gconv_src/gconv-modules.d" "$stage/usr/lib/gconv/"
  for gc in ISO8859-1.so ISO8859-2.so ISO8859-5.so ISO8859-7.so ISO8859-9.so ISO8859-15.so ISO6937.so CP1252.so IBM850.so IBM437.so UTF-16.so UNICODE.so; do
    [[ -f "$gconv_src/$gc" ]] && cp -f "$gconv_src/$gc" "$stage/usr/lib/gconv/"
  done

  # Rootfs & Produktkonfiguration kopieren
  cp -a "$SRC/rootfs/." "$stage/"
  cp -f "$ROOT/daten/anbieter.json" "$ROOT/daten/reihenfolgen.json" "$stage/etc/vdr-daten/"
  cp -f "$bdir/produkt/quelle.json" "$stage/etc/vdr-daten/quelle.json"
  cp -f "$bdir/produkt/version" "$stage/etc/vdr-version"
  cp -f "$bdir/produkt/produkt.env" "$stage/etc/produkt.env"
  cp -f "$bdir/produkt/produkt.json" "$stage/etc/produkt.json"
  printf 'std-public\n' >"$stage/etc/avg.variant"
  : >"$stage/etc/vdr/channels.conf.default"

  # Kernelmodule aus Debian 12 /lib/modules/<kver>
  for m in watchdog.ko sp5100_tco.ko iTCO_vendor_support.ko iTCO_wdt.ko softdog.ko \
           reed_solomon.ko ramoops.ko; do
    copy_kernel_module "$kmod_root" "$m" "$stage/modules" 0
  done
  while read -r m; do
    [[ -n "$m" && "$m" != \#* ]] || continue
    copy_kernel_module "$kmod_root" "$m" "$stage/modules" 0
  done <"$stage/etc/modules"

  # NAS-On-Demand-Module (SMB 3.1.1 & NFS 4.1)
  cat >"$stage/modules/nas/smb.load" <<'EOF'
nls_utf8.ko
sha512_generic.ko
gf128mul.ko
ghash-generic.ko
ecb.ko
cmac.ko
ctr.ko
ccm.ko
gcm.ko
netfs.ko
fscache.ko
dns_resolver.ko
cifs_md4.ko
cifs_arc4.ko
cifs.ko
EOF
  cat >"$stage/modules/nas/nfs.load" <<'EOF'
netfs.ko
fscache.ko
sunrpc.ko
grace.ko
lockd.ko
nfs.ko
dns_resolver.ko
nfsv4.ko
EOF
  for m in $(sort -u "$stage/modules/nas/smb.load" "$stage/modules/nas/nfs.load"); do
    copy_kernel_module "$kmod_root" "$m" "$stage/modules/nas" 0
  done

  chmod 0755 "$stage/init" "$stage/panic.sh" "$stage/dhcp.sh" \
    "$stage/usr/bin/"* "$stage/usr/sbin/"*
  chmod 0600 "$stage/etc/shadow"
}

build_public_and_usb() {
  local want_usb="$1"
  local out="$2"
  check_deps

  local kimg kmod_root
  kimg=$(find_kernel_image)
  kmod_root=$(find_kernel_modules_dir "$kimg")

  local work
  work=$(mktemp -d "${TMPDIR:-/tmp}/${PROD_SLUG}-build-XXXXXX")
  trap 'rm -rf "'"$work"'"' RETURN

  local stage="$work/stage"
  local bdir="$work/b"
  local tools="$work/tools"
  populate_common_stage "$stage" "$bdir" "$tools" "$kimg" "$kmod_root"

  mkdir -p "$out"
  cp -f "$kimg" "$out/linux"
  (cd "$out" && sha256sum linux >linux.sha256)

  # 1. Oeffentliches Festplatten-/OTA-Abbild packen (strikt ohne sfdisk/mke2fs/mkfs.fat/karte.bin/SSH)
  python3 -B "$SRC/pack/pack_image.py" \
    --stage "$stage" \
    --kind public \
    --output "$out/$PUBLIC_IMG" \
    --report "$out/groesse-public.txt"

  if [[ "$want_usb" == "1" ]]; then
    echo "[build] Erstelle USB-Live- & Installationsabbild ($USB_IMG)..."
    local usb_stage="$work/stage-usb"
    cp -a "$stage" "$usb_stage"
    rm -f "$usb_stage/etc/checks"

    # USB-Installationswerkzeuge (NUR im USB-Abbild, niemals im Festplattenabbild!)
    local hdshm_inc="$SRC/ehd/upstream/hdshm3/src/include"
    local hdshm_src="$SRC/ehd/hdshm"
    gcc -O2 -Wall -Wextra "-ffile-prefix-map=$ROOT=." -Wl,--build-id=none \
      -I"$hdshm_inc" -I"$hdshm_src" \
      "$SRC/usb/ehd_osd_blit.c" "$hdshm_src/hdshmlib_pci.c" "$hdshm_src/hdchannel_safe.c" \
      -lpthread -o "$bdir/ehd-osd-blit"
    strip --strip-all -o "$usb_stage/usr/bin/ehd-osd-blit" "$bdir/ehd-osd-blit"

    (
      cd "$SRC/usb/installer"
      local inst_ld="-X 'main.prodName=$PROD_NAME' -X 'main.prodSlug=$PROD_SLUG' -X 'main.prodSubtitle=$PROD_SUBTITLE' -X 'main.prodVersion=$PROD_VERSION' -X 'main.prodRepo=$PROD_REPO' -X 'main.prodDatenDir=$PROD_DATEN_DIR' -X 'main.prodDatenBranch=$PROD_DATEN_BRANCH'"
      go build -trimpath -buildvcs=false -ldflags="-s -w -buildid= $inst_ld" -o "$usb_stage/usr/bin/usb-installer" .
    )

    cp -f "$SRC/usb/init-usb" "$usb_stage/init-usb"
    chmod 0755 "$usb_stage/init-usb" "$usb_stage/usr/bin/usb-installer" "$usb_stage/usr/bin/ehd-osd-blit"

    # Partitionierungs- & Bootloader-Werkzeuge fuer die Zielplatte (aus Debian 12)
    cp -f "$(command -v sfdisk)" "$usb_stage/usr/sbin/sfdisk"
    cp -f "$(command -v mkfs.fat)" "$usb_stage/usr/sbin/mkfs.fat"
    cp -f "$(command -v mke2fs)" "$usb_stage/usr/sbin/mke2fs"
    cp -f "$(command -v syslinux)" "$usb_stage/usr/bin/syslinux"
    local mtools_real
    mtools_real=$(readlink -f "$(command -v mcopy)")
    cp -f "$mtools_real" "$usb_stage/usr/bin/mtools"
    ln -sf /usr/bin/mtools "$usb_stage/usr/bin/mcopy"
    ln -sf /usr/bin/mtools "$usb_stage/usr/bin/mattrib"
    ln -sf /usr/bin/mtools "$usb_stage/usr/bin/mmd"
    mkdir -p "$usb_stage/usr/share/syslinux"
    local mbr_src="/usr/lib/SYSLINUX/mbr.bin"
    [[ -f "$mbr_src" ]] || mbr_src="/usr/lib/syslinux/mbr/mbr.bin"
    cp -f "$mbr_src" "$usb_stage/usr/share/syslinux/mbr.bin"

    # Zusaetzliche USB-/Tastatur-/JFS-Kernelmodule fuer das USB-Abbild
    while read -r m; do
      [[ -n "$m" && "$m" != \#* ]] || continue
      copy_kernel_module "$kmod_root" "$m" "$usb_stage/modules" 0
    done <"$usb_stage/etc/modules-usb"

    python3 -B "$SRC/pack/pack_image.py" \
      --stage "$usb_stage" \
      --kind usb \
      --output "$work/USBINST.ZST" \
      --report "$out/groesse-usb-initrd.txt"

    python3 -B "$SRC/usb/mkusb.py" \
      --produkt "$ROOT/produkt.json" \
      --linux "$out/linux" \
      --usb-initrd "$work/USBINST.ZST" \
      --system-image "$out/$PUBLIC_IMG" \
      --mbr-bin "$mbr_src" \
      --output "$out/$USB_IMG"
  fi
}

build_sources() {
  local out="$1"
  mkdir -p "$out"
  python3 -B "$SRC/pack/pack_sources.py" --repo "$ROOT" --output "$out/$SOURCES_TAR"
}

write_sha256sums() {
  local out="$1"
  (
    cd "$out"
    rm -f SHA256SUMS
    for f in "$PUBLIC_IMG" "$USB_IMG" "$SOURCES_TAR" linux; do
      [[ -f "$f" ]] && sha256sum "$f" >>SHA256SUMS
    done
  )
}

case "$CMD" in
  deps)
    check_deps
    ;;
  public)
    build_public_and_usb 0 "$OUT_DIR"
    write_sha256sums "$OUT_DIR"
    ;;
  usb)
    build_public_and_usb 1 "$OUT_DIR"
    write_sha256sums "$OUT_DIR"
    ;;
  sources)
    build_sources "$OUT_DIR"
    write_sha256sums "$OUT_DIR"
    ;;
  all)
    build_public_and_usb 1 "$OUT_DIR"
    build_sources "$OUT_DIR"
    write_sha256sums "$OUT_DIR"
    echo "[build] Fertig in $OUT_DIR:"
    cat "$OUT_DIR/SHA256SUMS"
    ;;
  check)
    check_deps
    echo "=== [check] 1. Repository-Datenschutz-, Lizenz- und Einmalquellenpruefung ==="
    python3 -B "$ROOT/tools/pruefe_repo.py" --repo "$ROOT"
    echo "=== [check] 2. Go-Unit-Tests (avgphone, migrate, usb-installer) ==="
    (cd "$SRC/avgphone" && go test ./produkt ./daten ./updater ./svdrp ./auth ./media ./nas ./server)
    (cd "$SRC/migrate" && go test ./...)
    (cd "$SRC/usb/installer" && go test ./...)
    echo "=== [check] 3. Vollbau (public + usb + sources) ==="
    build_public_and_usb 1 "$OUT_DIR"
    build_sources "$OUT_DIR"
    write_sha256sums "$OUT_DIR"
    echo "=== [check] Alle Pruefungen bestanden ==="
    ;;
  *)
    echo "Aufruf: $0 [deps|public|usb|sources|all|check]" >&2
    exit 64
    ;;
esac
