#include "sim/fem.h"

#include <algorithm>
#include <cmath>

#include "core/thread_pool.h"
#include "sim/material.h"

namespace {

// Isotropic elasticity matrix (Voigt: xx, yy, zz, xy, yz, zx; engineering shear) for E = 1.
void elasticity(double nu, double d[6][6]) {
    const double lam = nu / ((1 + nu) * (1 - 2 * nu));
    const double mu = 1 / (2 * (1 + nu));
    for (int i = 0; i < 6; ++i)
        for (int j = 0; j < 6; ++j) d[i][j] = 0;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) d[i][j] = lam;
        d[i][i] = lam + 2 * mu;
        d[3 + i][3 + i] = mu;
    }
}

// Strain-displacement matrix of a unit cube hex8 at reference point (xi, eta, zeta).
// Local node l = i + 2j + 4k sits at (i, j, k).
void strain_matrix(double xi, double eta, double zeta, double b[6][24]) {
    for (int r = 0; r < 6; ++r)
        for (int c = 0; c < 24; ++c) b[r][c] = 0;
    for (int l = 0; l < 8; ++l) {
        const double sx = (l & 1) ? 1 : -1, sy = (l & 2) ? 1 : -1, sz = (l & 4) ? 1 : -1;
        // dN/dx = 2 dN/dxi for a unit cube (x = (xi + 1) / 2).
        const double nx = 2 * 0.125 * sx * (1 + sy * eta) * (1 + sz * zeta);
        const double ny = 2 * 0.125 * sy * (1 + sx * xi) * (1 + sz * zeta);
        const double nz = 2 * 0.125 * sz * (1 + sx * xi) * (1 + sy * eta);
        const int c = 3 * l;
        b[0][c] = nx;
        b[1][c + 1] = ny;
        b[2][c + 2] = nz;
        b[3][c] = ny; b[3][c + 1] = nx;
        b[4][c + 1] = nz; b[4][c + 2] = ny;
        b[5][c] = nz; b[5][c + 2] = nx;
    }
}

// Eigenvalues of a symmetric 3x3 matrix, returned largest first.
void principal(const double s[6], double& s1, double& s2, double& s3) {
    const double a = s[0], b = s[1], c = s[2], xy = s[3], yz = s[4], zx = s[5];
    const double p1 = xy * xy + yz * yz + zx * zx;
    const double q = (a + b + c) / 3;
    if (p1 < 1e-30 * (1 + q * q)) {
        double e[3] = {a, b, c};
        std::sort(e, e + 3);
        s1 = e[2]; s2 = e[1]; s3 = e[0];
        return;
    }
    const double p2 = (a - q) * (a - q) + (b - q) * (b - q) + (c - q) * (c - q) + 2 * p1;
    const double p = std::sqrt(p2 / 6);
    const double ba = (a - q) / p, bb = (b - q) / p, bc = (c - q) / p, bxy = xy / p, byz = yz / p, bzx = zx / p;
    double r = 0.5 * (ba * (bb * bc - byz * byz) - bxy * (bxy * bc - byz * bzx) + bzx * (bxy * byz - bb * bzx));
    r = std::clamp(r, -1.0, 1.0);
    const double phi = std::acos(r) / 3;
    s1 = q + 2 * p * std::cos(phi);
    s3 = q + 2 * p * std::cos(phi + 2.0943951023931953);
    s2 = 3 * q - s1 - s3;
}

}  // namespace

namespace {
constexpr int kCoarseKe = MAT_COUNT;     // averaged element used on coarse levels
constexpr double kCoarseNu = 0.25;
constexpr double kJacobiOmega = 0.6;
constexpr int kSmoothSweeps = 2;
constexpr size_t kCoarsestNodes = 800;
constexpr size_t kMaxLevels = 6;

void unit_stiffness(double nu, std::array<double, 24 * 24>& k) {
    const double g = 1 / std::sqrt(3.0);
    double d[6][6];
    elasticity(nu, d);
    k.fill(0);
    for (int q = 0; q < 8; ++q) {
        double b[6][24];
        strain_matrix((q & 1) ? g : -g, (q & 2) ? g : -g, (q & 4) ? g : -g, b);
        double db[6][24];
        for (int r = 0; r < 6; ++r)
            for (int c = 0; c < 24; ++c) {
                double s = 0;
                for (int t = 0; t < 6; ++t) s += d[r][t] * b[t][c];
                db[r][c] = s;
            }
        const double w = 0.125;  // det J of the unit cube, Gauss weights are 1
        for (int r = 0; r < 24; ++r)
            for (int c = 0; c < 24; ++c) {
                double s = 0;
                for (int t = 0; t < 6; ++t) s += b[t][r] * db[t][c];
                k[r * 24 + c] += w * s;
            }
    }
}
}  // namespace

FemSolver::FemSolver() {
    ke_.resize(MAT_COUNT + 1);
    for (int m = 1; m < MAT_COUNT; ++m) unit_stiffness(material(uint8_t(m)).poisson, ke_[m]);
    unit_stiffness(kCoarseNu, ke_[kCoarseKe]);
    double b[6][24];
    strain_matrix(0, 0, 0, b);
    for (int r = 0; r < 6; ++r)
        for (int c = 0; c < 24; ++c) bc_[r * 24 + c] = b[r][c];
}

void FemSolver::add_element(Level& L, int x, int y, int z, uint8_t ke) {
    const int32_t e = int32_t(L.elemNodes.size());
    std::array<int32_t, 8> nodes;
    for (int l = 0; l < 8; ++l) {
        const size_t gn = L.grid_node(x + (l & 1), y + ((l >> 1) & 1), z + ((l >> 2) & 1));
        int32_t n = L.nodeOfGrid[gn];
        if (n < 0) {
            n = int32_t(L.nodeGrid.size());
            L.nodeOfGrid[gn] = n;
            L.nodeGrid.push_back(int32_t(gn));
            std::array<int32_t, 8> empty;
            empty.fill(-1);
            L.nodeSlots.push_back(empty);
        }
        nodes[l] = n;
        L.nodeSlots[n][l] = e;
    }
    L.elemCell.push_back({x, y, z});
    L.elemNodes.push_back(nodes);
    L.elemKe.push_back(ke);
}

void FemSolver::finish_level(Level& L) {
    const size_t nn = L.nodeGrid.size();
    L.fixed.assign(nn, 0);
    for (size_t n = 0; n < nn; ++n) L.fixed[n] = ((size_t(L.nodeGrid[n]) / L.gnx) % L.gny) == 0;
    L.elemScale.assign(L.elemNodes.size(), 0);
    L.x.assign(nn * 3, 0);
    L.b.assign(nn * 3, 0);
    L.r.assign(nn * 3, 0);
}

void FemSolver::build(const World& w, const std::vector<uint8_t>& active) {
    const int gnx = w.nx + 1, gny = w.ny + 1, gnz = w.nz + 1;
    const size_t gridNodes = size_t(gnx) * gny * gnz;
    if (levels_.empty() || levels_[0].gnx != gnx || levels_[0].gny != gny || levels_[0].gnz != gnz) {
        levels_.assign(1, Level{});
        levels_[0].gnx = gnx; levels_[0].gny = gny; levels_[0].gnz = gnz;
        levels_[0].nodeOfGrid.assign(gridNodes, -1);
        uGrid_.assign(gridNodes * 3, 0.f);
    }
    Level& L0 = levels_[0];
    // Keep the old solution as the starting guess, then forget the old mesh.
    for (size_t n = 0; n < L0.nodeGrid.size(); ++n) {
        const size_t gn = size_t(L0.nodeGrid[n]);
        for (int d = 0; d < 3; ++d) uGrid_[gn * 3 + d] = float(u_[n * 3 + d]);
        L0.nodeOfGrid[gn] = -1;
    }
    {
        Level fresh;
        fresh.gnx = gnx; fresh.gny = gny; fresh.gnz = gnz;
        fresh.nodeOfGrid.swap(L0.nodeOfGrid);
        levels_.assign(1, std::move(fresh));
    }
    Level& L = levels_[0];
    elemVoxel_.clear();
    elemMat_.clear();
    for (size_t v = 0; v < w.count(); ++v) {
        if (!active[v]) continue;
        int x, y, z;
        w.coords(v, x, y, z);
        add_element(L, x, y, z, w.mat[v]);
        elemVoxel_.push_back(int32_t(v));
        elemMat_.push_back(w.mat[v]);
    }
    finish_level(L);

    const size_t nn = L.nodeGrid.size(), ndof = nn * 3;
    f_.assign(ndof, 0);
    u_.assign(ndof, 0);
    for (size_t n = 0; n < nn; ++n)
        if (!L.fixed[n])
            for (int d = 0; d < 3; ++d) u_[n * 3 + d] = uGrid_[size_t(L.nodeGrid[n]) * 3 + d];
    const double vol = double(kVoxelSize) * kVoxelSize * kVoxelSize;
    totalWeight_ = 0;
    for (size_t e = 0; e < elemVoxel_.size(); ++e) {
        const double wgt = material(elemMat_[e]).density * kGravity * vol;
        totalWeight_ += wgt;
        for (int l = 0; l < 8; ++l) f_[size_t(L.elemNodes[e][l]) * 3 + 1] -= wgt / 8;
    }
    fNorm_ = 0;
    for (size_t i = 0; i < ndof; ++i)
        if (!L.fixed[i / 3]) fNorm_ += f_[i] * f_[i];
    fNorm_ = std::sqrt(fNorm_);
    r_.assign(ndof, 0);
    z_.assign(ndof, 0);
    p_.assign(ndof, 0);
    ap_.assign(ndof, 0);

    while (levels_.back().nodeGrid.size() > kCoarsestNodes && levels_.size() < kMaxLevels) build_coarse(levels_.size() - 1);
    update_stiffness(w);
}

void FemSolver::build_coarse(size_t fi) {
    Level C;
    {
        const Level& F = levels_[fi];
        const int cx = (F.gnx - 1 + 1) / 2, cy = (F.gny - 1 + 1) / 2, cz = (F.gnz - 1 + 1) / 2;  // coarse cells
        C.gnx = cx + 1; C.gny = cy + 1; C.gnz = cz + 1;
        C.nodeOfGrid.assign(size_t(C.gnx) * C.gny * C.gnz, -1);
        std::vector<int32_t> cellElem(size_t(cx) * cy * cz, -1);
        std::vector<int32_t> parent(F.elemCell.size());
        for (size_t e = 0; e < F.elemCell.size(); ++e) {
            const auto& c = F.elemCell[e];
            const int x = c[0] / 2, y = c[1] / 2, z = c[2] / 2;
            int32_t& ce = cellElem[size_t(x) + size_t(cx) * (size_t(y) + size_t(cy) * z)];
            if (ce < 0) {
                ce = int32_t(C.elemNodes.size());
                add_element(C, x, y, z, uint8_t(kCoarseKe));
            }
            parent[e] = ce;
        }
        finish_level(C);
        levels_[fi].elemParent = std::move(parent);
    }
    levels_.push_back(std::move(C));
    Level& F = levels_[fi];
    Level& Cl = levels_.back();

    // Trilinear prolongation: a fine node at even grid coordinate sits on a coarse node,
    // at odd coordinate halfway between two.
    const size_t fn = F.nodeGrid.size();
    F.pNode.assign(fn, {});
    F.pW.assign(fn, {});
    std::vector<int32_t> count(Cl.nodeGrid.size() + 1, 0);
    for (size_t n = 0; n < fn; ++n) {
        const size_t g = size_t(F.nodeGrid[n]);
        const int gx = int(g % F.gnx), gy = int((g / F.gnx) % F.gny), gz = int(g / (size_t(F.gnx) * F.gny));
        int ax[2], ay[2], az[2];
        float wx[2], wy[2], wz[2];
        int nx = 1, ny = 1, nz = 1;
        auto split = [](int v, int* a, float* wv, int& cnt) {
            if (v % 2 == 0) { a[0] = v / 2; wv[0] = 1; cnt = 1; }
            else { a[0] = (v - 1) / 2; a[1] = (v + 1) / 2; wv[0] = wv[1] = 0.5f; cnt = 2; }
        };
        split(gx, ax, wx, nx);
        split(gy, ay, wy, ny);
        split(gz, az, wz, nz);
        int k = 0;
        auto& pn = F.pNode[n];
        auto& pw = F.pW[n];
        pn.fill(-1);
        pw.fill(0);
        for (int i = 0; i < nx; ++i)
            for (int j = 0; j < ny; ++j)
                for (int l = 0; l < nz; ++l) {
                    const int32_t c = Cl.nodeOfGrid[Cl.grid_node(ax[i], ay[j], az[l])];
                    if (c < 0) continue;
                    pn[k] = c;
                    pw[k] = wx[i] * wy[j] * wz[l];
                    ++count[size_t(c) + 1];
                    ++k;
                }
    }
    // Restriction as a gather over coarse nodes (transpose of the prolongation).
    for (size_t c = 0; c < Cl.nodeGrid.size(); ++c) count[c + 1] += count[c];
    Cl.rStart = count;
    Cl.rFine.assign(size_t(count.back()), 0);
    Cl.rW.assign(size_t(count.back()), 0);
    std::vector<int32_t> fill(count.begin(), count.end() - 1);
    for (size_t n = 0; n < fn; ++n)
        for (int k = 0; k < 8; ++k) {
            const int32_t c = F.pNode[n][k];
            if (c < 0) continue;
            const int32_t at = fill[size_t(c)]++;
            Cl.rFine[size_t(at)] = int32_t(n);
            Cl.rW[size_t(at)] = F.pW[n][k];
        }
}

void FemSolver::update_diag(Level& L) {
    const size_t nn = L.nodeGrid.size();
    L.diagInv.assign(nn * 3, 0);
    for (size_t n = 0; n < nn; ++n) {
        if (L.fixed[n]) continue;
        for (int d = 0; d < 3; ++d) {
            double s = 0;
            for (int l = 0; l < 8; ++l) {
                const int32_t e = L.nodeSlots[n][l];
                if (e < 0) continue;
                const int row = 3 * l + d;
                s += L.elemScale[e] * ke_[L.elemKe[e]][row * 24 + row];
            }
            L.diagInv[n * 3 + d] = s > 0 ? 1 / s : 0;
        }
    }
}

void FemSolver::update_stiffness(const World& w) {
    Level& L = levels_[0];
    for (size_t e = 0; e < elemVoxel_.size(); ++e) {
        const float dmg = w.damage[size_t(elemVoxel_[e])];
        L.elemScale[e] = double(material(elemMat_[e]).youngs) * kVoxelSize * std::max(1.0 - dmg, 0.01);
    }
    // Coarse element of size 2h holding the average of its 8 cells: E_avg * 2h = sum(E h) / 4.
    for (size_t l = 1; l < levels_.size(); ++l) {
        Level& F = levels_[l - 1];
        Level& C = levels_[l];
        std::fill(C.elemScale.begin(), C.elemScale.end(), 0.0);
        for (size_t e = 0; e < F.elemScale.size(); ++e) C.elemScale[size_t(F.elemParent[e])] += F.elemScale[e] / 4;
    }
    for (Level& lv : levels_) update_diag(lv);
    converged_ = false;
}

void FemSolver::matvec(const Level& L, const std::vector<double>& in, std::vector<double>& out, bool fixedRows,
                       ThreadPool* pool, double* dotWithIn) const {
    // Two passes without write conflicts: (1) per element y_e = s_e * Ke * u_e into a
    // scratch buffer, (2) per node, sum the rows of the elements that touch it.
    const size_t ne = L.elemNodes.size(), nn = L.nodeGrid.size();
    std::vector<double>& ye = L.elemOut;
    ye.resize(ne * 24);
    auto elems = [&](size_t b, size_t e, unsigned) {
        for (size_t el = b; el < e; ++el) {
            const auto& en = L.elemNodes[el];
            double ue[24];
            for (int m = 0; m < 8; ++m) {
                const double* u = &in[size_t(en[m]) * 3];
                ue[3 * m] = u[0]; ue[3 * m + 1] = u[1]; ue[3 * m + 2] = u[2];
            }
            const double* k = ke_[L.elemKe[el]].data();
            const double s = L.elemScale[el];
            // Ke is symmetric, so sum its columns scaled by u: vectorises across rows.
            double acc[24] = {};
            for (int c = 0; c < 24; ++c) {
                const double uc = ue[c];
                const double* kc = k + c * 24;
                for (int r = 0; r < 24; ++r) acc[r] += kc[r] * uc;
            }
            double* y = &ye[el * 24];
            for (int r = 0; r < 24; ++r) y[r] = s * acc[r];
        }
    };
    std::vector<double> partial(pool ? pool->size() : 1, 0.0);
    auto nodes = [&](size_t b, size_t e, unsigned chunk) {
        double dot = 0;
        for (size_t n = b; n < e; ++n) {
            double y0 = 0, y1 = 0, y2 = 0;
            if (fixedRows || !L.fixed[n]) {
                for (int l = 0; l < 8; ++l) {
                    const int32_t el = L.nodeSlots[n][l];
                    if (el < 0) continue;
                    const double* y = &ye[size_t(el) * 24 + 3 * l];
                    y0 += y[0]; y1 += y[1]; y2 += y[2];
                }
            }
            out[n * 3] = y0; out[n * 3 + 1] = y1; out[n * 3 + 2] = y2;
            dot += y0 * in[n * 3] + y1 * in[n * 3 + 1] + y2 * in[n * 3 + 2];
        }
        partial[chunk] = dot;
    };
    if (pool) {
        pool->parallel_for(ne, elems);
        pool->parallel_for(nn, nodes);
    } else {
        elems(0, ne, 0);
        nodes(0, nn, 0);
    }
    if (dotWithIn) {
        double s = 0;
        for (double v : partial) s += v;
        *dotWithIn = s;
    }
}

void FemSolver::residual(Level& L, ThreadPool& pool) {
    matvec(L, L.x, L.r, false, &pool, nullptr);
    pool.parallel_for(L.r.size(), [&](size_t b, size_t e, unsigned) {
        for (size_t i = b; i < e; ++i) L.r[i] = L.fixed[i / 3] ? 0 : L.b[i] - L.r[i];
    });
}

void FemSolver::smooth(Level& L, int sweeps, bool zeroStart, ThreadPool& pool) {
    for (int s = 0; s < sweeps; ++s) {
        if (s == 0 && zeroStart) {
            pool.parallel_for(L.x.size(), [&](size_t b, size_t e, unsigned) {
                for (size_t i = b; i < e; ++i) L.x[i] = kJacobiOmega * L.diagInv[i] * L.b[i];
            });
            continue;
        }
        residual(L, pool);
        pool.parallel_for(L.x.size(), [&](size_t b, size_t e, unsigned) {
            for (size_t i = b; i < e; ++i) L.x[i] += kJacobiOmega * L.diagInv[i] * L.r[i];
        });
    }
}

void FemSolver::coarse_solve(Level& L, ThreadPool& pool) {
    // Jacobi-preconditioned CG to a loose tolerance; the level is small.
    const size_t n = L.x.size();
    std::fill(L.x.begin(), L.x.end(), 0.0);
    std::vector<double> r = L.b, z(n), p(n), ap(n);
    double rz = 0, bb = 0;
    for (size_t i = 0; i < n; ++i) {
        if (L.fixed[i / 3]) r[i] = 0;
        z[i] = L.diagInv[i] * r[i];
        p[i] = z[i];
        rz += r[i] * z[i];
        bb += r[i] * r[i];
    }
    if (bb == 0) return;
    for (int it = 0; it < 60; ++it) {
        double pAp = 0;
        matvec(L, p, ap, false, &pool, &pAp);
        if (!(pAp > 0)) break;
        const double a = rz / pAp;
        double rr = 0, rzn = 0;
        for (size_t i = 0; i < n; ++i) {
            L.x[i] += a * p[i];
            r[i] -= a * ap[i];
            z[i] = L.diagInv[i] * r[i];
            rr += r[i] * r[i];
            rzn += r[i] * z[i];
        }
        if (rr < 1e-4 * bb) break;
        const double beta = rzn / rz;
        rz = rzn;
        for (size_t i = 0; i < n; ++i) p[i] = z[i] + beta * p[i];
    }
}

void FemSolver::vcycle(size_t l, ThreadPool& pool) {
    Level& L = levels_[l];
    if (l + 1 == levels_.size()) {
        coarse_solve(L, pool);
        return;
    }
    smooth(L, kSmoothSweeps, true, pool);
    residual(L, pool);
    Level& C = levels_[l + 1];
    pool.parallel_for(C.nodeGrid.size(), [&](size_t b, size_t e, unsigned) {
        for (size_t c = b; c < e; ++c) {
            double s0 = 0, s1 = 0, s2 = 0;
            for (int32_t k = C.rStart[c]; k < C.rStart[c + 1]; ++k) {
                const size_t f = size_t(C.rFine[size_t(k)]) * 3;
                const double wt = C.rW[size_t(k)];
                s0 += wt * L.r[f]; s1 += wt * L.r[f + 1]; s2 += wt * L.r[f + 2];
            }
            const bool fx = C.fixed[c];
            C.b[c * 3] = fx ? 0 : s0; C.b[c * 3 + 1] = fx ? 0 : s1; C.b[c * 3 + 2] = fx ? 0 : s2;
        }
    });
    vcycle(l + 1, pool);
    pool.parallel_for(L.nodeGrid.size(), [&](size_t b, size_t e, unsigned) {
        for (size_t n = b; n < e; ++n) {
            if (L.fixed[n]) continue;
            for (int k = 0; k < 8; ++k) {
                const int32_t c = L.pNode[n][k];
                if (c < 0) continue;
                const double wt = L.pW[n][k];
                for (int d = 0; d < 3; ++d) L.x[n * 3 + d] += wt * C.x[size_t(c) * 3 + d];
            }
        }
    });
    smooth(L, kSmoothSweeps, false, pool);
}

void FemSolver::precondition(ThreadPool& pool) {
    Level& L = levels_[0];
    if (levels_.size() == 1) {
        for (size_t i = 0; i < z_.size(); ++i) z_[i] = L.diagInv[i] * r_[i];
        return;
    }
    L.b = r_;
    vcycle(0, pool);
    z_ = L.x;
}

void FemSolver::restart(ThreadPool& pool) {
    converged_ = false;
    if (empty() || fNorm_ == 0) {
        relRes_ = 0;
        converged_ = true;
        return;
    }
    const Level& L = levels_[0];
    matvec(L, u_, ap_, false, &pool, nullptr);
    double rr = 0;
    for (size_t i = 0; i < r_.size(); ++i) {
        r_[i] = L.fixed[i / 3] ? 0 : f_[i] - ap_[i];
        rr += r_[i] * r_[i];
    }
    relRes_ = std::sqrt(rr) / fNorm_;
    precondition(pool);
    double rz = 0;
    for (size_t i = 0; i < r_.size(); ++i) {
        p_[i] = z_[i];
        rz += r_[i] * z_[i];
    }
    rz_ = rz;
}

int FemSolver::iterate(int maxIters, double tol, ThreadPool& pool) {
    if (empty() || fNorm_ == 0) {
        converged_ = true;
        relRes_ = 0;
        return 0;
    }
    const Level& L = levels_[0];
    const size_t ndof = u_.size();
    std::vector<double> prr(pool.size()), prz(pool.size());
    int it = 0;
    for (; it < maxIters; ++it) {
        if (relRes_ < tol) break;
        double pAp = 0;
        matvec(L, p_, ap_, false, &pool, &pAp);
        if (!(pAp > 0)) break;
        const double alpha = rz_ / pAp;
        // Flexible CG (Polak-Ribiere beta): the V-cycle's coarse CG makes the
        // preconditioner slightly nonlinear, so keep r_new . z_old for beta.
        std::fill(prr.begin(), prr.end(), 0.0);
        std::fill(prz.begin(), prz.end(), 0.0);
        pool.parallel_for(ndof, [&](size_t b, size_t e, unsigned c) {
            double rr = 0, rzOld = 0;
            for (size_t i = b; i < e; ++i) {
                u_[i] += alpha * p_[i];
                r_[i] -= alpha * ap_[i];
                rr += r_[i] * r_[i];
                rzOld += r_[i] * z_[i];
            }
            prr[c] = rr;
            prz[c] = rzOld;
        });
        double rr = 0, rzOld = 0;
        for (size_t c = 0; c < prr.size(); ++c) {
            rr += prr[c];
            rzOld += prz[c];
        }
        relRes_ = std::sqrt(rr) / fNorm_;
        if (relRes_ < tol) { ++it; break; }
        precondition(pool);
        std::fill(prz.begin(), prz.end(), 0.0);
        pool.parallel_for(ndof, [&](size_t b, size_t e, unsigned c) {
            double rz = 0;
            for (size_t i = b; i < e; ++i) rz += r_[i] * z_[i];
            prz[c] = rz;
        });
        double rzNew = 0;
        for (double v : prz) rzNew += v;
        const double beta = std::max(0.0, (rzNew - rzOld) / rz_);
        rz_ = rzNew;
        pool.parallel_for(ndof, [&](size_t b, size_t e, unsigned) {
            for (size_t i = b; i < e; ++i) p_[i] = z_[i] + beta * p_[i];
        });
    }
    converged_ = relRes_ < tol;
    return it;
}

void FemSolver::compute_stress(const World& w, std::vector<ElementStress>& out, ThreadPool& pool) const {
    out.resize(elemVoxel_.size());
    double dmat[MAT_COUNT][6][6];
    for (int m = 1; m < MAT_COUNT; ++m) elasticity(material(uint8_t(m)).poisson, dmat[m]);
    (void)w;
    const Level& L = levels_[0];
    pool.parallel_for(elemVoxel_.size(), [&](size_t b, size_t e, unsigned) {
        for (size_t el = b; el < e; ++el) {
            const auto& en = L.elemNodes[el];
            double ue[24];
            for (int l = 0; l < 8; ++l)
                for (int d = 0; d < 3; ++d) ue[3 * l + d] = u_[size_t(en[l]) * 3 + d];
            double eps[6];
            for (int r = 0; r < 6; ++r) {
                double s = 0;
                for (int c = 0; c < 24; ++c) s += bc_[r * 24 + c] * ue[c];
                eps[r] = s / kVoxelSize;
            }
            const Material& mt = material(elemMat_[el]);
            // Effective (undamaged) stress: damage lowers stiffness, not strength,
            // so the stress the remaining material carries is sigma / (1 - D).
            double sig[6];
            for (int r = 0; r < 6; ++r) {
                double s = 0;
                for (int c = 0; c < 6; ++c) s += dmat[elemMat_[el]][r][c] * eps[c];
                sig[r] = s * mt.youngs;
            }
            double s1, s2, s3;
            principal(sig, s1, s2, s3);
            const double vm = std::sqrt(0.5 * ((s1 - s2) * (s1 - s2) + (s2 - s3) * (s2 - s3) + (s3 - s1) * (s3 - s1)));
            double util;
            if (mt.criterion == FailureCriterion::VonMises) util = vm / mt.tensile;
            else util = std::max({s1 / mt.tensile, -s3 / mt.compressive, 0.0});
            out[el] = {float(s1), float(s3), float(vm), float(util)};
        }
    });
}

std::array<double, 3> FemSolver::displacement(int gx, int gy, int gz) const {
    if (levels_.empty()) return {0, 0, 0};
    const Level& L = levels_[0];
    if (gx < 0 || gy < 0 || gz < 0 || gx >= L.gnx || gy >= L.gny || gz >= L.gnz) return {0, 0, 0};
    const int32_t n = L.nodeOfGrid[L.grid_node(gx, gy, gz)];
    if (n < 0) return {0, 0, 0};
    return {u_[size_t(n) * 3], u_[size_t(n) * 3 + 1], u_[size_t(n) * 3 + 2]};
}

double FemSolver::ground_reaction_y() const {
    const Level& L = levels_[0];
    std::vector<double> ku(u_.size());
    matvec(L, u_, ku, true, nullptr, nullptr);
    double s = 0;
    for (size_t n = 0; n < L.nodeGrid.size(); ++n)
        if (L.fixed[n]) s += ku[n * 3 + 1] - f_[n * 3 + 1];
    return s;
}
