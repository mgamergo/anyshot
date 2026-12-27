#!/usr/bin/env bash
# Everything the Linux build needs, on Ubuntu 22.04 or newer, as root. Releases are built on
# 22.04 so they also start on every newer distribution.
set -euo pipefail

BLOOD=0.0.25
BLOOD_SHA=0c5e90877eda2a174500dbe02f37b35b0c5e771a7e60919b3eb42cb517fd7e84
WGPU=v29.0.1.1
WGPU_SHA=95a4d90c071005a98d03eab348beaa6b07e16eb00d1dcdb9f8348f75eb97ec5a
RUNTIME=20251108
RUNTIME_SHA=2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d
FFMPEG=7.1.3
FFMPEG_SHA=f0bf043299db9e3caacb435a712fc541fbb07df613c4b893e8b77e67baf3adbe
X264=b35605ace3ddf7c1a5d67a2eb553f034aef41d55

HERE="$(cd "$(dirname "$0")" && pwd)"
TOOLS=/opt/anyshot-build
export DEBIAN_FRONTEND=noninteractive
mkdir -p "$TOOLS" /usr/local/include/webgpu /usr/local/lib
work="$(mktemp -d)"
cd "$work"

fetch() { curl -fsSL --retry 3 "$1" -o "$2"; echo "$3  $2" | sha256sum -c -; }

apt-get update -qq
apt-get install -y -qq ca-certificates curl gnupg >/dev/null
. /etc/os-release
if ! grep -q "Candidate: [0-9]" <<< "$(apt-cache policy clang-19)"; then
  curl -fsSL https://apt.llvm.org/llvm-snapshot.gpg.key | gpg --batch --yes --dearmor -o /usr/share/keyrings/llvm.gpg
  echo "deb [signed-by=/usr/share/keyrings/llvm.gpg] https://apt.llvm.org/$VERSION_CODENAME/ llvm-toolchain-$VERSION_CODENAME-19 main" \
    > /etc/apt/sources.list.d/llvm.list
  apt-get update -qq
fi
apt-get install -y -qq clang-19 lld-19 make nasm pkg-config patchelf squashfs-tools unzip xz-utils git \
  libwayland-dev libfreetype-dev libharfbuzz-dev libfontconfig-dev libxkbcommon-dev libdbus-1-dev \
  libxcb1-dev libxcb-randr0-dev libxcb-shm0-dev libxcb-xfixes0-dev libpipewire-0.3-dev libpulse-dev >/dev/null
ln -sf /usr/bin/clang-19 /usr/local/bin/clang
ln -sf /usr/bin/ld.lld-19 /usr/local/bin/ld.lld

fetch "https://github.com/anomalyco/blood/releases/download/v$BLOOD/blood-$BLOOD-linux-x86_64.tar.gz" blood.tar.gz "$BLOOD_SHA"
mkdir -p "$TOOLS/blood"
tar -xzf blood.tar.gz -C "$TOOLS/blood"
ln -sf "$TOOLS/blood/blood" /usr/local/bin/blood

fetch "https://github.com/gfx-rs/wgpu-native/releases/download/$WGPU/wgpu-linux-x86_64-release.zip" wgpu.zip "$WGPU_SHA"
unzip -qo wgpu.zip -d wgpu
cp -a wgpu/include/webgpu/. /usr/local/include/webgpu/
cp -a wgpu/lib/libwgpu_native.so /usr/local/lib/
ldconfig

fetch "https://github.com/AppImage/type2-runtime/releases/download/$RUNTIME/runtime-x86_64" "$TOOLS/appimage-runtime" "$RUNTIME_SHA"

# A small ffmpeg with only what a screen recording needs. The app runs it as a separate program.
if [ "${1:-}" != --no-ffmpeg ] && [ ! -x "$TOOLS/ffmpeg" ]; then
  git init -q x264
  git -C x264 fetch -q --depth 1 https://code.videolan.org/videolan/x264.git "$X264"
  git -C x264 checkout -q FETCH_HEAD
  (cd x264 && CC=clang ./configure --prefix="$work/out" --enable-static --enable-pic --disable-cli --disable-opencl >/dev/null \
    && make -j"$(nproc)" >/dev/null && make install >/dev/null)
  fetch "https://ffmpeg.org/releases/ffmpeg-$FFMPEG.tar.xz" ffmpeg.tar.xz "$FFMPEG_SHA"
  tar -xJf ffmpeg.tar.xz
  cd "ffmpeg-$FFMPEG"
  PKG_CONFIG_PATH="$work/out/lib/pkgconfig" ./configure --cc=clang \
    --disable-everything --disable-autodetect --disable-doc --disable-network --disable-debug \
    --disable-ffplay --disable-ffprobe --enable-gpl --enable-libx264 --enable-libpulse \
    --enable-libxcb --enable-libxcb-shm --enable-libxcb-xfixes \
    --enable-indev=pulse,xcbgrab --enable-demuxer=rawvideo,mov --enable-muxer=mp4,null \
    --enable-decoder=rawvideo,pcm_s16le,h264,aac --enable-parser=h264,aac \
    --enable-encoder=libx264,aac,pcm_s16le,wrapped_avframe --enable-bsf=aac_adtstoasc,h264_mp4toannexb \
    --enable-protocol=file,pipe --enable-swscale --enable-swresample \
    --enable-filter=scale,format,fps,crop,pad,amix,aresample,aformat,anull,null,setpts,asetpts
  make -j"$(nproc)" >/dev/null
  strip ffmpeg
  cp ffmpeg "$TOOLS/ffmpeg"
  { echo "ffmpeg $FFMPEG (https://ffmpeg.org/releases/ffmpeg-$FFMPEG.tar.xz) with x264 $X264"
    echo "(https://code.videolan.org/videolan/x264), licensed under the GNU GPL version 2 or later."
    echo "anyshot runs it as a separate program. packaging/linux/setup.sh in anyshot's source builds it."
    echo; cat COPYING.GPLv2; } > "$TOOLS/ffmpeg-LICENSE.txt"
fi
cp "$work/wgpu/"*LICENSE* "$TOOLS/" 2>/dev/null || true
echo "Build tools are ready in $TOOLS ($HERE)."
