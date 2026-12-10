#pragma once
#include <array>
#include <cstdint>
#include <utility>
#include <vector>

#include "sim/world.h"

class ThreadPool;
class GpuFem;

// Linear-elastic finite elements on the voxel grid: every solid, grounded voxel is an
// 8-node hexahedron; neighbouring voxels share corner nodes, so the structure is one
// continuous body. Nodes on the ground plane (y = 0) are fixed. Self-weight is the load.
// Solved matrix-free with conjugate gradients preconditioned by a geometric multigrid
// V-cycle (Chebyshev smoothing, Galerkin coarse levels), warm-started from the last solution so a local change only
// needs a short re-solve.
//
// This is the load-path system of docs/design.md §5.2: load reaches the ground through the
// stiffness of the structure, so beams, cantilevers and arches carry load sideways,
// and a voxel fails when its stress exceeds its material's strength.
class FemSolver {
public:
    struct ElementStress {
        float s1, s3;         // largest and smallest principal stress, Pa (tension +)
        float vonMises;       // Pa
        float utilization;    // effective stress / strength; >= 1 means failing
    };

    FemSolver();

    // Runs restart/iterate on this GPU when the mesh fits it (null: CPU only). The GPU keeps
    // the displacements; they are copied back when the CPU needs them.
    void set_gpu(GpuFem* gpu) { gpu_ = gpu; gpuActive_ = false; }
    bool on_gpu() const { return gpuActive_; }

    // Rebuilds the mesh from the voxels flagged in `active` (per voxel, nonzero = in).
    // Keeps the previous displacements as the starting guess.
    //
    // With `window` (per voxel, nonzero = in the window), only active voxels inside the window
    // become elements (STATUS #10, local re-solve). The rest of the structure keeps the
    // displacements of the last solve: window nodes shared with it are held fixed there, and
    // the solver finds the change in displacement (an increment from the old solution), so a
    // local failure costs a local solve. Needs displacements from an earlier solve to be
    // meaningful; the caller decides when the window is a good enough approximation.
    void build(const World& w, const std::vector<uint8_t>& active, ThreadPool* pool = nullptr,
               const std::vector<uint8_t>* window = nullptr);
    // Grid nodes held fixed in later builds besides the ground plane: per node of the
    // (nx+1) x (ny+1) x (nz+1) corner lattice, nonzero = fixed. Empty = ground only. Used to
    // solve a cut-off piece hanging from where it was attached (STATUS #27b).
    void set_extra_fixed(std::vector<uint8_t> gridNodes) { extraFixed_ = std::move(gridNodes); }
    // True when the current mesh is a window (the stress of other voxels is not in it).
    bool windowed() const { return windowed_; }
    // Re-reads per-voxel damage (stiffness scale) without changing the mesh.
    void update_stiffness(const World& w, ThreadPool* pool = nullptr);
    // Restarts conjugate gradients from the current displacements.
    void restart(ThreadPool& pool);
    // Runs up to maxIters iterations; stops early once the relative residual is below tol.
    int iterate(int maxIters, double tol, ThreadPool& pool);

    // Where mesh rebuilds spend their time, summed over all builds (ms), for tuning.
    struct BuildProfile {
        double mesh = 0, coarse = 0, galerkin = 0, diag = 0, lambda = 0, upload = 0;
        int builds = 0;
    };
    const BuildProfile& build_profile() const { return prof_; }

    bool converged() const { return converged_; }
    double relative_residual() const { return relRes_; }
    size_t element_count() const { return elemVoxel_.size(); }
    size_t node_count() const { return levels_.empty() ? 0 : levels_[0].nodeGrid.size(); }
    size_t level_count() const { return levels_.size(); }
    size_t level_nodes(size_t l) const { return levels_[l].nodeGrid.size(); }
    bool empty() const { return elemVoxel_.empty(); }

    // Stress at each element centre, in element order; voxel index via element_voxel().
    void compute_stress(const World& w, std::vector<ElementStress>& out, ThreadPool& pool) const;
    int32_t element_voxel(size_t e) const { return elemVoxel_[e]; }

    // Displacement (m) of the grid node at corner (gx, gy, gz); zero if not in the mesh.
    std::array<double, 3> displacement(int gx, int gy, int gz) const;
    // Sum of the vertical ground reactions (N); equals the total weight when converged.
    double ground_reaction_y() const;
    double total_weight() const { return totalWeight_; }

private:
    friend class GpuFem;
    // One level of the multigrid hierarchy. Level 0 is the voxel mesh; each coarser level
    // merges 2x2x2 cells into one element whose stiffness is the Galerkin product
    // P^T K P of its children, so thin walls and slabs keep their true stiffness.
    struct Level {
        int gnx = 0, gny = 0, gnz = 0;                  // grid node dimensions
        std::vector<int32_t> nodeOfGrid;                // grid node -> compact node, -1 if none
        std::vector<int32_t> nodeGrid;                  // compact node -> grid node
        std::vector<std::array<int32_t, 8>> nodeSlots;  // element touching node as local corner l
        std::vector<uint8_t> fixed;
        std::vector<std::array<int32_t, 3>> elemCell;
        std::vector<std::array<int32_t, 8>> elemNodes;
        std::vector<uint8_t> elemKe;                    // index into ke_ (when not dense)
        std::vector<double> elemScale;                  // E * h_level * (1 - damage) (when not dense)
        std::vector<int32_t> elemDense;                 // -1: Ke * scale; else block in elemK
        std::vector<float> elemK;                       // coarse levels: dense 24x24 blocks
        std::vector<int32_t> elemParent;                // element on the next coarser level
        std::vector<uint8_t> elemOctant;                // which of the parent's 8 cells this one is
        std::vector<int32_t> childStart, childList;     // coarse levels: children on the finer level
        mutable std::vector<double> elemOut;            // matvec scratch, 24 per element
        std::vector<double> diagInv;
        // Prolongation from the next coarser level: per node, up to 8 (coarse node, weight).
        std::vector<std::array<int32_t, 8>> pNode;
        std::vector<std::array<float, 8>> pW;
        // Restriction (transpose of the coarser level's prolongation), gathered per node.
        std::vector<int32_t> rStart, rFine;
        std::vector<float> rW;
        std::vector<double> x, b, r, d, t;
        double lambdaMax = 1;                           // largest eigenvalue of D^-1 A (smoother)
        size_t grid_node(int gx, int gy, int gz) const { return size_t(gx) + size_t(gnx) * (size_t(gy) + size_t(gny) * gz); }
    };

    void add_element(Level& L, int x, int y, int z, uint8_t ke);
    void finish_level(Level& L, bool level0 = false);
    // Windowed meshes: u_ holds the change from uBase_; refolds them and rebuilds f_ = fW_ - K uBase_.
    void apply_increment();
    void build_coarse(size_t fine);
    void update_diag(Level& L);
    void matvec(const Level& L, const std::vector<double>& in, std::vector<double>& out, bool fixedRows,
                ThreadPool* pool, double* dotWithIn) const;
    void residual(Level& L, ThreadPool& pool);           // L.r = L.b - A L.x
    void smooth(Level& L, bool zeroStart, bool keepResidual, ThreadPool& pool);  // Chebyshev
    void estimate_lambda(size_t level, ThreadPool* pool);
    void vcycle(size_t l, ThreadPool& pool);             // L.x ~= A^-1 L.b
    void coarse_solve(Level& L, ThreadPool& pool);
    void precondition(ThreadPool& pool);                 // z_ = M^-1 r_

    void galerkin(size_t coarse, ThreadPool* pool);     // elemK of a coarse level from its children
    // Chebyshev smoother coefficients of a level: 1/theta, and c1, c2 of the second update.
    void cheb_coeffs(const Level& L, double& invTheta, double& c1, double& c2) const;
    void sync_u() const;                                 // copy displacements back from the GPU

    // Unit element stiffness (E = 1, h = 1) per material, and the centre strain matrix.
    std::vector<std::array<double, 24 * 24>> ke_;
    // Trilinear interpolation from a parent cell's 8 corners to the 8 corners of its child
    // in octant o: q_[o][child corner][parent corner].
    double q_[8][8][8];
    std::array<double, 6 * 24> bc_{};

    std::vector<Level> levels_;
    std::vector<float> uGrid_;                  // warm-start store, 3 per level-0 grid node
    std::vector<uint8_t> uValid_;               // uGrid_ holds a usable value for this grid node
    std::vector<uint8_t> frozenGrid_;           // windowed builds: grid node shared with the frozen structure
    std::vector<uint8_t> extraFixed_;           // set_extra_fixed(): grid nodes held fixed
    std::vector<double> fGrid_;                 // scratch for the global load norm (kept all zero)
    std::vector<double> uBase_, fW_;            // windowed meshes: base displacement and weight load
    bool windowed_ = false;
    std::vector<double> lambdaPrev_;            // last smoother eigenvalue estimate per level

    std::vector<int32_t> elemVoxel_;
    std::vector<uint8_t> elemMat_;

    std::vector<double> f_, r_, z_, p_, ap_;
    mutable std::vector<double> u_;
    GpuFem* gpu_ = nullptr;
    bool gpuActive_ = false;                    // this mesh is on the GPU
    mutable bool uOnGpu_ = false;               // the GPU has newer displacements than u_
    double rz_ = 0, fNorm_ = 0, relRes_ = 1, totalWeight_ = 0;
    bool converged_ = false;
    BuildProfile prof_;
};
