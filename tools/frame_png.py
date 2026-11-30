"""frame_png.py <frame.raw> <out.png> [--all]: the unit's frame (480 x 256 RGB565, pixel index y + ((479 - x) << 8),
216 rows shown; docs: research/knowledge/firmware-facts.md) as a PNG. --all keeps the 256 rows."""
import sys
from PIL import Image
raw = open(sys.argv[1], 'rb').read()
rows = 256 if '--all' in sys.argv else 216
img = Image.new('RGB', (480, rows))
px = img.load()
for x in range(480):
    for y in range(rows):
        i = (y + ((479 - x) << 8)) * 2
        v = raw[i] | raw[i + 1] << 8
        r, g, b = (v >> 11) & 31, (v >> 5) & 63, v & 31
        px[x, y] = (r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2)
img.save(sys.argv[2])
print(sys.argv[2])
