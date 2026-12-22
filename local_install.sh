#!/bin/bash
set -euo pipefail

# Installs the build in build/ (tools/meson-build.sh).
#
#   ./local_install.sh                         into ~/.local, for this user (what the updater does)
#   DESTDIR="$pkgdir" ./local_install.sh --prefix /usr
#                                              for a package: the same files under $DESTDIR/usr, with the
#                                              manifests and menu entries naming /usr; nothing per-user
#                                              (no installed.ini, no update timer, no desktop caches), so the
#                                              package manager owns the install and dlssnr-update stands aside.
PREFIX=""
while [ $# -gt 0 ]; do
  case "$1" in
    --prefix) PREFIX="${2:?--prefix needs a directory}"; shift ;;
    --prefix=*) PREFIX="${1#*=}" ;;
    -h|--help) sed -n '4,10p' "$0"; exit 0 ;;
    *) echo "local_install.sh: unknown option $1" >&2; exit 1 ;;
  esac
  shift
done
DESTDIR="${DESTDIR:-}"
ROOT="${PREFIX:-$HOME/.local}"

# Where the files are when installed (named in the manifests and menu entries), and where they are written.
LIBDIR="$ROOT/lib/dlssnr"
BINDIR="$ROOT/bin"
DATADIR="$ROOT/share"
DOCDIR="$DATADIR/doc/dlssnr"
MANIFEST_DIR="$DATADIR/vulkan/implicit_layer.d"
APP_DIR="$DATADIR/applications"
D="$DESTDIR"

mkdir -p "$D$LIBDIR/layer" "$D$LIBDIR/layer32" "$D$LIBDIR/helper" "$D$LIBDIR/bin"
mkdir -p "$D$BINDIR" "$D$MANIFEST_DIR" "$D$APP_DIR" "$D$DOCDIR"

# Replace by rename, never by writing over the file in place.
#
# A shared library is mmap'd by every process that loaded it, and cp truncates and rewrites the
# same inode -- so the pages under a running program change beneath it, which is a SIGBUS and not a
# subtle one. A rename leaves the old inode alone for whoever still has it open and points the name
# at the new one, so a game or player that is already running keeps the layer it started with and
# picks the new one up next time it starts. It also means an install no longer fails merely because
# the GUI happens to be open.
install_file() {
  src="$1"; dst="$D$2"
  cp -a "$src" "$dst.new.$$"
  mv -f "$dst.new.$$" "$dst"
}

install_file build/native/layer_linux/libVkLayer_NV_dlssnr.so "$LIBDIR/layer/libVkLayer_NV_dlssnr.so"
install_file build/linux32/layer_linux/libVkLayer_NV_dlssnr.so "$LIBDIR/layer32/libVkLayer_NV_dlssnr.so"
install_file build/windows/windows/dlssnr_helper.exe "$LIBDIR/helper/dlssnr_helper.exe"
install_file build/native/tools/runner_probe "$LIBDIR/bin/runner_probe"
install_file build/native/tools/dlssnr-shmctl "$LIBDIR/bin/dlssnr-shmctl"

install_file dlssnr-helper "$BINDIR/dlssnr-helper"
install_file tools/dlssnr-update "$BINDIR/dlssnr-update"
install_file build/native/gui/dlssnr_gui "$BINDIR/dlssnr-gui"
install_file packaging/dlssnr.desktop "$APP_DIR/dlssnr.desktop"

# The app icon (green: helper running, grey: stopped) and the project logo.
ICON_DIR="$DATADIR/icons/hicolor/scalable/apps"
mkdir -p "$D$ICON_DIR"
install_file packaging/icons/io.github.dlss5vklayer.gui.svg "$ICON_DIR/io.github.dlss5vklayer.gui.svg"
install_file packaging/icons/io.github.dlss5vklayer.gui-off.svg "$ICON_DIR/io.github.dlss5vklayer.gui-off.svg"
# The same two in a yellow glow with a badge: the tray blinks to them while a new build is offered.
install_file packaging/icons/io.github.dlss5vklayer.gui-new.svg "$ICON_DIR/io.github.dlss5vklayer.gui-new.svg"
install_file packaging/icons/io.github.dlss5vklayer.gui-off-new.svg "$ICON_DIR/io.github.dlss5vklayer.gui-off-new.svg"
install_file packaging/logo/dlss5-nr-vklayer-enhanced.svg "$DOCDIR/dlss5-nr-vklayer-enhanced.svg"
install_file CHANGELOG.md "$DOCDIR/CHANGELOG.md"

# The GTK4 / libadwaita interface, when it was built (Arch: gtk4 libadwaita).
if [ -f build/native/gui_gtk/dlssnr_gui_gtk ]; then
  install_file build/native/gui_gtk/dlssnr_gui_gtk "$BINDIR/dlssnr-gui-gtk"
  # Named after the app id, so a Wayland desktop matches the window and its tray icon to this entry.
  # The entry from earlier builds (dlssnr-gtk.desktop) is replaced by it.
  install_file packaging/dlssnr-gtk.desktop "$APP_DIR/io.github.dlss5vklayer.gui.desktop"
  if [ -f "$D$APP_DIR/dlssnr-gtk.desktop" ]; then mv -f "$D$APP_DIR/dlssnr-gtk.desktop" "$D$APP_DIR/dlssnr-gtk.desktop.old"; fi
  chmod 755 "$D$BINDIR/dlssnr-gui-gtk"
fi

ln -sf ../lib/dlssnr/bin/runner_probe "$D$BINDIR/dlssnr-runner-probe"
ln -sf ../lib/dlssnr/bin/dlssnr-shmctl "$D$BINDIR/dlssnr-shmctl"

sed -e "s#./libVkLayer_NV_dlssnr.so#$LIBDIR/layer/libVkLayer_NV_dlssnr.so#" \
    -e 's#"implementation_version"#"library_arch": "64",\n    "implementation_version"#' \
    layer_linux/manifest/VK_LAYER_NV_dlssnr.json > "$D$MANIFEST_DIR/VK_LAYER_NV_dlssnr.x86_64.json"
sed -e "s#./libVkLayer_NV_dlssnr.so#$LIBDIR/layer32/libVkLayer_NV_dlssnr.so#" \
    -e 's#"VK_LAYER_NV_dlssnr"#"VK_LAYER_NV_dlssnr_32"#' \
    -e 's#"implementation_version"#"library_arch": "32",\n    "implementation_version"#' \
    layer_linux/manifest/VK_LAYER_NV_dlssnr.json > "$D$MANIFEST_DIR/VK_LAYER_NV_dlssnr.i686.json"

chmod 755 "$D$BINDIR/dlssnr-helper" "$D$BINDIR/dlssnr-update" "$D$BINDIR/dlssnr-gui" "$D$LIBDIR/bin/runner_probe" "$D$LIBDIR/bin/dlssnr-shmctl"
chmod 755 "$D$LIBDIR/layer/libVkLayer_NV_dlssnr.so" "$D$LIBDIR/layer32/libVkLayer_NV_dlssnr.so"
chmod 755 "$D$LIBDIR/helper/dlssnr_helper.exe"

# The menu entries name the programs by their full path: the desktop session's PATH often lacks
# ~/.local/bin, so a bare "dlssnr-gui" fails from the menu while it works in a terminal.
sed -i -e "s#^Exec=dlssnr-gui\$#Exec=$BINDIR/dlssnr-gui#" "$D$APP_DIR/dlssnr.desktop"
if [ -f "$D$APP_DIR/io.github.dlss5vklayer.gui.desktop" ]; then
  sed -i -e "s#^Exec=dlssnr-gui-gtk#Exec=$BINDIR/dlssnr-gui-gtk#" \
         -e "s#^TryExec=dlssnr-gui-gtk#TryExec=$BINDIR/dlssnr-gui-gtk#" "$D$APP_DIR/io.github.dlss5vklayer.gui.desktop"
fi

# A package install stops here: the desktop caches, installed.ini and the update timer are the user's, and
# the package manager owns these files (dlssnr-update sees that and leaves updates to pala -Syu).
if [ -n "$PREFIX" ]; then
  echo "DLSS5-NR-VKLayer Enhanced installed to ${DESTDIR}${PREFIX}"
  exit 0
fi

# Let the desktop pick up the new menu entries and icon now rather than at the next login.
if command -v kbuildsycoca6 >/dev/null 2>&1; then kbuildsycoca6 >/dev/null 2>&1 || true; fi
if command -v update-desktop-database >/dev/null 2>&1; then update-desktop-database "$APP_DIR" >/dev/null 2>&1 || true; fi
if command -v gtk-update-icon-cache >/dev/null 2>&1 && [ -f "$DATADIR/icons/hicolor/index.theme" ]; then
  gtk-update-icon-cache -q -t "$DATADIR/icons/hicolor" >/dev/null 2>&1 || true
fi

# What is installed and where it was built from, for dlssnr-update (the "NEW BUILD" notice). The first
# install also turns on a daily check; the window's Settings page changes it.
CONFIG_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/dlssnr"
mkdir -p "$CONFIG_DIR"
VERSION="$(sed -n 's/^#define DLSSNR_VERSION "\(.*\)"/\1/p' common/version.h)"
{
  printf 'version=%s\n' "$VERSION"
  printf 'commit=%s\n' "$(git rev-parse HEAD 2>/dev/null)"
  printf 'dir=%s\n' "$(pwd)"
  printf 'source=%s\n' "$(git rev-parse --is-inside-work-tree >/dev/null 2>&1 && echo git || echo files)"
  printf 'installed=%s\n' "$(date '+%F %T')"
} > "$CONFIG_DIR/installed.ini"
if ! grep -q '^interval=' "$CONFIG_DIR/update.ini" 2>/dev/null; then
  "$BINDIR/dlssnr-update" set interval daily >/dev/null 2>&1 || true
fi
# A new build is installed: the notice goes once the next check sees it (now, in the background).
(setsid -f "$BINDIR/dlssnr-update" check >/dev/null 2>&1 < /dev/null) || true

echo "DLSS5-NR-VKLayer Enhanced installed to $HOME/.local/"
