#pragma once
#include <memory>
#include <string>
#include <vector>

class FemSolver;

// The load-path solve on the GPU (docs/design.md §13.5): FemSolver's conjugate-gradient
// iterations and multigrid V-cycle run as Vulkan compute kernels (shaders/fem.comp) in
// 32-bit floats, on a compute queue of the sim's own Vulkan device. The mesh, multigrid
// levels and smoother settings are still built on the CPU by FemSolver and uploaded after
// each change. Used only from the sim thread.
class GpuFem {
public:
    // Opens a GPU for compute. Returns null (and why) when none is usable; the CPU solver
    // is then used instead.
    static std::unique_ptr<GpuFem> create(std::string* why = nullptr);
    ~GpuFem();
    GpuFem(const GpuFem&) = delete;
    GpuFem& operator=(const GpuFem&) = delete;

    const std::string& device_name() const { return name_; }

    // Copies the solver's current mesh, levels and displacements to the GPU. Returns false
    // if this mesh does not fit the GPU kernels' limits (the CPU solver is used for it).
    bool upload(const FemSolver& s);
    // Same as FemSolver::restart / iterate on the uploaded mesh.
    double restart();                                       // returns the relative residual
    int iterate(int maxIters, double tol, double& relRes, bool& converged);
    // Copies the GPU displacements into u (3 per node, FemSolver order).
    void download_u(std::vector<double>& u);

    double last_upload_ms() const { return uploadMs_; }

private:
    GpuFem() = default;
    struct Impl;
    std::unique_ptr<Impl> d_;
    std::string name_;
    double uploadMs_ = 0;
};
