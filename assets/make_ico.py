"""Generate multi-resolution .ico for hibernate-ctl from assets/app.png.

Windows ICO containers with PNG-compressed entries (Vista+) preserve alpha and
are read by both LoadImage/LoadIcon (Win32) and the Explorer thumbnail/icon UI.
Sizes cover the full surface area we care about:

  16 - small title bar, small tray fallback, taskbar at 100%
  24 - small taskbar at 125%
  32 - large title bar / Alt-Tab / default tray
  48 - Explorer large icons, "All Programs" entry
  64 - Explorer X-Large
  128 - hi-DPI taskbar at 200% (1.25x of 96dpi base)
  256 - modern hi-DPI (jumbo taskbar thumbnails, Settings tiles)

Requires Pillow. When Pillow is missing the script exits 0 *without* touching
the pre-generated src/app.ico, so a plain `cmake --build` still works on a
machine without Pillow (the checked-in .ico is the fallback). CMake also
guards the custom command with an `import PIL` probe for the same reason.

`app.png` must carry real alpha (RGBA). A version without alpha renders as an
opaque square behind the glyph in the title bar/taskbar - if the artwork ever
comes back as an opaque bitmap with a baked-in transparency checkerboard, run
`make_icon_master.py` first to matte the background out into real alpha.
"""
from pathlib import Path

try:
    from PIL import Image
except ImportError:  # pragma: no cover - 环境相关，见模块 docstring
    import sys

    print("make_ico.py: 未安装 Pillow，跳过 app.ico 生成（沿用已提交的 src/app.ico）",
          file=sys.stderr)
    raise SystemExit(0)

ROOT = Path(__file__).resolve().parent            # cpp/assets/
OUT  = ROOT.parent / "src" / "app.ico"              # cpp/src/app.ico
src = ROOT / "app.png"
dst = OUT
sizes = [16, 24, 32, 48, 64, 128, 256]

img = Image.open(src)
# Keep real alpha (RGBA): the ICO entries are PNG-compressed and Windows uses
# them on the title bar / taskbar / Alt-Tab, so transparency has to survive.
# An opaque source is still a *valid* ICO but renders as a solid square behind
# the glyph - warn loudly instead of shipping that silently.
if img.mode != "RGBA":
    img = img.convert("RGBA")
a_lo, a_hi = img.getchannel("A").getextrema()
if a_hi == 0:
    raise SystemExit(f"{src.name}: alpha 全为 0，拒绝生成不可见图标")
if a_lo == 255:
    print(f"  warn: {src.name} 不含透明像素，标题栏/任务栏会出现底色方块"
          f"（先跑 make_icon_master.py 抠背景）")

base = max(img.size)
print(f"source: {src.name}  size={img.size}  mode={img.mode}")

# Build downscaled variants. For 256 we use the original 1:1 if the source is
# at least 256 wide/tall; otherwise upscale once. We *never* upscale past
# the source (would just blur native detail).
scaled = []
for s in sizes:
    if s <= base and img.size[0] >= s and img.size[1] >= s:
        # Native downscale from the source bitmap - LANCZOS keeps the moon
        # silhouette and clock hands crisp.
        scaled.append(img.resize((s, s), Image.LANCZOS))
    else:
        # Up-scale: only used for tiny sources. Skip instead of fabricating
        # detail we don't have.
        print(f"  skip size {s} (source too small)")
        continue

if not scaled:
    raise SystemExit("no sizes generated - source too small?")

dst.parent.mkdir(parents=True, exist_ok=True)
# sizes= argument lets Pillow write a proper multi-resolution ICO container
# with one entry per size. Each entry is PNG-compressed and RGBA.
img.save(
    dst,
    format="ICO",
    sizes=[(im.width, im.height) for im in scaled],
    append_images=scaled[1:],
)
print(f"wrote: {dst}  entries={[im.size for im in scaled]}  bytes={dst.stat().st_size}")

# Self-check: the ICO container must carry exactly one entry per generated size
# and every entry must keep an alpha channel. LoadImage picks entries by size,
# so a silently dropped size means a blurry (upscaled) surface somewhere.
import struct

blob = dst.read_bytes()
count = struct.unpack("<H", blob[4:6])[0]
if count != len(scaled):
    raise SystemExit(f"ICO 自检失败：期望 {len(scaled)} 档，实际 {count} 档")
off = 6
for i in range(count):
    w, h, _c, _r, _p, _bpp, size, offset = struct.unpack("<BBBBHHII", blob[off:off + 16])
    off += 16
    entry = blob[offset:offset + size]
    if entry[:8] != b"\x89PNG\r\n\x1a\n" or entry[25] != 6:  # color type 6 = RGBA
        raise SystemExit(f"ICO 自检失败：第 {i} 档不是 RGBA PNG（{w or 256}x{h or 256}）")
print(f"verified: {count} 档 RGBA PNG 条目 -> {dst.name}")
