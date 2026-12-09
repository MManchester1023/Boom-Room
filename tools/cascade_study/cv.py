"""5-fold cross-validation (folds split by sample) of the cascade predictor.
Keeps only the voxels within 12 steps of a first-solve overload per sample (memory).
usage: python cv.py datadir"""
import glob, sys, time
import numpy as np
import train as T

T.sys.argv = sys.argv[:2]


def main():
    t0 = time.time()
    import os
    files = [p for p in sorted(glob.glob(sys.argv[1] + "/s*.bin")) if os.path.getsize(p) == 16 + 8 * 128 * 64 * 128]  # skip partial files
    S = []   # per sample: name, X (selected voxels x features), y, lost outside selection, rule counts, total lost
    for p in files:
        g, u, m, d, l = T.load(p)
        G = g.astype(bool)
        lost = (l > 0) & G
        names, F = T.features(g, u, m, d)
        sel = G & (F["near"] > 0)
        X = np.stack([F[n][sel] for n in names], 1).astype(np.float32)
        base = G & (F["u"] >= 1.0)
        S.append(dict(name=p.split("\\")[-1], X=X, y=lost[sel], out=int((lost & ~sel).sum()),
                      rule=np.array(T.prf(base, lost)[2:]), total=int(lost.sum())))
        del F
    print(len(S), "samples, features built in %.0f s" % (time.time() - t0), flush=True)
    nl = np.array([s["total"] for s in S])
    print("samples with loss:", int((nl > 0).sum()), " with >1000 lost:", int((nl > 1000).sum()), flush=True)
    idx = np.arange(len(S)); np.random.default_rng(5).shuffle(idx)
    folds = np.array_split(idx, 5)
    thrs = (0.3, 0.5, 0.7)
    pooled = {t: np.zeros(3) for t in thrs}
    rule = np.zeros(3)
    persample = []
    for k in range(5):
        test = folds[k]; train_ids = np.concatenate([folds[j] for j in range(5) if j != k])
        r = np.random.default_rng(k)
        X, Y = [], []
        for i in train_ids:
            s = S[i]
            keep = s["y"] | (r.random(len(s["y"])) < 0.05)
            X.append(s["X"][keep]); Y.append(s["y"][keep])
        X = np.concatenate(X); Y = np.concatenate(Y).astype(np.float32)
        mu, sd = X.mean(0), X.std(0) + 1e-6
        Xn = (X - mu) / sd
        net = T.MLP(X.shape[1], seed=k)
        w = np.where(Y > 0, 1.0, 20.0).astype(np.float32); w /= w.mean()
        rb = np.random.default_rng(10 + k)
        for ep in range(12):
            perm = rb.permutation(len(Y))
            for st in range(0, len(Y), 4096):
                b = perm[st:st + 4096]
                net.step(Xn[b], Y[b], w[b])
        for i in test:
            s = S[i]
            prob = net.predict((s["X"] - mu) / sd) if len(s["y"]) else np.zeros(0)
            rule += s["rule"]
            res = {}
            for t in thrs:
                pr_ = prob > t
                tp = float((pr_ & s["y"]).sum()); fp = float((pr_ & ~s["y"]).sum()); fn = float((~pr_ & s["y"]).sum()) + s["out"]
                pooled[t] += (tp, fp, fn); res[t] = (tp, fp, fn)
            tp, fp, fn = res[0.5]
            persample.append((s["name"], s["total"], int(s["rule"][0]), int(tp + fp), tp / max(tp + fp, 1), tp / max(tp + fn, 1)))
        print("fold %d done, %.0f s" % (k, time.time() - t0), flush=True)
    pr = lambda a: (a[0] / max(a[0] + a[1], 1), a[0] / max(a[0] + a[2], 1))
    print("pooled over all folds: first-solve rule precision %.2f recall %.2f" % pr(rule))
    for t in thrs:
        print("model thr %.1f precision %.2f recall %.2f" % ((t,) + pr(pooled[t])))
    big = [r for r in persample if r[1] > 1000]
    print("samples with >1000 lost (true / rule / model@0.5, P, R):")
    for r in sorted(big, key=lambda r: -r[1]):
        print("  %s: %d / %d / %d  P %.2f R %.2f" % r)
    small = [r for r in persample if 0 < r[1] <= 1000]
    if small:
        tp = sum(r[4] * r[3] for r in small); pp = sum(r[3] for r in small); tl = sum(r[1] for r in small)
        print("samples with 1..1000 lost (%d): model recall %.2f precision %.2f" % (len(small), tp / max(tl, 1), tp / max(pp, 1)))


main()