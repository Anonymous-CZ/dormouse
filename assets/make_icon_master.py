"""app.png 透明化：把源图里被烘焙进来的「透明棋盘格」抠成真正的 alpha 通道。

背景来源：`app.png` 原本是「月牙 + 时钟」图稿，但导出的位图把编辑器用来表示
透明的棋盘格一起烤进了像素里（两个中性浅灰调 236 / 254 交替的方块），并且丢失
了 alpha（PNG color type 2 = 无 alpha）。结果就是标题栏/任务栏里图标带着一个
灰方块底色（见 2026-09-12 的截图）。

做法（几何 + 局部背景估计，不依赖颜色阈值去猜前景）：
1. 标记「确定是背景」的像素：中性灰（通道极差 <= 6）且接近 236 或 254 两个调。
2. 从图像四边做 4 连通洪水填充，只走这些像素 —— 得到外部区域（exterior）。
   内部同色像素（比如时钟的白色表盘）不会被填充到，因此不会被误抠。
3. exterior 全透明。
4. 贴着 exterior 的 2px 边缘带单独估 alpha：
   - 有彩度的像素（月牙的蓝）：按 p = a*g + (1-a)*b 反解 a = 1 - min(p/b)，
     再反预乘回前景色；
   - 中性像素（时钟的灰色描边）：与局部背景差 <= 6 视为背景残留 -> 透明，
     否则保留不透明（避免把灰描边整体吃掉）。
5. 其余内部像素保持不透明原色。

一次性工具：只有当 `app.png` 需要重新抠图时才跑，产物直接覆盖 `app.png`（RGBA），
随后由 make_ico.py 切多分辨率 ICO。
"""

from collections import deque
from pathlib import Path
from statistics import median

from PIL import Image

ROOT = Path(__file__).resolve().parent
PNG = ROOT / "app.png"

TONE_LIGHT, TONE_DARK = 254, 236   # 棋盘格两个调的实测值
TONE_TOL = 6                       # 单通道容差
NEUTRAL_SPAN = 6                   # |max-min| 小于它视为中性灰


def is_neutral(p):
    return max(p) - min(p) <= NEUTRAL_SPAN


def is_certain_bg(p):
    if not is_neutral(p):
        return False
    return abs(p[0] - TONE_LIGHT) <= TONE_TOL or abs(p[0] - TONE_DARK) <= TONE_TOL


def main():
    img = Image.open(PNG)
    src_mode = img.mode
    if img.mode in ("RGBA", "LA") and img.getchannel("A").getextrema()[0] < 255:
        raise SystemExit(
            f"{PNG.name} 已经带真实 alpha；这是「修复被烤进棋盘格的图稿」的一次性脚本，"
            "对已透明化的文件重复执行会先破坏背景分类。")
    rgb = img.convert("RGB")
    px = rgb.load()
    w, h = rgb.size
    print(f"source: {PNG.name} {w}x{h} mode={src_mode}")

    n = w * h
    # 1) 确定性背景掩码
    certain = bytearray(n)
    for y in range(h):
        base = y * w
        for x in range(w):
            if is_certain_bg(px[x, y]):
                certain[base + x] = 1

    # 2) 从四边洪水填充
    exterior = bytearray(n)
    q = deque()
    for x in range(w):
        for y in (0, h - 1):
            i = y * w + x
            if certain[i] and not exterior[i]:
                exterior[i] = 1
                q.append(i)
    for y in range(h):
        for x in (0, w - 1):
            i = y * w + x
            if certain[i] and not exterior[i]:
                exterior[i] = 1
                q.append(i)
    while q:
        i = q.popleft()
        y, x = divmod(i, w)
        if x > 0 and certain[i - 1] and not exterior[i - 1]:
            exterior[i - 1] = 1; q.append(i - 1)
        if x + 1 < w and certain[i + 1] and not exterior[i + 1]:
            exterior[i + 1] = 1; q.append(i + 1)
        if y > 0 and certain[i - w] and not exterior[i - w]:
            exterior[i - w] = 1; q.append(i - w)
        if y + 1 < h and certain[i + w] and not exterior[i + w]:
            exterior[i + w] = 1; q.append(i + w)
    n_ext = sum(exterior)
    print(f"exterior: {n_ext} px ({n_ext * 100.0 / n:.1f}%)")

    # 2b) 清掉外部区域里的孤立小像素块：源图棋盘格有少量噪声/抗锯齿残留，
    #     它们既不属于两个棋盘格调、也不与图像边缘连通，会变成飘着的脏点。
    #     只保留最大的连通域（图稿本体），其余一律并进 exterior。
    seen = bytearray(n)
    comps = []
    for start in range(n):
        if exterior[start] or seen[start]:
            continue
        comp = []
        seen[start] = 1
        dq = deque([start])
        while dq:
            i = dq.popleft()
            comp.append(i)
            y, x = divmod(i, w)
            for nx, ny in ((x - 1, y), (x + 1, y), (x, y - 1), (x, y + 1)):
                if 0 <= nx < w and 0 <= ny < h:
                    j = ny * w + nx
                    if not exterior[j] and not seen[j]:
                        seen[j] = 1
                        dq.append(j)
        comps.append(comp)
    comps.sort(key=len, reverse=True)
    if comps:
        keep_min = len(comps[0]) * 0.02
        dropped = 0
        for comp in comps[1:]:
            if len(comp) < keep_min:
                for i in comp:
                    exterior[i] = 1
                dropped += len(comp)
        print(f"components: {len(comps)}  kept={sum(1 for c in comps if len(c) >= keep_min)}"
              f"  dropped_px={dropped}")

    # 内部区域里贴着 exterior 的像素 = 边缘带（2 圈）
    band = bytearray(n)
    for y in range(1, h - 1):
        base = y * w
        for x in range(1, w - 1):
            i = base + x
            if exterior[i]:
                continue
            for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1), (1, 1), (1, -1), (-1, 1), (-1, -1)):
                if exterior[(y + dy) * w + (x + dx)]:
                    band[i] = 1
                    break
    print(f"band: {sum(band)} px")

    out = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    op = out.load()

    for y in range(h):
        for x in range(w):
            i = y * w + x
            if exterior[i]:
                continue                       # 透明
            p = px[x, y]
            if not band[i]:
                op[x, y] = (p[0], p[1], p[2], 255)   # 内部实心
                continue
            # 局部背景：相邻 exterior 像素的逐通道中位数
            vals = [[], [], []]
            for dy in (-1, 0, 1):
                yy = y + dy
                if yy < 0 or yy >= h:
                    continue
                for dx in (-1, 0, 1):
                    xx = x + dx
                    if xx < 0 or xx >= w:
                        continue
                    if exterior[yy * w + xx]:
                        b0 = px[xx, yy]
                        vals[0].append(b0[0]); vals[1].append(b0[1]); vals[2].append(b0[2])
            if not vals[0]:
                op[x, y] = (p[0], p[1], p[2], 255)
                continue
            bg = tuple(int(median(v)) for v in vals)

            if is_neutral(p):
                # 灰描边：与背景几乎同色 -> 背景残留，直接透明；否则保留
                if max(abs(p[c] - bg[c]) for c in range(3)) <= TONE_TOL:
                    continue
                op[x, y] = (p[0], p[1], p[2], 255)
                continue

            # 彩色（月牙）：反解 alpha + 反预乘
            ratios = [p[c] / bg[c] for c in range(3) if bg[c] > 0]
            a = 1.0 - min(ratios)
            if a <= 0.02:
                continue
            if a >= 0.98:
                op[x, y] = (p[0], p[1], p[2], 255)
                continue
            g = []
            for c in range(3):
                v = (p[c] - (1.0 - a) * bg[c]) / a
                g.append(max(0, min(255, int(round(v)))))
            op[x, y] = (g[0], g[1], g[2], int(round(a * 255)))

    lo, hi = out.getchannel("A").getextrema()
    hist = out.getchannel("A").histogram()          # 256 桶，索引即 alpha
    opaque = sum(hist[251:])
    clear = sum(hist[:5])
    print(f"alpha range: {lo}..{hi}")
    print(f"opaque: {opaque} ({opaque * 100.0 / n:.1f}%)  fully clear: {clear} ({clear * 100.0 / n:.1f}%)")

    out.save(PNG)
    print(f"wrote {PNG} (RGBA)")


if __name__ == "__main__":
    main()
