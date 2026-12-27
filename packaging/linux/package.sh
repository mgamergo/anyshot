#!/usr/bin/env bash
# Builds anyshot and packs the .deb, the AppImage and latest-linux.yml into dist/.
# Usage: packaging/linux/package.sh VERSION, after packaging/linux/setup.sh.
set -euo pipefail

VERSION="${1:?usage: package.sh VERSION}"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
TOOLS=/opt/anyshot-build
OUT="$ROOT/dist"
stage="$(mktemp -d)"
mkdir -p "$OUT"
cd "$ROOT"

grep -q "APP_VERSION: str = \"$VERSION\"" crates/core/update.blood \
  || { echo "crates/core/update.blood has another version than $VERSION" >&2; exit 1; }

export BLOOD_CC="$ROOT/packaging/linux/blood-cc.sh" BLOOD_CPU=generic
blood pkg fetch
blood build anyshot.main -o "$stage/anyshot"

# Both packages carry the same folder. The programs in it find their libraries beside them.
app="$stage/app"
install -Dm755 "$stage/anyshot" "$app/anyshot"
install -Dm755 "$TOOLS/ffmpeg" "$app/ffmpeg"
install -Dm644 /usr/local/lib/libwgpu_native.so "$app/libwgpu_native.so"
for lib in libxcb-randr.so.0 libxcb-shm.so.0 libxcb-xfixes.so.0 libxcb-render.so.0; do
  path="$(ldconfig -p | awk -v l="$lib" '$1 == l { print $NF; exit }')"
  [ -n "$path" ] && install -Dm644 "$path" "$app/$lib"
done
install -Dm644 resources/icon-256.png "$app/anyshot.png"
install -Dm644 LICENSE "$app/LICENSE"
install -Dm644 "$TOOLS/ffmpeg-LICENSE.txt" "$app/ffmpeg-LICENSE.txt"
install -Dm644 crates/engine/native/stamps/LICENSE.txt "$app/noto-emoji-LICENSE.txt"
strip --strip-unneeded "$app/anyshot" "$app/libwgpu_native.so"
for f in "$app/anyshot" "$app/ffmpeg" "$app"/lib*.so*; do patchelf --set-rpath '$ORIGIN' "$f"; done

newest="$(for f in "$app/anyshot" "$app/ffmpeg" "$app"/lib*.so*; do objdump -T "$f"; done \
  | grep -o 'GLIBC_2\.[0-9]*' | sort -uV | tail -1)"
glibc="${newest#GLIBC_}"
echo "Needs glibc $glibc"

# --- .deb. The Electron version's updater installs it with `dpkg -i` and starts
# /opt/anyshot/anyshot afterwards, so the path stays, and the dependencies may only name what
# that version's own package already pulled in (libgtk-3-0 brings all of these).
deb="$stage/deb"
mkdir -p "$deb/DEBIAN" "$deb/opt"
cp -a "$app" "$deb/opt/anyshot"
install -Dm644 packaging/linux/anyshot.desktop "$deb/usr/share/applications/anyshot.desktop"
sed -i 's#^Exec=anyshot#Exec=/opt/anyshot/anyshot#' "$deb/usr/share/applications/anyshot.desktop"
install -Dm644 resources/icon-256.png "$deb/usr/share/icons/hicolor/256x256/apps/anyshot.png"
install -Dm644 LICENSE "$deb/usr/share/doc/anyshot/copyright"
cat > "$deb/DEBIAN/control" <<CTRL
Package: anyshot
Version: $VERSION
Section: graphics
Priority: optional
Architecture: amd64
Installed-Size: $(du -sk --exclude=DEBIAN "$deb" | cut -f1)
Maintainer: anyshot contributors <mgamergo@users.noreply.github.com>
Homepage: https://github.com/mgamergo/anyshot
Depends: libc6 (>= $glibc), libwayland-client0, libxcb1, libxkbcommon0, libfreetype6, libharfbuzz0b, libfontconfig1, libdbus-1-3
Recommends: mesa-vulkan-drivers, libpulse0, xdg-desktop-portal, curl, pkexec | policykit-1, tesseract-ocr, grim, wl-clipboard
Description: Lean screenshots, annotation and screen recording
 Capture, annotate, pin, record and upload screenshots.
CTRL
cat > "$deb/DEBIAN/postinst" <<'POST'
#!/bin/sh
set -e
if [ "$1" = configure ]; then
  update-alternatives --install /usr/bin/anyshot anyshot /opt/anyshot/anyshot 100
  # The Electron version (0.5.0 and older) copied this profile here itself.
  if [ -f /etc/apparmor.d/anyshot ] && grep -q /opt/anyshot/anyshot /etc/apparmor.d/anyshot; then
    apparmor_parser --remove /etc/apparmor.d/anyshot 2>/dev/null || true
    rm -f /etc/apparmor.d/anyshot
  fi
fi
POST
cat > "$deb/DEBIAN/prerm" <<'PRE'
#!/bin/sh
set -e
if [ "$1" = remove ]; then update-alternatives --remove anyshot /opt/anyshot/anyshot; fi
PRE
chmod 755 "$deb/DEBIAN/postinst" "$deb/DEBIAN/prerm"
deb_name="anyshot_${VERSION}_amd64.deb"
dpkg-deb --root-owner-group -Zxz --build "$deb" "$OUT/$deb_name" >/dev/null

# --- AppImage
dir="$stage/AppDir"
cp -a "$app" "$dir"
ln -s anyshot "$dir/AppRun"
sed 's#^Exec=anyshot#Exec=AppRun#' packaging/linux/anyshot.desktop > "$dir/anyshot.desktop"
ln -s anyshot.png "$dir/.DirIcon"
image_name="anyshot-$VERSION-x86_64.AppImage"
mksquashfs "$dir" "$stage/image.squashfs" -root-owned -noappend -comp zstd -Xcompression-level 19 -quiet -no-progress
cat "$TOOLS/appimage-runtime" "$stage/image.squashfs" > "$OUT/$image_name"
chmod 755 "$OUT/$image_name"

packaging/update-feed.sh "$VERSION" "$OUT/latest-linux.yml" "$OUT/$image_name" "$OUT/$deb_name"
ls -l "$OUT/$deb_name" "$OUT/$image_name" "$OUT/latest-linux.yml"
