# Builds the Vectis Studio app icon (.icns), the UI logo, favicon and menu-bar template from engine/assets/vectis-logo.webp.
import sys, os, subprocess, shutil
from PIL import Image
HERE = os.path.dirname(os.path.abspath(__file__)); ROOT = os.path.dirname(HERE)
def tile():
    im = Image.open(os.path.join(HERE, 'assets', 'vectis-logo.webp')).convert('RGBA')
    return im.crop(im.getchannel('A').point(lambda a: 255 if a > 16 else 0).getbbox())
def menubar_template(t):
    # the "V" only (no dots, no lettering) as a black-on-transparent template image for the menu bar
    w, h = t.size; v = t.crop((int(w * .20), int(h * .20), int(w * .80), int(h * .72))).convert('RGBA'); out = Image.new('LA', v.size, (0, 0)); px = out.load(); vp = v.load()
    for y in range(v.size[1]):
        for x in range(v.size[0]):
            r, g, b, a = vp[x, y]; sat = max(r, g, b) - min(r, g, b); lum = (r + g + b) // 3
            if sat < 40 and lum > 95: px[x, y] = (0, min(255, int((lum - 95) * 2.2)))
    bb = out.getchannel('A').getbbox(); out = out.crop(bb)
    side = max(out.size); sq = Image.new('LA', (side, side), (0, 0)); sq.paste(out, ((side - out.size[0]) // 2, (side - out.size[1]) // 2))
    return sq
def main(out_icns, build_dir):
    t = tile(); os.makedirs(build_dir, exist_ok=True)
    # macOS icon grid: artwork ~824px centered on a 1024 canvas
    canvas = Image.new('RGBA', (1024, 1024), (0, 0, 0, 0)); art = t.resize((824, 824), Image.LANCZOS); canvas.paste(art, (100, 100), art)
    work = os.path.join(build_dir, 'AppIcon.iconset'); shutil.rmtree(work, ignore_errors=True); os.makedirs(work)
    for sz in (16, 32, 128, 256, 512):
        canvas.resize((sz, sz), Image.LANCZOS).save(f'{work}/icon_{sz}x{sz}.png'); canvas.resize((sz * 2, sz * 2), Image.LANCZOS).save(f'{work}/icon_{sz}x{sz}@2x.png')
    subprocess.run(['iconutil', '-c', 'icns', work, '-o', out_icns], check=True)
    assets = os.path.join(ROOT, 'web', 'assets'); os.makedirs(assets, exist_ok=True)
    t.resize((512, 512), Image.LANCZOS).save(os.path.join(assets, 'vectis-logo.png'), optimize=True)
    t.resize((64, 64), Image.LANCZOS).save(os.path.join(assets, 'favicon.png'), optimize=True)
    m = menubar_template(t); m.resize((36, 36), Image.LANCZOS).save(os.path.join(build_dir, 'StatusIcon@2x.png')); m.resize((18, 18), Image.LANCZOS).save(os.path.join(build_dir, 'StatusIcon.png'))
if __name__ == '__main__': main(sys.argv[1], os.path.dirname(os.path.abspath(sys.argv[1])))
