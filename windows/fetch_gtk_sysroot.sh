#!/usr/bin/env bash
# Downloads MSYS2's UCRT64 GTK4 + libadwaita packages and everything they need, and unpacks them into
# <dir>/ucrt64: the sysroot meson/cross-clang-ucrt64-gtk.ini builds the Windows settings window against
# (WINDOWS_PORT.md stage 3). Linux only; needs curl, zstd, tar and python3. About 170 MB to download.
#
#   windows/fetch_gtk_sysroot.sh [dir]          (default /opt/msys2)
set -euo pipefail
dest=${1:-/opt/msys2}
repo=https://repo.msys2.org/mingw/ucrt64
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
P=mingw-w64-ucrt-x86_64

curl -fsSL -o "$work/ucrt64.db" "$repo/ucrt64.db"
mkdir -p "$work/db"
zstd -dc "$work/ucrt64.db" | tar -x -C "$work/db"

# The packages, with every dependency, by name (a dependency may be a name another package provides).
python3 - "$work/db" "$P-gtk4" "$P-libadwaita" "$P-gcc" "$P-crt" "$P-headers" "$P-winpthreads" \
        "$P-pkgconf" "$P-hicolor-icon-theme" "$P-adwaita-icon-theme" > "$work/list" <<'PY'
import os, re, sys
db = sys.argv[1]
pkgs, provides = {}, {}
for d in os.listdir(db):
    sec, cur = {}, None
    for line in open(os.path.join(db, d, 'desc')).read().splitlines():
        if line.startswith('%') and line.endswith('%'):
            cur = line.strip('%'); sec[cur] = []
        elif line and cur:
            sec[cur].append(line)
    name = sec['NAME'][0]
    pkgs[name] = sec
    for p in sec.get('PROVIDES', []):
        provides[re.split('[<>=]', p)[0]] = name
def resolve(x):
    x = re.split('[<>=]', x)[0]
    return x if x in pkgs else provides.get(x)
seen, todo = set(), list(sys.argv[2:])
while todo:
    n = resolve(todo.pop())
    if not n or n in seen:
        continue
    seen.add(n)
    todo += pkgs[n].get('DEPENDS', [])
# Python and Tcl/Tk come in through gcc's tooling and are not needed to build or run the window.
skip = re.compile(r'-(python|tcl|tk|wineditline|ncurses|mpdecimal)-')
for n in sorted(seen):
    f = pkgs[n]['FILENAME'][0]
    if not skip.search(f):
        print(f)
PY

mkdir -p "$work/pkgs" "$dest"
( cd "$work/pkgs" && xargs -P8 -I{} curl -fsSL -O "$repo/{}" < "$work/list" )
for f in "$work"/pkgs/*.pkg.tar.zst; do zstd -dc "$f" | tar -x -C "$dest" --exclude='.*'; done
echo "$(wc -l < "$work/list") packages unpacked into $dest/ucrt64"
