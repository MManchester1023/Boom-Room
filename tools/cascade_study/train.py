"""Cascade predictor study: can the first-solve load field predict which voxels end up lost?
numpy only. usage: python train.py datadir
"""
import glob, sys, time
import numpy as np

NX, NY, NZ = 128, 64, 128


def load(path):
    with open(path, "rb") as f:
        h = np.frombuffer(f.read(16), dtype=np.uint32)
        n = int(h[3])
        g = np.frombuffer(f.read(n), dtype=np.uint8)
        u = np.frombuffer(f.read(4 * n), dtype=np.float32)
        m = np.frombuffer(f.read(n), dtype=np.uint8)
        d = np.frombuffer(f.read(n), dtype=np.uint8)
        l = np.frombuffer(f.read(n), dtype=np.uint8)
    sh = (NZ, NY, NX)
    return [a.reshape(sh) for a in (g, u, m, d, l)]


def box_sum(a, r):
    """Sum over a (2r+1)^3 box, zero padded."""
    out = a.astype(np.float32)
    for ax in range(3):
        pad = [(0, 0)] * 3
        pad[ax] = (r + 1, r)
        c = np.cumsum(np.pad(out, pad), axis=ax, dtype=np.float64)
        n = out.shape[ax]
        hi = np.take(c, np.arange(2 * r + 1, 2 * r + 1 + n), axis=ax)
        lo = np.take(c, np.arange(0, n), axis=ax)
        out = (hi - lo).astype(np.float32)
    return out


def dilate_dist(mask, maxd):
    """Chebyshev-ish distance (6-neighbour steps) to the mask, capped at maxd+1."""
    dist = np.full(mask.shape, maxd + 1, dtype=np.float32)
    cur = mask.copy()
    dist[cur] = 0
    for k in range(1, maxd + 1):
        nxt = cur.copy()
        nxt[1:] |= cur[:-1]; nxt[:-1] |= cur[1:]
        nxt[:, 1:] |= cur[:, :-1]; nxt[:, :-1] |= cur[:, 1:]
        nxt[:, :, 1:] |= cur[:, :, :-1]; nxt[:, :, :-1] |= cur[:, :, 1:]
        dist[nxt & ~cur] = k
        cur = nxt
    return dist


def features(g, u, m, d):
    G = g.astype(bool)
    uu = np.where(G, u, 0.0).astype(np.float32)
    over = (uu >= 1.0)
    overf = over.astype(np.float32)
    Gf = G.astype(np.float32)
    F = {}
    F["u"] = uu
    F["logu"] = np.log10(uu + 1e-3)
    for r in (1, 2, 4):
        cnt = np.maximum(box_sum(Gf, r), 1)
        F[f"umean{r}"] = box_sum(uu, r) / cnt
        F[f"over{r}"] = box_sum(overf, r) / cnt
        F[f"solid{r}"] = cnt / float((2 * r + 1) ** 3)
    F["over8"] = box_sum(overf, 8) / np.maximum(box_sum(Gf, 8), 1)
    F["umax1"] = np.maximum.reduce([np.roll(uu, s, a) for a in range(3) for s in (-1, 1)] + [uu])
    dist = dilate_dist(over, 12)
    F["dist_over"] = dist / 13.0
    F["near"] = (dist <= 12).astype(np.float32)
    ys = np.arange(NY, dtype=np.float32).reshape(1, NY, 1) / NY
    F["height"] = np.broadcast_to(ys, G.shape)
    F["damage"] = d.astype(np.float32) / 255.0
    nover = float(over.sum())
    F["gl_over"] = np.full(G.shape, np.log10(nover + 1.0), dtype=np.float32)
    F["gl_frac"] = np.full(G.shape, nover / max(float(G.sum()), 1.0) * 100, dtype=np.float32)
    # column support: grounded voxels directly below / above in the same column
    below = np.cumsum(Gf, axis=1)
    F["below"] = below / NY
    F["above"] = (below[:, -1:, :] - below) / NY
    names = list(F.keys())
    return names, F


def sigmoid(x):
    return 1.0 / (1.0 + np.exp(-np.clip(x, -30, 30)))


class MLP:
    def __init__(self, nin, h=32, seed=0):
        rng = np.random.default_rng(seed)
        self.W1 = rng.normal(0, 1 / np.sqrt(nin), (nin, h)).astype(np.float32)
        self.b1 = np.zeros(h, np.float32)
        self.W2 = rng.normal(0, 1 / np.sqrt(h), (h, h)).astype(np.float32)
        self.b2 = np.zeros(h, np.float32)
        self.W3 = rng.normal(0, 1 / np.sqrt(h), (h, 1)).astype(np.float32)
        self.b3 = np.zeros(1, np.float32)
        self.params = [self.W1, self.b1, self.W2, self.b2, self.W3, self.b3]
        self.m = [np.zeros_like(p) for p in self.params]
        self.v = [np.zeros_like(p) for p in self.params]
        self.t = 0

    def forward(self, x):
        a1 = np.maximum(x @ self.W1 + self.b1, 0)
        a2 = np.maximum(a1 @ self.W2 + self.b2, 0)
        z = (a2 @ self.W3 + self.b3)[:, 0]
        return z, (x, a1, a2)

    def step(self, x, y, w, lr=3e-3):
        z, (x, a1, a2) = self.forward(x)
        p = sigmoid(z)
        dz = ((p - y) * w / len(y)).astype(np.float32)[:, None]
        gW3 = a2.T @ dz; gb3 = dz.sum(0)
        da2 = dz @ self.W3.T * (a2 > 0)
        gW2 = a1.T @ da2; gb2 = da2.sum(0)
        da1 = da2 @ self.W2.T * (a1 > 0)
        gW1 = x.T @ da1; gb1 = da1.sum(0)
        self.t += 1
        for i, (p_, g_) in enumerate(zip(self.params, [gW1, gb1, gW2, gb2, gW3, gb3])):
            self.m[i] = 0.9 * self.m[i] + 0.1 * g_
            self.v[i] = 0.999 * self.v[i] + 0.001 * g_ * g_
            mh = self.m[i] / (1 - 0.9 ** self.t); vh = self.v[i] / (1 - 0.999 ** self.t)
            p_ -= lr * mh / (np.sqrt(vh) + 1e-8)

    def predict(self, x):
        return sigmoid(self.forward(x)[0])


def prf(pred, true):
    tp = float((pred & true).sum()); fp = float((pred & ~true).sum()); fn = float((~pred & true).sum())
    prec = tp / max(tp + fp, 1); rec = tp / max(tp + fn, 1)
    return prec, rec, tp, fp, fn


def main():
    t0 = time.time()
    files = sorted(glob.glob(sys.argv[1] + "/s*.bin"))
    print(len(files), "samples")
    S = []
    for p in files:
        g, u, m, d, l = load(p)
        G = g.astype(bool)
        lost = (l > 0) & G
        names, F = features(g, u, m, d)
        S.append((p, G, lost, F))
    print("features", len(names), "built in %.0f s" % (time.time() - t0))
    # sample-level split
    idx = np.arange(len(S))
    rng = np.random.default_rng(1)
    rng.shuffle(idx)
    ntest = max(1, len(S) // 5)
    test, train = idx[:ntest], idx[ntest:]
    # which samples have any loss at all
    nlost = np.array([s[2].sum() for s in S])
    print("samples with loss: %d of %d; lost voxels min/median/max among those: %d / %d / %d" % (
        (nlost > 0).sum(), len(S), nlost[nlost > 0].min() if (nlost > 0).any() else 0,
        np.median(nlost[nlost > 0]) if (nlost > 0).any() else 0, nlost.max()))
    # restriction: lost voxels farther than 12 steps from any first-solve overload
    far = sum(float((s[2] & (s[3]["near"] == 0)).sum()) for s in S)
    print("lost voxels beyond 12 voxels of any first-solve overload: %.1f%% (model cannot reach them)" % (100 * far / max(nlost.sum(), 1)))

    def rows(sample_ids, neg_keep=0.05, seed=0):
        r = np.random.default_rng(seed)
        X, Y = [], []
        for i in sample_ids:
            p, G, lost, F = S[i]
            sel = G & (F["near"] > 0)
            keep = sel & (lost | (r.random(G.shape) < neg_keep))
            X.append(np.stack([F[n][keep] for n in names], 1)); Y.append(lost[keep])
        return np.concatenate(X).astype(np.float32), np.concatenate(Y).astype(np.float32)

    X, Y = rows(train)
    mu, sd = X.mean(0), X.std(0) + 1e-6
    Xn = (X - mu) / sd
    print("train rows", len(Y), "positives %.1f%%" % (100 * Y.mean()))
    net = MLP(len(names))
    w = np.where(Y > 0, 1.0, 1.0 / 0.05).astype(np.float32) * 0 + np.where(Y > 0, 1.0, 20.0)  # undo the 5% negative subsampling
    w = (w / w.mean()).astype(np.float32)
    rngb = np.random.default_rng(2)
    for ep in range(12):
        perm = rngb.permutation(len(Y))
        for s in range(0, len(Y), 4096):
            b = perm[s:s + 4096]
            net.step(Xn[b], Y[b], w[b])
    print("trained in %.0f s" % (time.time() - t0))

    def evaluate(ids, thr):
        out = []
        for i in ids:
            p, G, lost, F = S[i]
            base = G & (F["u"] >= 1.0)
            sel = G & (F["near"] > 0)
            pr = np.zeros(G.shape, bool)
            xs = np.stack([F[n][sel] for n in names], 1).astype(np.float32)
            pr[sel] = net.predict((xs - mu) / sd) > thr
            out.append((i, lost.sum(), base.sum(), pr.sum(), prf(base, lost), prf(pr, lost)))
        return out

    for thr in (0.3, 0.5, 0.7):
        res = evaluate(test, thr)
        tot = lambda k: [sum(r[4][k] if False else 0 for r in res)]
        # pooled over test samples
        bt = np.sum([r[4][2:] for r in res], 0); mt = np.sum([r[5][2:] for r in res], 0)
        bp, br = bt[0] / max(bt[0] + bt[1], 1), bt[0] / max(bt[0] + bt[2], 1)
        mp, mr = mt[0] / max(mt[0] + mt[1], 1), mt[0] / max(mt[0] + mt[2], 1)
        print("thr %.1f pooled test: first-solve rule precision %.2f recall %.2f | model precision %.2f recall %.2f" % (thr, bp, br, mp, mr))
    print("per test sample (true lost / rule predicts / model predicts @0.5):")
    for r in evaluate(test, 0.5):
        print("  %s: %d / %d / %d   rule P/R %.2f/%.2f  model P/R %.2f/%.2f" % (
            S[r[0]][0].split("\\")[-1], r[1], r[2], r[3], r[4][0], r[4][1], r[5][0], r[5][1]))
    print("done in %.0f s" % (time.time() - t0))


main()
