#include "sim/fem.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>

#include "core/thread_pool.h"
#include "sim/gpu_fem.h"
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
// Chebyshev smoothing (Jacobi-preconditioned): damps the error components with
// eigenvalues of D^-1 A in [lambdaMax / kChebRatio, lambdaMax]; the coarser level
// handles the rest. Degree = matrix products per smoothing pass.
constexpr int kChebDegree = 2;
constexpr double kChebRatio = 20;
constexpr double kChebSafety = 1.15;   // power iteration underestimates lambdaMax
constexpr int kPowerIters = 8;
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
    // One unit stiffness per registered material (the game registers them before this runs).
    ke_.resize(size_t(material_count()));
    for (int m = 1; m < material_count(); ++m) unit_stiffness(material(uint8_t(m)).poisson, ke_[m]);
    // Child corner l of octant o sits at (o + l) / 2 in parent cell units, per axis.
    for (int o = 0; o < 8; ++o)
        for (int l = 0; l < 8; ++l)
            for (int a = 0; a < 8; ++a) {
                double w = 1;
                for (int ax = 0; ax < 3; ++ax) {
                    const double t = (((o >> ax) & 1) + ((l >> ax) & 1)) * 0.5;
                    w *= ((a >> ax) & 1) ? t : 1 - t;
                }
                q_[o][l][a] = w;
            }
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

void FemSolver::finish_level(Level& L, bool level0) {
    const size_t nn = L.nodeGrid.size();
    L.fixed.assign(nn, 0);
    for (size_t n = 0; n < nn; ++n) {
        L.fixed[n] = ((size_t(L.nodeGrid[n]) / L.gnx) % L.gny) == 0;
        if (level0 && windowed_ && frozenGrid_[size_t(L.nodeGrid[n])]) L.fixed[n] = 1;
        if (level0 && !extraFixed_.empty() && extraFixed_[size_t(L.nodeGrid[n])]) L.fixed[n] = 1;
    }
    L.elemScale.assign(L.elemNodes.size(), 0);
    L.x.assign(nn * 3, 0);
    L.b.assign(nn * 3, 0);
    L.r.assign(nn * 3, 0);
}

void FemSolver::build(const World& w, const std::vector<uint8_t>& active, ThreadPool* pool,
                      const std::vector<uint8_t>* window) {
    using PClock = std::chrono::steady_clock;
    auto pms = [](PClock::time_point t) { return std::chrono::duration<double, std::milli>(PClock::now() - t).count(); };
    const auto tMesh = PClock::now();
    const int gnx = w.nx + 1, gny = w.ny + 1, gnz = w.nz + 1;
    const size_t gridNodes = size_t(gnx) * gny * gnz;
    sync_u();
    if (levels_.empty() || levels_[0].gnx != gnx || levels_[0].gny != gny || levels_[0].gnz != gnz) {
        levels_.assign(1, Level{});
        levels_[0].gnx = gnx; levels_[0].gny = gny; levels_[0].gnz = gnz;
        levels_[0].nodeOfGrid.assign(gridNodes, -1);
        uGrid_.assign(gridNodes * 3, 0.f);
        uValid_.assign(gridNodes, 0);
        fGrid_.assign(gridNodes, 0.0);
        uBase_.clear();
    }
    Level& L0 = levels_[0];
    // Keep the old solution as the starting guess, then forget the old mesh. Grid nodes
    // that were not in the old mesh start at zero: their stored values are stale (from
    // before they fell or failed) and far from any useful guess.
    // (A window leaves the displacements of nodes outside it in the store, still valid.)
    const bool hadBase = !uBase_.empty();
    for (size_t n = 0; n < L0.nodeGrid.size(); ++n) {
        const size_t gn = size_t(L0.nodeGrid[n]);
        for (int d = 0; d < 3; ++d) uGrid_[gn * 3 + d] = float(u_[n * 3 + d] + (hadBase ? uBase_[n * 3 + d] : 0.0));
        uValid_[gn] = 1;
        L0.nodeOfGrid[gn] = -1;
    }
    windowed_ = window != nullptr;
    {
        // A grid node is only worth keeping if some active voxel still touches it.
        std::vector<uint8_t> touched(gridNodes, 0);
        for (size_t v = 0; v < w.count(); ++v) {
            if (!active[v]) continue;
            int x, y, z;
            w.coords(v, x, y, z);
            for (int l = 0; l < 8; ++l) touched[size_t(x + (l & 1)) + size_t(gnx) * (size_t(y + ((l >> 1) & 1)) + size_t(gny) * size_t(z + ((l >> 2) & 1)))] = 1;
        }
        for (size_t g = 0; g < gridNodes; ++g)
            if (!touched[g]) uValid_[g] = 0;
        frozenGrid_.clear();
        if (windowed_) {
            frozenGrid_.assign(gridNodes, 0);
            for (size_t v = 0; v < w.count(); ++v) {
                if (!active[v] || (*window)[v]) continue;
                int x, y, z;
                w.coords(v, x, y, z);
                for (int l = 0; l < 8; ++l) frozenGrid_[size_t(x + (l & 1)) + size_t(gnx) * (size_t(y + ((l >> 1) & 1)) + size_t(gny) * size_t(z + ((l >> 2) & 1)))] = 1;
            }
        }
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
        if (!active[v] || (windowed_ && !(*window)[v])) continue;
        int x, y, z;
        w.coords(v, x, y, z);
        add_element(L, x, y, z, w.mat[v]);
        elemVoxel_.push_back(int32_t(v));
        elemMat_.push_back(w.mat[v]);
    }
    finish_level(L, true);
    L.elemDense.assign(L.elemNodes.size(), -1);

    const size_t nn = L.nodeGrid.size(), ndof = nn * 3;
    f_.assign(ndof, 0);
    u_.assign(ndof, 0);
    uBase_.clear();
    if (windowed_) uBase_.assign(ndof, 0);
    for (size_t n = 0; n < nn; ++n) {
        const size_t gn = size_t(L.nodeGrid[n]);
        if (!uValid_[gn]) continue;
        // Window: every node (the frozen ones too) starts from its stored value, as the base.
        if (windowed_) for (int d = 0; d < 3; ++d) uBase_[n * 3 + d] = uGrid_[gn * 3 + d];
        else if (!L.fixed[n]) for (int d = 0; d < 3; ++d) u_[n * 3 + d] = uGrid_[gn * 3 + d];
    }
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
    if (windowed_) {
        // Judge the residual against the whole structure, not the window: same tolerance,
        // same meaning as a full solve. (Load of every grid node of the active voxels, y only.)
        fW_ = f_;
        totalWeight_ = 0;
        auto corner = [&](int x, int y, int z, int l) {
            return size_t(x + (l & 1)) + size_t(gnx) * (size_t(y + ((l >> 1) & 1)) + size_t(gny) * size_t(z + ((l >> 2) & 1)));
        };
        for (size_t v = 0; v < w.count(); ++v) {
            if (!active[v]) continue;
            int x, y, z;
            w.coords(v, x, y, z);
            const double wgt = material(w.mat[v]).density * kGravity * vol;
            totalWeight_ += wgt;
            for (int l = 0; l < 8; ++l) fGrid_[corner(x, y, z, l)] += wgt / 8;
        }
        double sum = 0;
        for (size_t v = 0; v < w.count(); ++v) {
            if (!active[v]) continue;
            int x, y, z;
            w.coords(v, x, y, z);
            for (int l = 0; l < 8; ++l) {
                const size_t g = corner(x, y, z, l);
                if (fGrid_[g] != 0.0) {
                    if (((g / size_t(gnx)) % size_t(gny)) != 0) sum += fGrid_[g] * fGrid_[g];
                    fGrid_[g] = 0.0;
                }
            }
        }
        fNorm_ = std::sqrt(sum);
        // A window with nothing to solve (no free node) still counts as solved.
        bool anyFree = false;
        for (size_t n = 0; n < nn && !anyFree; ++n) anyFree = !L.fixed[n];
        if (!anyFree) fNorm_ = 0;
    }
    r_.assign(ndof, 0);
    z_.assign(ndof, 0);
    p_.assign(ndof, 0);
    ap_.assign(ndof, 0);

    prof_.mesh += pms(tMesh);
    const auto tCoarse = PClock::now();
    while (levels_.back().nodeGrid.size() > kCoarsestNodes && levels_.size() < kMaxLevels) build_coarse(levels_.size() - 1);
    prof_.coarse += pms(tCoarse);
    ++prof_.builds;
    update_stiffness(w, pool);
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
        std::vector<uint8_t> octant(F.elemCell.size());
        for (size_t e = 0; e < F.elemCell.size(); ++e) {
            const auto& c = F.elemCell[e];
            const int x = c[0] / 2, y = c[1] / 2, z = c[2] / 2;
            int32_t& ce = cellElem[size_t(x) + size_t(cx) * (size_t(y) + size_t(cy) * z)];
            if (ce < 0) {
                ce = int32_t(C.elemNodes.size());
                add_element(C, x, y, z, 0);
            }
            parent[e] = ce;
            octant[e] = uint8_t((c[0] & 1) | ((c[1] & 1) << 1) | ((c[2] & 1) << 2));
        }
        finish_level(C);
        if (windowed_) {
            // A coarse node sitting on a fixed fine node (frozen boundary) is fixed too.
            for (size_t n = 0; n < C.nodeGrid.size(); ++n) {
                const size_t g = size_t(C.nodeGrid[n]);
                const int gx = int(g % size_t(C.gnx)), gy = int((g / size_t(C.gnx)) % size_t(C.gny)), gz = int(g / (size_t(C.gnx) * size_t(C.gny)));
                const int fx = 2 * gx, fy = 2 * gy, fz = 2 * gz;
                if (fx >= F.gnx || fy >= F.gny || fz >= F.gnz) continue;
                const int32_t fn = F.nodeOfGrid[F.grid_node(fx, fy, fz)];
                if (fn >= 0 && F.fixed[size_t(fn)]) C.fixed[n] = 1;
            }
        } else if (!extraFixed_.empty()) {
            // Extra fixed nodes (a piece held at a few faces): a coarse node is fixed when any fine
            // node next to it is, so no free coarse node interpolates onto a fixed fine one.
            for (size_t n = 0; n < C.nodeGrid.size(); ++n) {
                const size_t g = size_t(C.nodeGrid[n]);
                const int gx = int(g % size_t(C.gnx)), gy = int((g / size_t(C.gnx)) % size_t(C.gny)), gz = int(g / (size_t(C.gnx) * size_t(C.gny)));
                for (int k = 0; k < 27 && !C.fixed[n]; ++k) {
                    const int fx = 2 * gx + k % 3 - 1, fy = 2 * gy + (k / 3) % 3 - 1, fz = 2 * gz + k / 9 - 1;
                    if (fx < 0 || fy < 0 || fz < 0 || fx >= F.gnx || fy >= F.gny || fz >= F.gnz) continue;
                    const int32_t fn = F.nodeOfGrid[F.grid_node(fx, fy, fz)];
                    if (fn >= 0 && F.fixed[size_t(fn)]) C.fixed[n] = 1;
                }
            }
        }
        // Children of each coarse element, for the Galerkin product.
        C.childStart.assign(C.elemNodes.size() + 1, 0);
        for (int32_t p : parent) ++C.childStart[size_t(p) + 1];
        for (size_t c = 0; c < C.elemNodes.size(); ++c) C.childStart[c + 1] += C.childStart[c];
        C.childList.assign(parent.size(), 0);
        std::vector<int32_t> at(C.childStart.begin(), C.childStart.end() - 1);
        for (size_t e = 0; e < parent.size(); ++e) C.childList[size_t(at[size_t(parent[e])]++)] = int32_t(e);
        levels_[fi].elemParent = std::move(parent);
        levels_[fi].elemOctant = std::move(octant);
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
                const int32_t dn = L.elemDense[size_t(e)];
                s += dn < 0 ? L.elemScale[size_t(e)] * ke_[L.elemKe[size_t(e)]][row * 24 + row]
                            : double(L.elemK[size_t(dn) * 576 + row * 24 + row]);
            }
            L.diagInv[n * 3 + d] = s > 0 ? 1 / s : 0;
        }
    }
}

void FemSolver::update_stiffness(const World& w, ThreadPool* pool) {
    using PClock = std::chrono::steady_clock;
    auto pms = [](PClock::time_point t) { return std::chrono::duration<double, std::milli>(PClock::now() - t).count(); };
    Level& L = levels_[0];
    auto t = PClock::now();
    for (size_t e = 0; e < elemVoxel_.size(); ++e) {
        const float dmg = w.damage[size_t(elemVoxel_[e])];
        L.elemScale[e] = double(material(elemMat_[e]).youngs) * kVoxelSize * std::max(1.0 - dmg, 0.01);
    }
    if (windowed_) apply_increment();
    for (size_t l = 1; l < levels_.size(); ++l) galerkin(l, pool);
    prof_.galerkin += pms(t);
    t = PClock::now();
    for (size_t l = 0; l < levels_.size(); ++l) update_diag(levels_[l]);
    prof_.diag += pms(t);
    t = PClock::now();
    for (size_t l = 0; l + 1 < levels_.size(); ++l) estimate_lambda(l, pool);
    prof_.lambda += pms(t);
    converged_ = false;
    if (gpu_) {
        t = PClock::now();
        sync_u();
        gpuActive_ = !empty() && fNorm_ > 0 && gpu_->upload(*this);
        prof_.upload += pms(t);
    }
}

// Windowed mesh: the unknown is the change from the stored displacements (uBase_), so the load
// is whatever the weight leaves unbalanced by them (f = fW - K uBase). Frozen nodes carry
// their stored displacement in uBase_ and a zero change.
void FemSolver::apply_increment() {
    sync_u();
    const Level& L = levels_[0];
    for (size_t i = 0; i < u_.size(); ++i) {
        uBase_[i] += u_[i];
        u_[i] = 0;
    }
    matvec(L, uBase_, ap_, false, nullptr, nullptr);
    for (size_t i = 0; i < f_.size(); ++i) f_[i] = L.fixed[i / 3] ? 0 : fW_[i] - ap_[i];
}

void FemSolver::galerkin(size_t cl, ThreadPool* pool) {
    // K_parent = sum over children of Q^T K_child Q, where Q interpolates the parent's corner
    // displacements to the child's corners (the trilinear prolongation restricted to one
    // cell). Fixed fine nodes get zero rows in Q, matching the prolongation, which never
    // moves them. This is exactly the Galerkin coarse operator R A P, assembled per element.
    //
    // A cell whose 8 children share one stiffness (same material, same damage) needs no
    // product: trilinear functions on the parent are exactly representable on the children,
    // and 2x2x2 Gauss points integrate the hex8 stiffness exactly, so the result is the
    // same element at twice the size, E * 2h * Ke. Those cells keep (Ke, scale) instead of
    // a dense 24x24 matrix, which keeps most of each level as cheap as the voxel level.
    // (Fixed nodes only couple to fixed coarse nodes there, which the solver ignores.)
    const Level& F = levels_[cl - 1];
    Level& C = levels_[cl];
    const size_t ne = C.elemNodes.size();
    C.elemKe.assign(ne, 0);
    C.elemScale.assign(ne, 0);
    C.elemDense.assign(ne, -1);
    for (size_t ce = 0; ce < ne; ++ce) {
        const int32_t b = C.childStart[ce], e = C.childStart[ce + 1];
        bool same = e - b == 8;
        const size_t f0 = size_t(C.childList[size_t(b)]);
        for (int32_t k = b; same && k < e; ++k) {
            const size_t fe = size_t(C.childList[size_t(k)]);
            same = F.elemDense[fe] < 0 && F.elemKe[fe] == F.elemKe[f0] && F.elemScale[fe] == F.elemScale[f0];
        }
        if (same) {
            C.elemKe[ce] = F.elemKe[f0];
            C.elemScale[ce] = 2 * F.elemScale[f0];
        }
    }
    int32_t dense = 0;
    for (size_t ce = 0; ce < ne; ++ce)
        if (C.elemScale[ce] == 0) C.elemDense[ce] = dense++;
    C.elemK.resize(size_t(dense) * 576);

    auto work = [&](size_t b, size_t e, unsigned) {
        double kq[24 * 24];
        double acc[24 * 24];
        for (size_t ce = b; ce < e; ++ce) {
            if (C.elemDense[ce] < 0) continue;
            std::fill(acc, acc + 576, 0.0);
            for (int32_t k = C.childStart[ce]; k < C.childStart[ce + 1]; ++k) {
                const size_t fe = size_t(C.childList[size_t(k)]);
                const double(*q)[8] = q_[F.elemOctant[fe]];
                double qz[8][8];
                for (int l = 0; l < 8; ++l) {
                    const bool fx = F.fixed[size_t(F.elemNodes[fe][l])];
                    for (int a = 0; a < 8; ++a) qz[l][a] = fx ? 0 : q[l][a];
                }
                // kq = K_child * (Q kron I3): kq[r][3a+d] = sum_l K[r][3l+d] q[l][a]
                const int32_t dn = F.elemDense[fe];
                const double* kd = dn < 0 ? ke_[F.elemKe[fe]].data() : nullptr;
                const float* kf = dn < 0 ? nullptr : &F.elemK[size_t(dn) * 576];
                const double s = dn < 0 ? F.elemScale[fe] : 1.0;
                double kc[576];
                if (kd) for (int i = 0; i < 576; ++i) kc[i] = s * kd[i];
                else for (int i = 0; i < 576; ++i) kc[i] = double(kf[i]);
                for (int r = 0; r < 24; ++r) {
                    const double* kr = &kc[r * 24];
                    double* out = &kq[r * 24];
                    for (int i = 0; i < 24; ++i) out[i] = 0;
                    for (int l = 0; l < 8; ++l) {
                        const double k0 = kr[3 * l], k1 = kr[3 * l + 1], k2 = kr[3 * l + 2];
                        for (int a = 0; a < 8; ++a) {
                            const double w = qz[l][a];
                            out[3 * a] += k0 * w;
                            out[3 * a + 1] += k1 * w;
                            out[3 * a + 2] += k2 * w;
                        }
                    }
                }
                // acc += (Q kron I3)^T kq: acc[3a+d][c] += sum_l q[l][a] kq[3l+d][c]
                for (int l = 0; l < 8; ++l)
                    for (int a = 0; a < 8; ++a) {
                        const double w = qz[l][a];
                        if (w == 0) continue;
                        for (int d = 0; d < 3; ++d) {
                            const double* src = &kq[(3 * l + d) * 24];
                            double* dst = &acc[(3 * a + d) * 24];
                            for (int c = 0; c < 24; ++c) dst[c] += w * src[c];
                        }
                    }
            }
            float* out = &C.elemK[size_t(C.elemDense[ce]) * 576];
            for (int i = 0; i < 576; ++i) out[i] = float(acc[i]);
        }
    };
    if (pool) pool->parallel_for(ne, work);
    else work(0, ne, 0);
}

void FemSolver::matvec(const Level& L, const std::vector<double>& in, std::vector<double>& out, bool fixedRows,
                       ThreadPool* pool, double* dotWithIn) const {
    // Two passes without write conflicts: (1) per element y_e = K_e u_e into a scratch
    // buffer, (2) per node, sum the rows of the elements that touch it.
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
            // Ke is symmetric, so sum its columns scaled by u: vectorises across rows.
            double* y = &ye[el * 24];
            const int32_t dn = L.elemDense[el];
            if (dn >= 0) {
                const float* k = &L.elemK[size_t(dn) * 576];
                float acc[24] = {};
                for (int c = 0; c < 24; ++c) {
                    const float uc = float(ue[c]);
                    const float* kc = k + c * 24;
                    for (int r = 0; r < 24; ++r) acc[r] += kc[r] * uc;
                }
                for (int r = 0; r < 24; ++r) y[r] = acc[r];
                continue;
            }
            const double* k = ke_[L.elemKe[el]].data();
            const double s = L.elemScale[el];
            double acc[24] = {};
            for (int c = 0; c < 24; ++c) {
                const double uc = ue[c];
                const double* kc = k + c * 24;
                for (int r = 0; r < 24; ++r) acc[r] += kc[r] * uc;
            }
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
        pool->parallel_for(ne, elems, 128);  // an element product is ~600 multiply-adds
        pool->parallel_for(nn, nodes, 1024);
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

void FemSolver::cheb_coeffs(const Level& L, double& invTheta, double& c1, double& c2) const {
    // Same numbers smooth() uses (its first loop step).
    const double hi = kChebSafety * L.lambdaMax, lo = hi / kChebRatio;
    const double theta = (hi + lo) / 2, delta = (hi - lo) / 2, sigma = theta / delta;
    const double rho = 1 / sigma, rhoN = 1 / (2 * sigma - rho);
    invTheta = 1 / theta;
    c1 = rhoN * rho;
    c2 = 2 * rhoN / delta;
}

void FemSolver::sync_u() const {
    if (!uOnGpu_) return;
    gpu_->download_u(u_);
    uOnGpu_ = false;
}

void FemSolver::smooth(Level& L, bool zeroStart, bool keepResidual, ThreadPool& pool) {
    // Chebyshev iteration on D^-1 A (kChebDegree updates of x). With keepResidual,
    // leaves L.r = L.b - A L.x up to date (one more product).
    const size_t n = L.x.size();
    if (zeroStart) {
        pool.parallel_for(n, [&](size_t b, size_t e, unsigned) {
            for (size_t i = b; i < e; ++i) {
                L.x[i] = 0;
                L.r[i] = L.fixed[i / 3] ? 0 : L.b[i];
            }
        });
    } else {
        residual(L, pool);
    }
    const double hi = kChebSafety * L.lambdaMax, lo = hi / kChebRatio;
    const double theta = (hi + lo) / 2, delta = (hi - lo) / 2, sigma = theta / delta;
    double rho = 1 / sigma;
    L.d.resize(n);
    L.t.resize(n);
    pool.parallel_for(n, [&](size_t b, size_t e, unsigned) {
        for (size_t i = b; i < e; ++i) {
            L.d[i] = L.diagInv[i] * L.r[i] / theta;
            L.x[i] += L.d[i];
        }
    });
    for (int k = 0; k < kChebDegree; ++k) {
        const bool last = k + 1 == kChebDegree;
        if (last && !keepResidual) break;
        matvec(L, L.d, L.t, false, &pool, nullptr);
        const double rhoN = 1 / (2 * sigma - rho);
        const double c1 = rhoN * rho, c2 = 2 * rhoN / delta;
        pool.parallel_for(n, [&](size_t b, size_t e, unsigned) {
            for (size_t i = b; i < e; ++i) {
                L.r[i] -= L.t[i];
                if (last) continue;
                L.d[i] = c1 * L.d[i] + c2 * L.diagInv[i] * L.r[i];
                L.x[i] += L.d[i];
            }
        });
        rho = rhoN;
    }
}

void FemSolver::estimate_lambda(size_t li, ThreadPool* pool) {
    Level& L = levels_[li];
    // Largest eigenvalue of D^-1 A by power iteration from a fixed pseudo-random start.
    const size_t n = L.diagInv.size();
    std::vector<double> v(n), w(n);
    uint32_t h = 12345;
    for (size_t i = 0; i < n; ++i) {
        h = h * 1664525u + 1013904223u;
        v[i] = L.diagInv[i] > 0 ? double(h >> 8) / double(1u << 24) - 0.5 : 0;
    }
    double lam = 0, nv = 0;
    for (double x : v) nv += x * x;
    nv = std::sqrt(nv);
    std::vector<double> part(pool ? pool->size() : 1);
    auto each = [&](auto&& fn) {
        std::fill(part.begin(), part.end(), 0.0);
        if (pool) pool->parallel_for(n, [&](size_t b, size_t e, unsigned c) { part[c] = fn(b, e); });
        else part[0] = fn(0, n);
        double t = 0;
        for (double p : part) t += p;
        return t;
    };
    for (int it = 0; it < kPowerIters && nv > 0; ++it) {
        const double inv = 1 / nv;
        each([&](size_t b, size_t e) { for (size_t i = b; i < e; ++i) v[i] *= inv; return 0.0; });
        matvec(L, v, w, false, pool, nullptr);
        nv = std::sqrt(each([&](size_t b, size_t e) {
            double s2 = 0;
            for (size_t i = b; i < e; ++i) { w[i] *= L.diagInv[i]; s2 += w[i] * w[i]; }
            return s2;
        }));
        lam = nv;
        v.swap(w);
    }
    // Power iteration approaches lambdaMax from below. Removing a few elements barely
    // changes it, so keep the larger of this and the last estimate for the level.
    if (lambdaPrev_.size() <= li) lambdaPrev_.resize(li + 1, 0.0);
    L.lambdaMax = std::max(lam > 0 ? lam : 1.0, lambdaPrev_[li]);
    lambdaPrev_[li] = L.lambdaMax;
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
    smooth(L, true, true, pool);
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
    smooth(L, false, false, pool);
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
    if (gpuActive_) {
        relRes_ = gpu_->restart();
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
    if (gpuActive_) {
        if (relRes_ < tol) {
            converged_ = true;
            return 0;
        }
        const int it = gpu_->iterate(maxIters, tol, relRes_, converged_);
        uOnGpu_ = true;
        return it;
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
    sync_u();
    out.resize(elemVoxel_.size());
    double dmat[kMaxMaterials][6][6];
    for (int m = 1; m < material_count(); ++m) elasticity(material(uint8_t(m)).poisson, dmat[m]);
    (void)w;
    const Level& L = levels_[0];
    pool.parallel_for(elemVoxel_.size(), [&](size_t b, size_t e, unsigned) {
        for (size_t el = b; el < e; ++el) {
            const auto& en = L.elemNodes[el];
            double ue[24];
            for (int l = 0; l < 8; ++l)
                for (int d = 0; d < 3; ++d)
                    ue[3 * l + d] = u_[size_t(en[l]) * 3 + d] + (uBase_.empty() ? 0.0 : uBase_[size_t(en[l]) * 3 + d]);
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
    sync_u();
    const Level& L = levels_[0];
    if (gx < 0 || gy < 0 || gz < 0 || gx >= L.gnx || gy >= L.gny || gz >= L.gnz) return {0, 0, 0};
    const int32_t n = L.nodeOfGrid[L.grid_node(gx, gy, gz)];
    if (n < 0) return {0, 0, 0};
    std::array<double, 3> r = {u_[size_t(n) * 3], u_[size_t(n) * 3 + 1], u_[size_t(n) * 3 + 2]};
    if (!uBase_.empty())
        for (int d = 0; d < 3; ++d) r[size_t(d)] += uBase_[size_t(n) * 3 + size_t(d)];
    return r;
}

double FemSolver::ground_reaction_y() const {
    sync_u();
    const Level& L = levels_[0];
    std::vector<double> ku(u_.size());
    matvec(L, u_, ku, true, nullptr, nullptr);
    double s = 0;
    for (size_t n = 0; n < L.nodeGrid.size(); ++n)
        if (L.fixed[n]) s += ku[n * 3 + 1] - f_[n * 3 + 1];
    return s;
}
