#!/usr/bin/env bash
# Puts the Windows settings window together with what GTK needs at run time, as GTK expects it on
# Windows (it finds share\ and lib\ next to the bin\ folder the program is in):
#
#   <out>\bin\dlssnr_gui.exe       the window, every DLL it loads, CHANGELOG.md
#   <out>\share\glib-2.0\schemas   compiled GSettings schemas (the file dialogs need them)
#   <out>\share\icons              Adwaita and hicolor
#   <out>\lib\gdk-pixbuf-2.0       the SVG image loader, for the app's own icons
#
#   windows/bundle_gui.sh <meson build dir> <out dir> [msys dir, default /opt/msys2]
set -euo pipefail
build=$1
out=$2
S=${3:-/opt/msys2}/ucrt64
here=$(cd "$(dirname "$0")/.." && pwd)
objdump=$(command -v x86_64-w64-mingw32-objdump || command -v llvm-objdump)

rm -rf "$out"
mkdir -p "$out/bin" "$out/share/glib-2.0/schemas" "$out/share/icons" "$out/lib/gdk-pixbuf-2.0/2.10.0/loaders"
cp "$build/gui_gtk/dlssnr_gui.exe" "$out/bin/"
cp "$here/CHANGELOG.md" "$out/bin/"
loaders=$S/lib/gdk-pixbuf-2.0/2.10.0/loaders
svg=$(ls "$loaders" | grep -E '^(lib)?pixbufloader[-_]svg\.dll$' | head -1 || true)
[ -n "$svg" ] && cp "$loaders/$svg" "$out/lib/gdk-pixbuf-2.0/2.10.0/loaders/"

# Every DLL the program (and the loader) imports, followed down, that MSYS2 has; the rest is Windows'.
declare -A done
queue=("$out/bin/dlssnr_gui.exe")
[ -n "$svg" ] && queue+=("$out/lib/gdk-pixbuf-2.0/2.10.0/loaders/$svg")
while [ ${#queue[@]} -gt 0 ]; do
    f=${queue[0]}; queue=("${queue[@]:1}")
    for dll in $("$objdump" -p "$f" | awk '/DLL Name:/ {print $3}'); do
        [ -n "${done[$dll]:-}" ] && continue
        done[$dll]=1
        if [ -f "$S/bin/$dll" ]; then
            cp "$S/bin/$dll" "$out/bin/"
            queue+=("$out/bin/$dll")
        fi
    done
done

glib-compile-schemas --targetdir="$out/share/glib-2.0/schemas" "$S/share/glib-2.0/schemas"
cp -r "$S/share/icons/Adwaita" "$S/share/icons/hicolor" "$out/share/icons/"

# loaders.cache is normally written by gdk-pixbuf-query-loaders.exe at install time; the one entry
# needed is written here. A relative module path is relative to the folder above bin\.
if [ -n "$svg" ]; then
    cat > "$out/lib/gdk-pixbuf-2.0/2.10.0/loaders.cache" <<CACHE
"lib\\\\gdk-pixbuf-2.0\\\\2.10.0\\\\loaders\\\\$svg"
"svg" 6 "gdk-pixbuf" "Scalable Vector Graphics" "LGPL"
"image/svg+xml" "image/svg" "image/svg-xml" "image/vnd.adobe.svg+xml" "text/xml-svg" "image/svg+xml-compressed" ""
"svg" "svgz" "svg.gz" ""
" <svg" "*    " 100
" <!DOCTYPE svg" "*             " 100

CACHE
fi
echo "bundle: $out ($(du -sh "$out" | cut -f1), $(ls "$out/bin" | grep -c '\.dll$') DLLs)"
