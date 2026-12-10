"""HDR: an exposure bracket of YUV 4:2:0 (I420) frames fused into one, in
numpy (Mertens, Kautz, Van Reeth: "Exposure Fusion").

The camera brackets with manual exposure (darker, normal, brighter); each
frame is weighed per pixel by local contrast, colour saturation and how
well exposed it is (mid-grey best), the weights normalised over the frames
and the frames blended in Laplacian pyramids, so the weights' seams do not
show. Before that:
- the frames are aligned to the middle exposure (hand shake: phase
  correlation as in night.py) after matching their brightness to it;
- the brightness match is a histogram match (the ISP's tone curve is not a
  plain gamma, so the exposure ratio alone does not predict a pixel);
- what moved between the frames would ghost: where a matched frame
  differs from the reference (both well exposed there) it loses its weight.

    y, u, v, info = hdr(frames, exposures)   # frames: [(y, u, v), ...]

exposures: each frame's exposure time x gain (any unit): only the order
matters."""
import numpy as np

from night import phase_shift, shift
from portrait import box, down, resize


def match_lut(src, ref):
    """uint8 -> float lookup table that gives src the histogram of ref"""
    hs = np.bincount(src.ravel(), minlength=256).astype(np.float64)
    hr = np.bincount(ref.ravel(), minlength=256).astype(np.float64)
    cs = np.cumsum(hs) / hs.sum()
    cr = np.cumsum(hr) / hr.sum()
    # the middle of each source level's share of the cdf
    mid = cs - hs / hs.sum() / 2
    return np.interp(mid, cr, np.arange(256)).astype(np.float32)


def laplacian(x):
    p = np.pad(x, 1, mode='edge')
    return 4 * x - p[:-2, 1:-1] - p[2:, 1:-1] - p[1:-1, :-2] - p[1:-1, 2:]


def pyramid(x, levels):
    """Laplacian pyramid: box 2:1 down, bilinear up (exact reconstruction)"""
    g = [x]
    for _ in range(levels):
        g.append(down(g[-1], 2))
    out = []
    for k in range(levels):
        h, w = g[k].shape
        out.append(g[k] - resize(g[k + 1], h, w))
    out.append(g[levels])
    return out


def gauss_pyramid(w0, w1, levels):
    """weights for each pyramid level: w0 at full size, w1 at half, then down"""
    out = [w0, w1]
    while len(out) <= levels:
        out.append(down(out[-1], 2))
    return out


def collapse(p):
    x = p[-1]
    for k in range(len(p) - 2, -1, -1):
        h, w = p[k].shape
        x = p[k] + resize(x, h, w)
    return x


def hdr(frames, exposures, log=print):
    n = len(frames)
    order = [int(i) for i in np.argsort(exposures)]
    ref = order[n // 2]
    H, W = frames[0][0].shape
    hc, wc = frames[0][1].shape

    # brightness matched to the reference (quarter resolution for the match)
    yref = frames[ref][0]
    rq8 = yref[::4, ::4]
    luts = [match_lut(f[0][::4, ::4], rq8) for f in frames]

    # alignment on the matched frames: quarter, then half resolution
    rq = down(yref, 4)
    rh = down(yref, 2)
    shifts = []
    for i, f in enumerate(frames):
        if i == ref:
            shifts.append((0, 0))
            continue
        m = luts[i][f[0]]
        dy, dx = phase_shift(rq, down(m, 4))
        dy, dx = 4 * dy, 4 * dx
        ry, rx = phase_shift(rh, down(shift(m, dy, dx), 2))
        shifts.append((dy + 2 * ry, dx + 2 * rx))

    # weights at half resolution (the chroma's)
    weights = []
    ghost = []
    ref_h = rh[:hc, :wc]
    for i, f in enumerate(frames):
        dy, dx = shifts[i]
        yh = down(shift(f[0], dy, dx), 2)[:hc, :wc] / 255
        u = shift(f[1], dy // 2, dx // 2).astype(np.float32) - 128
        v = shift(f[2], dy // 2, dx // 2).astype(np.float32) - 128
        contrast = np.abs(laplacian(yh))
        saturation = np.sqrt(u * u + v * v) / 128
        exposed = np.exp(-((yh - 0.5) ** 2) / (2 * 0.2 ** 2))
        w = (contrast + 0.01) * (saturation + 0.05) * exposed + 1e-6
        if i != ref:
            # moved: the matched frame against the reference where both
            # are well exposed (not clipped, not black)
            mh = luts[i][np.clip(np.rint(yh * 255), 0, 255).astype(np.uint8)]
            d = box(np.abs(mh - ref_h), 2)
            valid = (ref_h > 12) & (ref_h < 240) & (yh * 255 > 12) & (yh * 255 < 240)
            keep = np.where(valid, np.clip(1 - (d - 20) / 20, 0, 1), 1).astype(np.float32)
            w = w * keep
            ghost.append(round(float((keep < 0.5).mean()), 3))
        else:
            w = w + 1e-4      # never all zero
            ghost.append(0.0)
        weights.append(w.astype(np.float32))
    wsum = sum(weights)
    weights = [w / wsum for w in weights]
    wsum = None

    # blend: Y at full resolution, U / V at half
    levels = max(int(np.log2(min(H, W) / 16)), 1)
    acc_y = None
    acc_u = acc_v = None
    used = []
    for i, f in enumerate(frames):
        dy, dx = shifts[i]
        wh = weights[i]
        used.append(round(float(wh.mean()), 2))
        wy = gauss_pyramid(resize(wh, H, W), wh, levels)
        py = pyramid(shift(f[0], dy, dx).astype(np.float32), levels)
        if acc_y is None:
            acc_y = [l * w for l, w in zip(py, wy)]
        else:
            for a, l, w in zip(acc_y, py, wy):
                a += l * w
        py = wy = None
        wcp = gauss_pyramid(wh, down(wh, 2), levels - 1)
        pu = pyramid(shift(f[1], dy // 2, dx // 2).astype(np.float32) - 128, levels - 1)
        pv = pyramid(shift(f[2], dy // 2, dx // 2).astype(np.float32) - 128, levels - 1)
        if acc_u is None:
            acc_u = [l * w for l, w in zip(pu, wcp)]
            acc_v = [l * w for l, w in zip(pv, wcp)]
        else:
            for a, l, w in zip(acc_u, pu, wcp):
                a += l * w
            for a, l, w in zip(acc_v, pv, wcp):
                a += l * w
    y = collapse(acc_y)
    u = collapse(acc_u) + 128
    v = collapse(acc_v) + 128
    info = {'frames': n, 'reference': ref, 'shifts': shifts, 'weights': used,
            'ghost': ghost, 'levels': levels}
    return (np.clip(np.rint(y), 0, 255).astype(np.uint8),
            np.clip(np.rint(u), 0, 255).astype(np.uint8),
            np.clip(np.rint(v), 0, 255).astype(np.uint8), info)
