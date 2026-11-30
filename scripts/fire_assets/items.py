# Own flint and flint-and-steel item sprites, 16x16, drawn as pixel maps.
import sys
from PIL import Image

OUT = sys.argv[1]
PAL = {
    ".": (0, 0, 0, 0),
    "k": (24, 24, 28, 255),     # outline
    "d": (52, 52, 58, 255),     # flint shadow
    "m": (82, 82, 90, 255),     # flint body
    "l": (118, 118, 128, 255),  # flint lit facet
    "h": (168, 168, 178, 255),  # flint edge highlight
    "g": (96, 98, 106, 255),    # steel shadow
    "S": (162, 164, 172, 255),  # steel
    "s": (214, 216, 222, 255),  # steel highlight
}

FLINT = [
    "................",
    "................",
    ".......kk.......",
    "......khlk......",
    ".....khllmk.....",
    "....khlllmmk....",
    "...khllllmmdk...",
    "...khllmmmmdk...",
    "..khllmmmmddk...",
    "..khlmmmmdddmk..",
    "..klmmmmddmmdk..",
    "...kmmmdddmddk..",
    "...kdmmddmdddk..",
    "....kddddddkk...",
    ".....kkkkkk.....",
    "................",
]

FLINT_AND_STEEL = [
    "..kkkkkkk.......",
    ".ksssssSSk......",
    "kssSSSSSggk.....",
    "ksSkkkkkkgk.....",
    "ksSk....kgk.....",
    "ksSk.....k......",
    "ksSk............",
    "kSgk............",
    "kSggk...kkk.....",
    ".kggk..khlmk....",
    "..kk..khllmmk...",
    "......khllmmdk..",
    ".....khlmmmmddk.",
    ".....klmmmmdddk.",
    "......kmmddddk..",
    ".......kkkkkk...",
]

def draw(rows, path):
    assert len(rows) == 16 and all(len(r) == 16 for r in rows), path
    img = Image.new("RGBA", (16, 16))
    for y, row in enumerate(rows):
        for x, c in enumerate(row):
            img.putpixel((x, y), PAL[c])
    img.save(path)

draw(FLINT, f"{OUT}/flint.png")
draw(FLINT_AND_STEEL, f"{OUT}/flint_and_steel.png")
