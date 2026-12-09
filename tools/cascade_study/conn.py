"""Connectivity baseline for the cascade study: fail every voxel with first-solve utilization >= T,
then drop whatever is no longer connected to the ground (6-neighbour flood from y = 0).
Predicted lost = failed + cut off. Compare with the true lost set. usage: python conn.py datadir"""
import glob, sys, time
import numpy as np

sys.argv = sys.argv[:2]
NX, NY, NZ = 128, 64, 128


def load(path):
    with open(path, "rb") as f:
        h = np.frombuffer(f.read(16), dtype=np.uint32)
        n = int(h[3])
        g = np.frombuffer(f.read(n), dtype=np.uint8)
        u = np.frombuffer(f.read(4 * n), dtype=np.float32)
        f.read(n); f.read(n)
        l = np.frombuffer(f.read(n), dtype=np.uint8)
    sh = (NZ, NY, NX)
    return g.reshape(sh).astype(bool), u.reshape(sh), l.reshape(sh).astype(bool)


def grounded_after(mask):
    """Voxels of `mask` connected to the y = 0 layer inside `mask`."""
    cur = np.zeros_like(mask)
    cur[:, 0, :] = mask[:, 0, :]
    while True:
        nxt = cur.copy()
        nxt[1:] |= cur[:-1]; nxt[:-1] |= cur[1:]
        nxt[:, 1:] |= cur[:, :-1]; nxt[:, :-1] |= cur[:, 1:]
        nxt[:, :, 1:] |= cur[:, :, :-1]; nxt[:, :, :-1] |= cur[:, :, 1:]
        nxt &= mask
        if (nxt == cur).all():
            return cur
        cur = nxt


def main():
    files = sorted(glob.glob(sys.argv[1] + "/s*.bin"))
    Ts = [1.0, 0.9, 0.8, 0.7, 0.6, 0.5, 0.4]
    tot = {T: np.zeros(3) for T in Ts}
    totc = {T: np.zeros(3) for T in Ts}   # connectivity step only (cut off, not failed by stress)
    t0 = time.time()
    per = []
    for p in files:
        G, u, lost = load(p)
        lost &= G
        if lost.sum() == 0 and (u >= 0.4).sum() == 0:
            continue
        row = [p.split("\\")[-1], int(lost.sum())]
        for T in Ts:
            failed = G & (u >= T)
            keep = G & ~failed
            cut = G & ~grounded_after(keep) & ~failed
            pred = failed | cut
            tp = float((pred & lost).sum()); fp = float((pred & ~lost).sum()); fn = float((~pred & lost).sum())
            tot[T] += (tp, fp, fn)
            row += [int(pred.sum())]
        per.append(row)
    print("%d samples with loss or load above 0.4, %.0f s" % (len(per), time.time() - t0))
    print("T     precision recall  (stress threshold, then cut-off pieces dropped)")
    for T in Ts:
        tp, fp, fn = tot[T]
        print("%.1f   %.2f      %.2f" % (T, tp / max(tp + fp, 1), tp / max(tp + fn, 1)))
    print("largest cascades: true lost vs predicted at T=1.0 / 0.8 / 0.6")
    for r in sorted(per, key=lambda r: -r[1])[:8]:
        print("  %s: %d vs %d / %d / %d" % (r[0], r[1], r[2], r[4], r[6]))


main()
