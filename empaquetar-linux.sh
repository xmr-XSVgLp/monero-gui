#!/bin/bash
# Packages the compiled wallet so it runs on another Linux PC (x86_64) without installing Qt or
# the Monero libraries there. Run it in the monero-gui folder after compilar-linux.sh:
#   bash empaquetar-linux.sh
# Result: dist/XMR-wallet+-linux-x86_64/ and dist/XMR-wallet+-linux-x86_64.tar.gz
# Inside: the wallet, monerod, the Nym client, tor, i2pd, Qt with its QML modules and plugins, and
# every library they need except the base system ones (glibc, OpenGL, X11/xcb core, fontconfig).
# The PC that runs it needs a glibc at least as new as the one of the PC that built it.
set -euo pipefail
cd "$(dirname "$0")"

BIN_SRC="build/release/bin"
NAME="XMR-wallet+-linux-$(uname -m)"
DIST="dist"
OUT="$DIST/$NAME"
QT_LIBEXEC="$(qmake6 -query QT_HOST_LIBEXECS)"
QT_PLUGINS="$(qmake6 -query QT_INSTALL_PLUGINS)"
QT_QML="$(qmake6 -query QT_INSTALL_QML)"
PATCHELF="$(command -v patchelf || echo build/tools/root/usr/bin/patchelf)"
[ -x "$BIN_SRC/monero-wallet-gui" ] || { echo "No $BIN_SRC/monero-wallet-gui: run compilar-linux.sh first"; exit 1; }
[ -x "$BIN_SRC/monerod" ] || { echo "No $BIN_SRC/monerod: run compilar-linux.sh first"; exit 1; }
if [ ! -x "$PATCHELF" ]; then
  echo "== Getting patchelf from the Debian/Ubuntu archive (no root needed)"
  mkdir -p build/tools
  ( cd build/tools && apt-get download patchelf && dpkg -x patchelf_*.deb root )
fi

echo "== Copying the programs"
rm -rf "$OUT" "$OUT.tar.gz"
mkdir -p "$OUT/bin" "$OUT/lib" "$OUT/plugins" "$OUT/qml"
cp "$BIN_SRC/monero-wallet-gui" "$BIN_SRC/monerod" "$OUT/bin/"
if [ -x "$BIN_SRC/xmr-nym-client" ]; then
  cp "$BIN_SRC/xmr-nym-client" "$OUT/bin/"
  [ -f "$BIN_SRC/NYM-LICENSE" ] && cp "$BIN_SRC/NYM-LICENSE" "$OUT/bin/"
else
  echo "WARNING: no Nym client in $BIN_SRC; the package goes without the NYM MIXNET panel working"
fi

# tor and i2pd from this system (apt install tor i2pd). The app looks for them in bin/tor and bin/i2pd.
TOR="$(command -v tor || true)"
if [ -n "$TOR" ]; then
  mkdir -p "$OUT/bin/tor"
  cp -L "$TOR" "$OUT/bin/tor/tor"
  [ -d /usr/share/tor ] && cp -R /usr/share/tor "$OUT/bin/tor/data"
  echo "OK: $("$TOR" --version | head -1)"
else
  echo "WARNING: tor is not installed (apt install tor); the package goes without its own Tor"
fi
I2PD="$(command -v i2pd || true)"
if [ -n "$I2PD" ] && [ -d /usr/share/i2pd/certificates/reseed ]; then
  mkdir -p "$OUT/bin/i2pd"
  cp -L "$I2PD" "$OUT/bin/i2pd/i2pd"
  cp -R /usr/share/i2pd/certificates "$OUT/bin/i2pd/certificates"
  echo "OK: $("$I2PD" --version 2>/dev/null | head -1)"
else
  echo "WARNING: i2pd is not installed (apt install i2pd); the package goes without its own I2P"
fi

echo "== GeoIP base and spy-node ban list"
GEOIP="$HOME/Monero/xmr-wallet-plus/geoip/dbip-country-lite.csv"
if [ ! -f "$GEOIP" ] || [ -n "$(find "$GEOIP" -mtime +45 2>/dev/null)" ]; then
  bash ./actualizar-geoip.sh || echo "WARNING: could not download the GeoIP base"
fi
if [ -f "$GEOIP" ]; then
  mkdir -p "$OUT/bin/geoip"; cp "$GEOIP" "$OUT/bin/geoip/"
else
  echo "WARNING: the package goes without the GeoIP base (countries show as -)"
fi
if curl -fsSL --max-time 60 -o "$OUT/bin/ban_list.txt" \
     https://raw.githubusercontent.com/Boog900/monero-ban-list/main/ban_list.txt; then
  echo "OK: ban list ($(wc -l < "$OUT/bin/ban_list.txt") lines)"
else
  rm -f "$OUT/bin/ban_list.txt"; echo "WARNING: could not download the ban list"
fi

echo "== QML modules"
# only the wallet's own QML (not tests/, build/ or monero/)
ROOTS=()
for d in components pages wizard js *.qml; do ROOTS+=(-rootPath "$d"); done
"$QT_LIBEXEC/qmlimportscanner" "${ROOTS[@]}" -importPath "$QT_QML" > "$DIST/qml-imports.json"
python3 - "$DIST/qml-imports.json" "$QT_QML" "$OUT/qml" <<'PY'
import json, os, shutil, sys
imports, qt_qml, dest = json.load(open(sys.argv[1])), os.path.realpath(sys.argv[2]), sys.argv[3]
done = set()
for item in imports:
    path = item.get('path')
    if not path or not os.path.realpath(path).startswith(qt_qml + '/'):
        continue
    rel = os.path.relpath(os.path.realpath(path), qt_qml)
    # copy the top module folder once (QtQuick/Controls/... live inside QtQuick)
    top = rel.split('/')[0] if rel.split('/')[0] in ('QtQuick', 'QtQml', 'Qt') else rel
    if any(top == d or top.startswith(d + '/') for d in done):
        continue
    shutil.copytree(os.path.join(qt_qml, top), os.path.join(dest, top), symlinks=False, dirs_exist_ok=True)
    done.add(top)
print('  ' + ', '.join(sorted(done)))
PY
rm -f "$DIST/qml-imports.json"

echo "== Qt plugins"
# no platformthemes: the GTK theme drags GTK in; Qt 6 talks to xdg-desktop-portal by itself
for d in platforms platforminputcontexts imageformats iconengines tls xcbglintegrations \
         wayland-decoration-client wayland-graphics-integration-client wayland-shell-integration \
         multimedia networkinformation; do
  [ -d "$QT_PLUGINS/$d" ] || continue
  mkdir -p "$OUT/plugins/$d"
  cp -L "$QT_PLUGINS/$d"/*.so "$OUT/plugins/$d/"
done
# only the desktop platforms: no framebuffer/VNC/offscreen
rm -f "$OUT"/plugins/platforms/lib{qeglfs,qlinuxfb,qminimalegl,qvnc,qvkkhrdisplay}.so
printf '[Paths]\nPrefix = ..\nPlugins = plugins\nQmlImports = qml\nLibraries = lib\n' > "$OUT/bin/qt.conf"

echo "== Libraries"
# Base system libraries every desktop already has and that must match its drivers (AppImage excludelist idea)
EXCLUDE='^(ld-linux.*|libc|libm|libdl|libpthread|librt|libresolv|libutil|libanl|libgcc_s|libGL|libGLX|libGLdispatch|libEGL|libOpenGL|libgbm|libdrm|libX11|libX11-xcb|libxcb|libfontconfig|libfreetype|libexpat|libz|libasound|libdbus-1|libudev|libwayland-client|libwayland-cursor|libwayland-egl|libharfbuzz|libgmp|libuuid|libselinux)\.so'
elf_files() { find "$OUT" -type f \( -name '*.so*' -o -perm -u+x \) -exec sh -c 'head -c4 "$1" | grep -q ELF' _ {} \; -print; }
for pass in $(seq 1 20); do
  added=0
  while IFS= read -r f; do
    while read -r lib path; do
      [ -n "$path" ] && [ -f "$path" ] || continue
      echo "$lib" | grep -Eq "$EXCLUDE" && continue
      [ -e "$OUT/lib/$lib" ] && continue
      cp -L "$path" "$OUT/lib/$lib"; chmod u+w "$OUT/lib/$lib"; added=1
    done < <(ldd "$f" 2>/dev/null | awk '/=>/ {print $1, $3}')
  done < <(elf_files)
  [ "$added" = 0 ] && break
done
if ldd "$OUT/bin/monero-wallet-gui" | grep -q "not found"; then
  ldd "$OUT/bin/monero-wallet-gui" | grep "not found"; echo "ERROR: missing libraries"; exit 1
fi

echo "== Pointing every program and library at lib/ (RUNPATH \$ORIGIN)"
while IFS= read -r f; do
  rel="$(python3 -c 'import os,sys; print(os.path.relpath(sys.argv[2], os.path.dirname(sys.argv[1])))' "$f" "$OUT/lib")"
  "$PATCHELF" --set-rpath "\$ORIGIN/$rel" "$f" 2>/dev/null || true
done < <(elf_files)

echo "== Launcher, desktop entry and udev rules"
cat > "$OUT/xmr-wallet-plus" <<'SH'
#!/bin/sh
# Starts XMR Wallet+ from this folder.
HERE="$(dirname "$(readlink -f "$0")")"
exec "$HERE/bin/monero-wallet-gui" "$@"
SH
chmod 755 "$OUT/xmr-wallet-plus"
cp images/appicons/256x256.png "$OUT/xmr-wallet-plus.png"
cat > "$OUT/instalar-menu.sh" <<'SH'
#!/bin/sh
# Adds XMR Wallet+ to the applications menu of this user (no root needed).
HERE="$(dirname "$(readlink -f "$0")")"
mkdir -p "$HOME/.local/share/applications"
cat > "$HOME/.local/share/applications/xmr-wallet-plus.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=XMR Wallet+
Comment=Monero wallet
Exec="$HERE/xmr-wallet-plus" %u
Icon=$HERE/xmr-wallet-plus.png
Terminal=false
Categories=Finance;Network;
MimeType=x-scheme-handler/monero;x-scheme-handler/moneroseed;
EOF
update-desktop-database "$HOME/.local/share/applications" 2>/dev/null || true
echo "OK: XMR Wallet+ in the applications menu"
SH
chmod 755 "$OUT/instalar-menu.sh"
# Trezor over USB as a normal user (once, with root): sudo cp 51-trezor.rules /etc/udev/rules.d/
cat > "$OUT/51-trezor.rules" <<'RULES'
# Trezor: lets normal users talk to the device over USB.
# Install once: sudo cp 51-trezor.rules /etc/udev/rules.d/ && sudo udevadm control --reload-rules && sudo udevadm trigger
SUBSYSTEM=="usb", ATTR{idVendor}=="534c", ATTR{idProduct}=="0001", MODE="0660", GROUP="plugdev", TAG+="uaccess", TAG+="udev-acl", SYMLINK+="trezor%n"
KERNEL=="hidraw*", ATTRS{idVendor}=="534c", ATTRS{idProduct}=="0001", MODE="0660", GROUP="plugdev", TAG+="uaccess", TAG+="udev-acl"
SUBSYSTEM=="usb", ATTR{idVendor}=="1209", ATTR{idProduct}=="53c0", MODE="0660", GROUP="plugdev", TAG+="uaccess", TAG+="udev-acl", SYMLINK+="trezor%n"
SUBSYSTEM=="usb", ATTR{idVendor}=="1209", ATTR{idProduct}=="53c1", MODE="0660", GROUP="plugdev", TAG+="uaccess", TAG+="udev-acl", SYMLINK+="trezor%n"
KERNEL=="hidraw*", ATTRS{idVendor}=="1209", ATTRS{idProduct}=="53c1", MODE="0660", GROUP="plugdev", TAG+="uaccess", TAG+="udev-acl"
RULES

echo "== Testing monerod from inside the package"
if env -i PATH=/usr/bin:/bin "$OUT/bin/monerod" --version; then
  echo "OK: monerod starts"
else
  echo "ERROR: monerod does not start; no tar.gz will be produced"; exit 1
fi

echo "== Making the tar.gz"
tar -C "$DIST" -czf "$OUT.tar.gz" "$NAME"
echo "Done: $OUT.tar.gz ($(du -h "$OUT.tar.gz" | cut -f1))"
echo "On the other PC: tar xzf $NAME.tar.gz && $NAME/xmr-wallet-plus"
