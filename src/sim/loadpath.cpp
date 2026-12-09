#include "sim/loadpath.h"

#include <algorithm>
#include <cmath>

#include "sim/material.h"

namespace {

struct Arc {
    int32_t to;
    double cap;   // residual capacity
};

// Max flow (Dinic) on a graph stored as paired arcs: arc 2k and 2k+1 are each other's reverse.
// Unlike the textbook version, the reverse arc of a face has the capacity of the opposite
// direction instead of zero, which is right for a face that carries load both ways.
class FlowGraph {
public:
    explicit FlowGraph(int nodes) : head_(size_t(nodes), -1) {}
    void add(int u, int v, double capUV, double capVU) {
        arcs_.push_back({v, capUV});
        next_.push_back(head_[size_t(u)]);
        head_[size_t(u)] = int32_t(arcs_.size() - 1);
        arcs_.push_back({u, capVU});
        next_.push_back(head_[size_t(v)]);
        head_[size_t(v)] = int32_t(arcs_.size() - 1);
    }
    double run(int s, int t, double eps) {
        const size_t n = head_.size();
        level_.assign(n, -1);
        cur_.assign(n, -1);
        double flow = 0;
        std::vector<int32_t> queue(n);
        for (;;) {
            std::fill(level_.begin(), level_.end(), -1);
            size_t qh = 0, qt = 0;
            queue[qt++] = s;
            level_[size_t(s)] = 0;
            while (qh < qt) {
                const int u = queue[qh++];
                for (int32_t a = head_[size_t(u)]; a >= 0; a = next_[size_t(a)])
                    if (arcs_[size_t(a)].cap > eps && level_[size_t(arcs_[size_t(a)].to)] < 0) {
                        level_[size_t(arcs_[size_t(a)].to)] = level_[size_t(u)] + 1;
                        queue[qt++] = arcs_[size_t(a)].to;
                    }
            }
            if (level_[size_t(t)] < 0) break;
            cur_ = head_;
            // Blocking flow by iterative DFS.
            std::vector<int32_t> path;  // arcs from s
            int u = s;
            for (;;) {
                if (u == t) {
                    double push = 1e300;
                    for (int32_t a : path) push = std::min(push, arcs_[size_t(a)].cap);
                    for (int32_t a : path) {
                        arcs_[size_t(a)].cap -= push;
                        arcs_[size_t(a ^ 1)].cap += push;
                    }
                    flow += push;
                    // Back up to the first saturated arc.
                    size_t keep = 0;
                    while (keep < path.size() && arcs_[size_t(path[keep])].cap > eps) ++keep;
                    path.resize(keep);
                    u = path.empty() ? s : arcs_[size_t(path.back())].to;
                    continue;
                }
                bool advanced = false;
                for (int32_t& a = cur_[size_t(u)]; a >= 0; a = next_[size_t(a)]) {
                    const Arc& arc = arcs_[size_t(a)];
                    if (arc.cap > eps && level_[size_t(arc.to)] == level_[size_t(u)] + 1) {
                        path.push_back(a);
                        u = arc.to;
                        advanced = true;
                        break;
                    }
                }
                if (advanced) continue;
                if (path.empty()) break;
                level_[size_t(u)] = -1;  // dead end
                const int32_t a = path.back();
                path.pop_back();
                u = path.empty() ? s : arcs_[size_t(a ^ 1)].to;
                cur_[size_t(u)] = next_[size_t(cur_[size_t(u)])];
            }
        }
        return flow;
    }
    // Nodes reachable from s through arcs with residual capacity.
    void reachable(int s, double eps, std::vector<uint8_t>& mark) const {
        mark.assign(head_.size(), 0);
        std::vector<int32_t> stack{s};
        mark[size_t(s)] = 1;
        while (!stack.empty()) {
            const int u = stack.back();
            stack.pop_back();
            for (int32_t a = head_[size_t(u)]; a >= 0; a = next_[size_t(a)]) {
                const Arc& arc = arcs_[size_t(a)];
                if (arc.cap > eps && !mark[size_t(arc.to)]) {
                    mark[size_t(arc.to)] = 1;
                    stack.push_back(arc.to);
                }
            }
        }
    }

private:
    std::vector<int32_t> head_, next_, cur_, level_;
    std::vector<Arc> arcs_;
};

}  // namespace

void find_weak_links(const World& w, const std::vector<uint8_t>& grounded, WeakLinkResult& out) {
    out.fail.clear();
    out.unsupported = 0;
    out.flowRatio = 1;
    const size_t n = w.count();
    std::vector<int32_t> id(n, -1);
    std::vector<uint32_t> voxel;
    for (size_t v = 0; v < n; ++v)
        if (grounded[v]) {
            id[v] = int32_t(voxel.size());
            voxel.push_back(uint32_t(v));
        }
    if (voxel.empty()) return;
    const int N = int(voxel.size()), S = N, T = N + 1;
    FlowGraph g(N + 2);
    const double h = kVoxelSize, area = h * h, vol = h * h * h;
    double total = 0;
    const long strideY = w.nx, strideZ = long(w.nx) * w.ny;
    for (int i = 0; i < N; ++i) {
        const size_t v = voxel[size_t(i)];
        const Material& m = material(w.mat[v]);
        const double weight = m.density * kGravity * vol;
        total += weight;
        g.add(S, i, weight, 0);
        int x, y, z;
        w.coords(v, x, y, z);
        if (y == 0) g.add(i, T, 1e30, 0);
        // Faces to the +x, +y, +z neighbours (each face once, both directions).
        const long step[3] = {1, strideY, strideZ};
        const bool has[3] = {x + 1 < w.nx, y + 1 < w.ny, z + 1 < w.nz};
        for (int a = 0; a < 3; ++a) {
            if (!has[a]) continue;
            const size_t u = size_t(long(v) + step[a]);
            if (id[u] < 0) continue;
            const Material& mu = material(w.mat[u]);
            const double health = 1.0 - std::max(w.damage[v], w.damage[u]);
            const double comp = std::min(m.compressive, mu.compressive) * area * health;
            const double tens = std::min(m.tensile, mu.tensile) * area * health;
            const double shear = std::min(std::sqrt(double(m.tensile) * m.compressive),
                                          std::sqrt(double(mu.tensile) * mu.compressive)) * area * health;
            if (a == 1) {
                // u is above v: load goes down by compression, up by tension.
                g.add(i, id[u], tens, comp);  // v -> u (upward) = tension; u -> v (downward) = compression
            } else {
                g.add(i, id[u], shear, shear);
            }
        }
    }
    const double eps = 1e-6;
    const double flow = g.run(S, T, eps);
    out.flowRatio = total > 0 ? flow / total : 1;
    if (flow >= total * (1.0 - 1e-9)) return;
    std::vector<uint8_t> mark;
    g.reachable(S, eps, mark);
    for (int i = 0; i < N; ++i) {
        if (!mark[size_t(i)]) continue;
        ++out.unsupported;
        const size_t v = voxel[size_t(i)];
        int x, y, z;
        w.coords(v, x, y, z);
        const int nb[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
        for (auto& d : nb) {
            const int a = x + d[0], b = y + d[1], c = z + d[2];
            if (!w.inside(a, b, c)) continue;
            const int32_t j = id[w.index(a, b, c)];
            if (j >= 0 && !mark[size_t(j)]) {
                out.fail.push_back(uint32_t(v));
                break;
            }
        }
    }
}
