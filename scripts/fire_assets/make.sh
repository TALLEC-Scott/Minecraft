#!/bin/bash
# Regenerate the game's fire assets (the project's own): the fire animation
# (assets/Textures/fire_0..7.png), the flint and flint-and-steel sprites
# (assets/Textures/items/) and the fire sounds (assets/Sounds/fire/).
# Needs uv and ffmpeg. The sounds are re-encoded with ffmpeg's libvorbis:
# the game's stb_vorbis can't read every encoder's Ogg streams.
set -e
cd "$(dirname "$0")/../.."
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT

uv run --with pillow --with numpy python -I scripts/fire_assets/fire.py "$OUT/fire_animated.png"
uv run --with pillow python -I scripts/fire_assets/items.py "$OUT"
uv run --with numpy --with scipy --with soundfile python -I scripts/fire_assets/sounds.py "$OUT"

# The texture array takes one 16×16 image per layer: split the 8 frames.
uv run --with pillow python -I -c "
import sys
from PIL import Image
strip = Image.open(sys.argv[1]).convert('RGBA')
for i in range(8):
    strip.crop((0, 16 * i, 16, 16 * i + 16)).save(f'assets/Textures/fire_{i}.png')
" "$OUT/fire_animated.png"
cp "$OUT/flint.png" "$OUT/flint_and_steel.png" assets/Textures/items/

mkdir -p assets/Sounds/fire
enc() { ffmpeg -v error -y -i "$1" -c:a libvorbis -q:a 5 -ac 1 "$2"; }
for i in 1 2 3; do
    enc "$OUT/fire_crackle.$i.ogg" "assets/Sounds/fire/fire$i.ogg"
    enc "$OUT/fire_extinguish.$i.ogg" "assets/Sounds/fire/extinguish$i.ogg"
done
enc "$OUT/flint_and_steel.ogg" assets/Sounds/fire/ignite.ogg
echo "Fire assets written."
