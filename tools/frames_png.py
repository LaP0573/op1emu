"""frames_png.py <frames dir> <out dir>: every frame buffer snapshot (op1emu --frames MS, or out/shots) as a PNG.
frames_png.py <file.raw> <file.png>: one."""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from PIL import Image

def to_png(raw, path, rows=216):
    img = Image.new('RGB', (480, rows))
    px = img.load()
    for x in range(480):
        base = (479 - x) << 8
        for y in range(rows):
            i = (y + base) * 2
            v = raw[i] | raw[i + 1] << 8
            r, g, b = (v >> 11) & 31, (v >> 5) & 63, v & 31
            px[x, y] = (r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2)
    img.save(path)

src, dst = sys.argv[1], sys.argv[2]
if src.endswith('.raw'):
    to_png(open(src, 'rb').read(), dst)
    sys.exit(0)
os.makedirs(dst, exist_ok=True)
for name in sorted(os.listdir(src)):
    if name.endswith('.raw'):
        out = os.path.join(dst, name[:-4] + '.png')
        to_png(open(os.path.join(src, name), 'rb').read(), out)
        print(out)
