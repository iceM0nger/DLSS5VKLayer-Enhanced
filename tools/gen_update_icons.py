#!/usr/bin/env python3
"""Makes the "new build" icons: the app icon, a little smaller, in a yellow glow with a glowing badge (an
up arrow), for the tray while dlssnr-update offers a new build.

    tools/gen_update_icons.py SRC.svg OUT.svg

Run for packaging/icons/io.github.dlss5vklayer.gui.svg and -off.svg (-> ...gui-new.svg, ...gui-off-new.svg),
and for ENV_MOD's org.envmod.gui.svg (-> org.envmod.gui-new.svg in that repository).
"""
import re
import sys

src, out = sys.argv[1], sys.argv[2]
inner = open(src, encoding='utf-8').read()
inner = re.sub(r'<\?xml[^>]*\?>', '', inner).strip()
# The original, whole, as a nested <svg>: its ids and namespaces stay its own.
m = re.search(r'<svg\b[^>]*>', inner)
tag = re.sub(r'\s(?:x|y|width|height)="[^"]*"', '', m.group(0))
tag = tag.replace('<svg', '<svg x="22" y="22" width="212" height="212"', 1)
inner = inner[:m.start()] + tag + inner[m.end():]

svg = f'''<svg xmlns="http://www.w3.org/2000/svg" width="256" height="256" viewBox="0 0 256 256">
  <defs>
    <filter id="nbBlur" x="-30%" y="-30%" width="160%" height="160%">
      <feGaussianBlur stdDeviation="7"/>
    </filter>
    <filter id="nbBadgeGlow" x="-60%" y="-60%" width="220%" height="220%">
      <feGaussianBlur stdDeviation="9"/>
    </filter>
    <radialGradient id="nbBadge" cx="0.4" cy="0.35" r="0.75">
      <stop offset="0" stop-color="#fff3a0"/><stop offset="0.55" stop-color="#ffd60a"/>
      <stop offset="1" stop-color="#ffb000"/>
    </radialGradient>
  </defs>
  <!-- the glow around the icon -->
  <rect x="16" y="16" width="224" height="224" rx="58" fill="none" stroke="#ffd60a" stroke-width="14"
        opacity="0.95" filter="url(#nbBlur)"/>
  <rect x="19" y="19" width="218" height="218" rx="55" fill="none" stroke="#ffe55c" stroke-width="3"
        opacity="0.9"/>
  {inner}
  <!-- the badge: a glowing yellow disc with an up arrow -->
  <circle cx="206" cy="50" r="44" fill="#ffc400" opacity="0.85" filter="url(#nbBadgeGlow)"/>
  <circle cx="206" cy="50" r="36" fill="url(#nbBadge)" stroke="#3a2a00" stroke-width="4"/>
  <path d="M206 26 L229 52 L215 52 L215 74 L197 74 L197 52 L183 52 Z" fill="#2a1d00"/>
</svg>
'''
open(out, 'w', encoding='utf-8').write(svg)
print(out)
