"""Portrait (background blur) on the APU's masks, in numpy: cezanne-linux-port
cezanne-photo's portraitApu() and blurBackground() (OpenCV there) for the
Android camera extensions, on a YUV 4:2:0 picture (I420: Y, then U, V at
half resolution) as the camera gives it, so the 16 MP picture is never
turned into RGB.

    out = portrait(y, u, v, rotation, people, segment, depth, strength)

segment(rgb320) / depth(rgb256) run the networks (the worker's); rotation
(0 / 90 / 180 / 270, clockwise) turns the picture upright for them (sideways
they find no subject). Returns (y, u, v, info) or None when there is no
subject in front of the background.

Steps as in cezanne-photo:
1. The subject mask (U^2-Net), the relative depth (MiDaS); at a quarter of
   the resolution the depth is snapped to the picture's edges (guided
   filter), the focus is the subject's median depth, the far background
   the 10th percentile; a mask behind the median depth is refused, what
   lies well behind the subject is cut from it.
2. The alpha matte: the mask refined by guided filters (quarter, then full
   resolution), contrast-stretched.
3. Blur strength: the depth difference to the focus, at least 0.35 outside
   the subject, smoothed over about the blur radius.
4. Blur at a quarter of the resolution: disc kernels of 6 radii up to
   1.8 % of the width (FFT here), from the background pixels only, mixed by
   the strength; the subject kept sharp."""
import numpy as np

SEG = 320
DEPTH = 256


def box(x, r):
    """mean over (2r+1)^2, borders reflected (OpenCV's boxFilter default)"""
    k = 2 * r + 1
    p = np.pad(x, r, mode='reflect')
    c = np.cumsum(p, axis=0, dtype=np.float64)
    c = np.vstack([np.zeros((1, c.shape[1])), c])
    s = c[k:] - c[:-k]
    c = np.cumsum(s, axis=1)
    c = np.hstack([np.zeros((c.shape[0], 1)), c])
    s = c[:, k:] - c[:, :-k]
    return (s / (k * k)).astype(np.float32)


def guided(I, p, r, eps):
    """guided filter (He et al.), single-channel guide"""
    mI, mp = box(I, r), box(p, r)
    a = (box(I * p, r) - mI * mp) / (box(I * I, r) - mI * mI + eps)
    b = mp - a * mI
    return box(a, r) * I + box(b, r)


def fast_guided(I, p, r, eps, s=4):
    """the fast guided filter (He & Sun): the coefficients at 1/s of the
    resolution (radius r / s), applied to the full guide (5.3 s -> ~1 s for
    16 MP, the same matte)"""
    Is, ps = down(I, s), down(p, s)
    rs = max(r // s, 1)
    mI, mp = box(Is, rs), box(ps, rs)
    a = (box(Is * ps, rs) - mI * mp) / (box(Is * Is, rs) - mI * mI + eps)
    b = mp - a * mI
    h, w = I.shape
    return resize(box(a, rs), h, w) * I + resize(box(b, rs), h, w)


def down(x, f):
    """area downscale by an integer factor (the remainder cropped)"""
    h, w = x.shape[0] // f, x.shape[1] // f
    x = x[:h * f, :w * f].astype(np.float32)
    return x.reshape(h, f, w, f, *x.shape[2:]).mean(axis=(1, 3))


def resize(x, h, w):
    """bilinear, pixel centres aligned (OpenCV's INTER_LINEAR)"""
    def axis(n_in, n_out):
        s = (np.arange(n_out, dtype=np.float32) + 0.5) * n_in / n_out - 0.5
        s = np.clip(s, 0, n_in - 1)
        i0 = np.floor(s).astype(np.int32)
        i1 = np.minimum(i0 + 1, n_in - 1)
        return i0, i1, (s - i0).astype(np.float32)
    y0, y1, fy = axis(x.shape[0], h)
    x0, x1, fx = axis(x.shape[1], w)
    t = x[y0] * (1 - fy)[:, None] + x[y1] * fy[:, None]
    return t[:, x0] * (1 - fx)[None, :] + t[:, x1] * fx[None, :]


def resize_nearest_rgb(rgb, n):
    h, w = rgb.shape[:2]
    return rgb[np.arange(n) * h // n][:, np.arange(n) * w // n]


def gauss(x, sigma):
    """three box passes (~ a Gaussian of that sigma)"""
    r = max(int(round(np.sqrt(12 * sigma * sigma / 3 + 1) / 2 - 0.5)), 1)
    for _ in range(3):
        x = box(x, r)
    return x


class DiscBlur:
    """sum(planes * weight) / sum(weight) over discs of several radii (FFT
    convolution): the inputs are transformed once, padded for the largest
    radius"""
    def __init__(self, planes, weight, rmax):
        self.k = k = int(np.ceil(rmax))
        self.h, self.w = weight.shape
        self.H, self.W = self.h + 2 * k, self.w + 2 * k
        self.F = [np.fft.rfft2(np.pad(a, k, mode='reflect'))
                  for a in [weight] + [p * weight for p in planes]]

    def __call__(self, radius):
        k, h, w, H, W = self.k, self.h, self.w, self.H, self.W
        r = int(np.ceil(radius))
        yy, xx = np.mgrid[-r:r + 1, -r:r + 1]
        disc = (np.hypot(xx, yy) <= radius + 0.5).astype(np.float32)
        kern = np.zeros((H, W), np.float32)
        kern[:2 * r + 1, :2 * r + 1] = disc
        K = np.fft.rfft2(kern)
        out = [np.fft.irfft2(f * K, s=(H, W))[k + r:k + r + h, k + r:k + r + w] for f in self.F]
        den = np.maximum(out[0], 1e-3)
        return [o / den for o in out[1:]]


def to_rgb(y, u, v):
    """BT.601 full range (the camera's JPEG convention), float 0..255"""
    y = y.astype(np.float32)
    u = u.astype(np.float32) - 128
    v = v.astype(np.float32) - 128
    rgb = np.stack([y + 1.402 * v, y - 0.344136 * u - 0.714136 * v, y + 1.772 * u], axis=-1)
    return np.clip(rgb, 0, 255)


def rotate(x, rotation):
    """clockwise by rotation degrees"""
    return np.rot90(x, -(rotation // 90) % 4)


def unrotate(x, rotation):
    return np.rot90(x, (rotation // 90) % 4)


def portrait(y, u, v, rotation, people, segment, depth, strength=1.0, log=print):
    import time
    times = []
    t0 = [time.monotonic()]

    def lap(name):
        t = time.monotonic()
        times.append(f'{name} {t - t0[0]:.2f}')
        t0[0] = t
    H, W = y.shape
    q = 4
    qh, qw = H // q, W // q
    # quarter resolution YUV 4:4:4 (U, V are half resolution already)
    yq = down(y, q)
    uq, vq = down(u, 2)[:qh, :qw], down(v, 2)[:qh, :qw]
    rgbq = to_rgb(yq, uq, vq)

    def net_input(n):
        return np.ascontiguousarray(resize_nearest_rgb(rotate(rgbq, rotation), n)).astype(np.uint8)

    lap('prep')
    sal = unrotate(segment(net_input(SEG)), rotation)
    lap('segment')
    if (sal > 0.5).mean() < 0.01:
        log('portrait: no subject')
        return None
    gq = yq / 255
    aq = np.clip(resize(sal.astype(np.float32), qh, qw), 0, 1)

    dmap = depth(net_input(DEPTH)) if depth else None
    lap('depth')
    df, dfar, step = 1.0, 0.0, 1.0
    dq = None
    if dmap is not None:
        dmap = unrotate(dmap, rotation).astype(np.float32)
        dmap = (dmap - dmap.min()) / max(float(dmap.max() - dmap.min()), 1e-6)
        dq = guided(gq, resize(dmap, qh, qw), 8, 1e-3)
        sub = dq[::2, ::2]
        fv = sub[aq[::2, ::2] > 0.5]
        df = float(np.median(fv)) if fv.size else 1.0
        dfar = float(np.percentile(sub, 10))
        step = max(df - dfar, 0.1)
        dmed = float(np.median(sub))
        if df < dmed - 0.05:
            log(f'portrait: the mask lies behind most of the picture (depth {df:.2f}, median {dmed:.2f})')
            return None
        gate = np.clip((dq - (dfar + 0.35 * step)) / (0.3 * step), 0, 1)
        aq = aq * gate
    aq = np.clip(guided(gq, aq, 8, 1e-3), 0, 1)
    area = float((aq > 0.5).mean())
    if area < 0.01:
        log('portrait: no subject in front of the background')
        return None

    lap('mask')
    # blur strength at quarter resolution
    if dq is None:
        cq = 1 - aq
    else:
        coc = np.clip(np.abs(dq - df) / (0.5 * step), 0.35, 1.0)
        coc = gauss(coc, W * 0.018 / q / 2)
        cq = coc * (1 - aq)

    # blurred background (quarter resolution, YUV 4:4:4)
    rmax = W * 0.018 / q * strength
    levels = [0, 0.15, 0.3, 0.5, 0.75, 1.0]
    wB = (1 - aq).astype(np.float32)
    planes = [yq, uq, vq]
    blur = DiscBlur(planes, wB, rmax)
    acc = [np.zeros((qh, qw), np.float32) for _ in planes]
    wsum = np.zeros((qh, qw), np.float32)
    for i, lv in enumerate(levels):
        rad = lv * rmax
        layer = planes if rad < 0.5 else blur(rad)
        l0 = levels[i - 1] if i else lv - 1
        l1 = levels[i + 1] if i + 1 < len(levels) else lv + 1
        wgt = np.where(cq <= lv, (cq - l0) / (lv - l0), (l1 - cq) / (l1 - lv))
        wgt = np.clip(wgt, 0, 1).astype(np.float32)
        for a, l in zip(acc, layer):
            a += l * wgt
        wsum += wgt
    wsum = np.maximum(wsum, 1e-3)
    by, bu, bv = (a / wsum for a in acc)
    lap('blur')

    # the matte at full resolution, edges from the picture
    Ig = y.astype(np.float32) / 255
    A = np.clip(fast_guided(Ig, np.clip(resize(aq, H, W), 0, 1), 12, 1e-3), 0, 1)
    A = np.clip((A - 0.25) / 0.5, 0, 1)
    C = resize(cq, H, W) * (1 - A)
    keep = np.minimum(A + (1 - np.minimum(C * 4, 1)), 1)
    out_y = keep * y + (1 - keep) * resize(by, H, W)
    keep2 = down(keep, 2)[:u.shape[0], :u.shape[1]]
    hu, wu = u.shape
    out_u = keep2 * u + (1 - keep2) * resize(bu, hu, wu)
    out_v = keep2 * v + (1 - keep2) * resize(bv, hu, wu)
    lap('compose')
    info = {'subject': round(area, 3), 'depth': dq is not None,
            'focus': round(df, 2), 'far': round(dfar, 2), 'times': ', '.join(times)}
    return (np.clip(np.rint(out_y), 0, 255).astype(np.uint8),
            np.clip(np.rint(out_u), 0, 255).astype(np.uint8),
            np.clip(np.rint(out_v), 0, 255).astype(np.uint8), info)
