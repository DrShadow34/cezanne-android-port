"""Night: a burst of YUV 4:2:0 (I420) frames merged into one, in numpy.

The camera cannot expose longer than a frame (AGC tops out at ~33 ms and
gain 64 on the main sensor), so low light means noise; averaging N frames
cuts it by sqrt(N). Hand shake between frames is a translation at these
intervals (~40 ms): estimated by phase correlation on a quarter of the
resolution, refined at half, applied as whole pixels. Moving things would
ghost: per pixel each frame is weighed by how far it is from the reference
(the sharpest frame) after a blur that keeps noise from deciding, the
threshold from the reference's own noise level.

    y, u, v, info = night(frames)      # frames: [(y, u, v), ...]"""
import numpy as np

from portrait import box, down, resize


def sharpness(y):
    """Laplacian energy on a quarter of the resolution"""
    q = down(y, 4)
    lap = 4 * q[1:-1, 1:-1] - q[:-2, 1:-1] - q[2:, 1:-1] - q[1:-1, :-2] - q[1:-1, 2:]
    return float((lap * lap).mean())


def phase_shift(a, b):
    """(dy, dx) with b shifted by it ~ a (whole pixels of these arrays)"""
    win = np.outer(np.hanning(a.shape[0]), np.hanning(a.shape[1])).astype(np.float32)
    A = np.fft.rfft2((a - a.mean()) * win)
    B = np.fft.rfft2((b - b.mean()) * win)
    R = A * np.conj(B)
    R /= np.maximum(np.abs(R), 1e-6)
    r = np.fft.irfft2(R, s=a.shape)
    dy, dx = np.unravel_index(np.argmax(r), r.shape)
    if dy > a.shape[0] // 2:
        dy -= a.shape[0]
    if dx > a.shape[1] // 2:
        dx -= a.shape[1]
    return int(dy), int(dx)


def shift(x, dy, dx):
    """x moved by (dy, dx), edges repeated"""
    h, w = x.shape
    ys = np.clip(np.arange(h) - dy, 0, h - 1)
    xs = np.clip(np.arange(w) - dx, 0, w - 1)
    return x[ys][:, xs]


def noise_sigma(y):
    """the noise of a frame: median absolute deviation of a high-pass"""
    q = y[::2, ::2].astype(np.float32)
    d = q[1:, 1:] - q[:-1, 1:] - q[1:, :-1] + q[:-1, :-1]
    return float(np.median(np.abs(d))) / 0.6745 / 2 + 0.5


def night(frames, log=print):
    n = len(frames)
    ys = [f[0].astype(np.float32) for f in frames]
    H, W = ys[0].shape
    sharp = [sharpness(y) for y in ys]
    ref = int(np.argmax(sharp))
    sigma = noise_sigma(ys[ref])

    # alignment: quarter resolution, then a refinement at half
    rq = down(ys[ref], 4)
    rh = down(ys[ref], 2)
    shifts = []
    for i, y in enumerate(ys):
        if i == ref:
            shifts.append((0, 0))
            continue
        dy, dx = phase_shift(rq, down(y, 4))
        dy, dx = 4 * dy, 4 * dx
        yh = down(shift(y, dy, dx), 2)
        ry, rx = phase_shift(rh, yh)
        shifts.append((dy + 2 * ry, dx + 2 * rx))

    # merge: weights from the blurred difference to the reference
    thr = 3.0 * sigma
    acc_y = np.zeros((H, W), np.float32)
    wsum = np.zeros((H, W), np.float32)
    hc, wc = frames[0][1].shape
    acc_u = np.zeros((hc, wc), np.float32)
    acc_v = np.zeros((hc, wc), np.float32)
    wsum_c = np.zeros((hc, wc), np.float32)
    ref_small = down(ys[ref], 2)
    used = []
    for i, (y, (dy, dx)) in enumerate(zip(ys, shifts)):
        ya = shift(y, dy, dx)
        if i == ref:
            w = np.ones((H, W), np.float32)
            wc_ = np.ones((hc, wc), np.float32)
        else:
            d = box(np.abs(down(ya, 2) - ref_small), 2)
            wh = np.clip(1 - (d - thr) / thr, 0, 1).astype(np.float32)
            w = resize(wh, H, W)
            wc_ = wh[:hc, :wc]
        acc_y += w * ya
        wsum += w
        u = shift(frames[i][1].astype(np.float32), dy // 2, dx // 2)
        v = shift(frames[i][2].astype(np.float32), dy // 2, dx // 2)
        acc_u += wc_ * u
        acc_v += wc_ * v
        wsum_c += wc_
        used.append(round(float(w.mean()), 2))
    y = acc_y / wsum
    u = acc_u / wsum_c
    v = acc_v / wsum_c
    info = {'frames': n, 'reference': ref, 'shifts': shifts, 'weights': used,
            'noise': round(sigma, 2)}
    return (np.clip(np.rint(y), 0, 255).astype(np.uint8),
            np.clip(np.rint(u), 0, 255).astype(np.uint8),
            np.clip(np.rint(v), 0, 255).astype(np.uint8), info)
