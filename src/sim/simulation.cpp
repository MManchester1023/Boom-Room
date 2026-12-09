#include "sim/simulation.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <deque>

#include "sim/material.h"

namespace {
using Clock = std::chrono::steady_clock;
double ms_since(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}
}  // namespace

Simulation::Simulation(int nx, int ny, int nz) {
    world_.resize(nx, ny, nz);
    gpu_ = GpuFem::create(&gpuNote_);
    if (gpu_) fem_.set_gpu(gpu_.get());
    else gpuNote_ = "CPU (" + gpuNote_ + ")";
    s1_.assign(world_.count(), 0);
    s3_.assign(world_.count(), 0);
    util_.assign(world_.count(), 0);
}

Simulation::~Simulation() { stop(); }

void Simulation::start() {
    if (running_) return;
    running_ = true;
    thread_ = std::thread([this] { thread_main(); });
}

void Simulation::stop() {
    if (!running_) return;
    running_ = false;
    thread_.join();
}

void Simulation::damage_sphere(float cx, float cy, float cz, float radius, float amount) {
    std::lock_guard lk(editMu_);
    edits_.push_back({Edit::Damage, cx, cy, cz, radius, amount});
}

void Simulation::reset_room() {
    std::lock_guard lk(editMu_);
    edits_.push_back({Edit::Reset, 0, 0, 0, 0, 0});
}

bool Simulation::fetch(Snapshot& out) {
    std::lock_guard lk(pubMu_);
    if (pub_.version == out.version) return false;
    out.version = pub_.version;
    out.stats = pub_.stats;
    out.nx = pub_.nx;
    out.ny = pub_.ny;
    out.nz = pub_.nz;
    if (out.voxelVersion != pub_.voxelVersion) {
        out.voxels = pub_.voxels;
        out.voxelVersion = pub_.voxelVersion;
    }
    if (out.stressVersion != pub_.stressVersion) {
        out.s1 = pub_.s1;
        out.s3 = pub_.s3;
        out.util = pub_.util;
        out.stressVersion = pub_.stressVersion;
    }
    return true;
}

void Simulation::thread_main() {
    auto last = Clock::now();
    while (running_) {
        const auto now = Clock::now();
        double dt = std::chrono::duration<double>(now - last).count();
        last = now;
        step(std::min(dt, 0.1));
        // Idle when nothing is moving: no edits, no chunks, solve converged and checked.
        bool idle;
        {
            std::lock_guard lk(editMu_);
            idle = edits_.empty() && chunks_.empty() && !topologyDirty_ && !stiffnessDirty_ && stressChecked_ &&
                   pendingLanded_ == 0;
        }
        if (idle) std::this_thread::sleep_for(std::chrono::milliseconds(4));
        else if (stats_.tickMs < 2) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void Simulation::step(double dt) {
    const auto t0 = Clock::now();
    apply_edits();
    update_chunks(dt);
    // Small landed pieces wait for a batch, a forced rebuild, or the end of the collapse.
    if (pendingLanded_ > 0 && (chunks_.empty() || pendingLanded_ >= tuning_.debrisBatchVoxels)) topologyDirty_ = true;
    if (topologyDirty_) rebuild_topology();
    else if (stiffnessDirty_) {
        const auto tb = Clock::now();
        fem_.update_stiffness(world_, &pool_);
        fem_.restart(pool_);
        stiffnessDirty_ = false;
        begin_solve();
        stats_.buildMsTotal += ms_since(tb);
    }

    const auto ts = Clock::now();
    if (!solve_done()) {
        // Until converged or the tick budget is spent: one iteration at a time on the CPU
        // (~5 ms on the M1 room), up to 8 per submit on the GPU, so a tick overruns its
        // budget by at most one call.
        while (!solve_done() && ms_since(ts) < tuning_.tickBudgetMs)
        {
            // The GPU runs a few iterations per submit; never past the next checkpoint.
            const int room = std::min(nextCheckpoint_ - stats_.iterationsThisSolve,
                                      tuning_.maxSolveIterations - stats_.iterationsThisSolve);
            const int batch = fem_.on_gpu() ? std::clamp(room, 1, 8) : 1;
            const auto ti = Clock::now();
            const int n = fem_.iterate(batch, tuning_.solveTolerance, pool_);
            stats_.iterateMsTotal += ms_since(ti);
            stats_.iterationsThisSolve += n;
            stats_.totalIterations += n;
            if (n == 0) {
                // No progress possible (breakdown): treat like reaching the iteration cap.
                if (!fem_.converged()) stats_.iterationsThisSolve = tuning_.maxSolveIterations;
                break;
            }
            if (!fem_.converged() && stats_.iterationsThisSolve >= nextCheckpoint_) checkpoint();
        }
    }
    stats_.solveMs = ms_since(ts);
    if (solving_) solveWallMs_ += ms_since(t0);
    if (solve_done() && !stressChecked_) {
        if (solving_) {
            stats_.lastSolveIterations = stats_.iterationsThisSolve;
            stats_.lastFullSolveMs = solveWallMs_;
            solving_ = false;
        }
        check_stress();
    }
    stats_.relativeResidual = fem_.relative_residual();
    stats_.converged = fem_.converged();
    stats_.elements = fem_.element_count();
    stats_.gpuSolve = fem_.on_gpu();
    stats_.nodes = fem_.node_count();
    stats_.fallingChunks = int(chunks_.size());
    stats_.tickMs = ms_since(t0);
    publish();
}

int Simulation::solve(int maxIters) {
    if (topologyDirty_) rebuild_topology();
    if (stiffnessDirty_) {
        fem_.update_stiffness(world_, &pool_);
        fem_.restart(pool_);
        stiffnessDirty_ = false;
    }
    int it = fem_.iterate(maxIters, tuning_.solveTolerance, pool_);
    fem_.compute_stress(world_, elemStress_, pool_);
    std::fill(util_.begin(), util_.end(), 0.f);
    std::fill(s1_.begin(), s1_.end(), 0.f);
    std::fill(s3_.begin(), s3_.end(), 0.f);
    for (size_t e = 0; e < elemStress_.size(); ++e) {
        const size_t v = size_t(fem_.element_voxel(e));
        util_[v] = elemStress_[e].utilization;
        s1_[v] = elemStress_[e].s1;
        s3_[v] = elemStress_[e].s3;
    }
    stressChecked_ = true;
    return it;
}

FemSolver::ElementStress Simulation::stress_at(int x, int y, int z) const {
    if (!world_.inside(x, y, z)) return {0, 0, 0, 0};
    for (size_t e = 0; e < elemStress_.size(); ++e)
        if (size_t(fem_.element_voxel(e)) == world_.index(x, y, z)) return elemStress_[e];
    return {0, 0, 0, 0};
}

void Simulation::fail_voxel(size_t v) {
    world_.mat[v] = MAT_AIR;
    world_.damage[v] = 0;
    world_.chunk[v] = -1;
    ++stats_.failedVoxels;
    shockPending_ = true;
    topologyDirty_ = true;
    voxelsChanged_ = true;
}

void Simulation::apply_edits() {
    std::vector<Edit> edits;
    {
        std::lock_guard lk(editMu_);
        edits.swap(edits_);
    }
    for (const Edit& e : edits) {
        if (e.kind == Edit::Reset) {
            build_m1_room(world_);
            chunks_.clear();
            pendingLanded_ = 0;
            stats_ = Stats{};
            shockPending_ = false;
            topologyDirty_ = true;
            voxelsChanged_ = true;
            continue;
        }
        const float h = kVoxelSize;
        const int x0 = int(std::floor((e.x - e.r) / h)), x1 = int(std::floor((e.x + e.r) / h));
        const int y0 = int(std::floor((e.y - e.r) / h)), y1 = int(std::floor((e.y + e.r) / h));
        const int z0 = int(std::floor((e.z - e.r) / h)), z1 = int(std::floor((e.z + e.r) / h));
        for (int z = z0; z <= z1; ++z)
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x) {
                    if (!world_.solid(x, y, z)) continue;
                    if (world_.chunk[world_.index(x, y, z)] >= 0) continue;  // falling: left alone in M1
                    const float dx = (x + 0.5f) * h - e.x, dy = (y + 0.5f) * h - e.y, dz = (z + 0.5f) * h - e.z;
                    const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (d > e.r) continue;
                    const size_t v = world_.index(x, y, z);
                    world_.damage[v] = std::min(1.f, world_.damage[v] + e.amount * (1 - d / e.r));
                    voxelsChanged_ = true;
                    if (world_.damage[v] >= 0.999f) fail_voxel(v);
                    else if (world_.chunk[v] < 0) stiffnessDirty_ = true;
                }
    }
}

// Landing damage (STATUS #11): tuning_.impactAbsorbed of the piece's kinetic energy is shared
// evenly over its contact faces; half of each share damages the piece's voxel, half the voxel
// it lands on (the ground takes its half without damage). Damage = energy / material impactEnergy.
void Simulation::apply_impact(const Chunk& c) {
    if (tuning_.impactAbsorbed <= 0.f || c.vy >= 0.f) return;
    double mass = 0;
    for (size_t v : c.voxels) mass += material(world_.mat[v]).density * double(kVoxelSize) * kVoxelSize * kVoxelSize;
    const double absorbed = tuning_.impactAbsorbed * 0.5 * mass * double(c.vy) * c.vy;
    std::vector<std::pair<size_t, size_t>> contacts;  // {piece voxel, voxel below or SIZE_MAX for ground}
    for (size_t v : c.voxels) {
        int x, y, z;
        world_.coords(v, x, y, z);
        if (y == 0) { contacts.emplace_back(v, SIZE_MAX); continue; }
        const size_t b = world_.index(x, y - 1, z);
        if (world_.mat[b] != MAT_AIR && world_.chunk[b] < 0) contacts.emplace_back(v, b);
    }
    if (contacts.empty()) return;
    const double share = absorbed * 0.5 / double(contacts.size());
    auto hit = [&](size_t v) {
        if (!world_.mat[v]) return;
        const float add = float(share / material(world_.mat[v]).impactEnergy);
        world_.damage[v] = std::min(1.f, world_.damage[v] + add);
        voxelsChanged_ = true;
        if (world_.damage[v] >= 0.999f) fail_voxel(v);
        else stiffnessDirty_ = true;
    };
    for (auto& [p, b] : contacts) {
        hit(p);
        if (b != SIZE_MAX) hit(b);
    }
}

void Simulation::update_chunks(double dt) {
    const float h = kVoxelSize;
    for (size_t ci = 0; ci < chunks_.size();) {
        Chunk& c = chunks_[ci];
        c.vy -= float(kGravity * dt);
        c.fall += -c.vy * float(dt);
        bool landed = false;
        while (c.fall >= h && !landed) {
            bool blocked = false;
            for (size_t v : c.voxels) {
                int x, y, z;
                world_.coords(v, x, y, z);
                if (y == 0) { landed = true; break; }
                const size_t b = world_.index(x, y - 1, z);
                if (world_.mat[b] != MAT_AIR && world_.chunk[b] != c.id) {
                    if (world_.chunk[b] < 0) landed = true;
                    else blocked = true;  // resting on another falling chunk: wait
                }
            }
            if (landed || blocked) {
                if (blocked) { c.fall = 0; c.vy = 0; }
                break;
            }
            // Move the whole chunk down one voxel (bottom-up so cells are not overwritten).
            std::sort(c.voxels.begin(), c.voxels.end());
            for (size_t& v : c.voxels) {
                const size_t b = v - size_t(world_.nx);
                world_.mat[b] = world_.mat[v];
                world_.damage[b] = world_.damage[v];
                world_.chunk[b] = c.id;
                world_.mat[v] = MAT_AIR;
                world_.damage[v] = 0;
                world_.chunk[v] = -1;
                v = b;
            }
            c.fall -= h;
            voxelsChanged_ = true;
        }
        if (landed) {
            // Comes to rest and joins the static structure, after the impact has done its damage.
            apply_impact(c);
            for (size_t v : c.voxels) if (world_.mat[v]) world_.chunk[v] = -1;
            if (int(c.voxels.size()) < tuning_.smallDebrisVoxels) pendingLanded_ += int(c.voxels.size());
            else topologyDirty_ = true;
            voxelsChanged_ = true;
            chunks_.erase(chunks_.begin() + long(ci));
        } else {
            ++ci;
        }
    }
}

void Simulation::rebuild_topology() {
    const auto tb = Clock::now();
    topologyDirty_ = false;
    stiffnessDirty_ = false;
    pendingLanded_ = 0;
    const size_t n = world_.count();
    // Grounded = face-connected through static solid voxels to the bottom layer.
    std::vector<uint8_t> grounded(n, 0);
    std::deque<size_t> q;
    for (int z = 0; z < world_.nz; ++z)
        for (int x = 0; x < world_.nx; ++x) {
            const size_t v = world_.index(x, 0, z);
            if (world_.mat[v] && world_.chunk[v] < 0) {
                grounded[v] = 1;
                q.push_back(v);
            }
        }
    const long sx = 1, sy = world_.nx, sz = long(world_.nx) * world_.ny;
    auto visit = [&](std::vector<uint8_t>& mark, size_t v, auto&& push) {
        int x, y, z;
        world_.coords(v, x, y, z);
        const int nb[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
        for (auto& d : nb) {
            const int a = x + d[0], b = y + d[1], c = z + d[2];
            if (!world_.inside(a, b, c)) continue;
            const size_t u = world_.index(a, b, c);
            if (mark[u] || !world_.mat[u] || world_.chunk[u] >= 0) continue;
            mark[u] = 1;
            push(u);
        }
    };
    (void)sx; (void)sy; (void)sz;
    while (!q.empty()) {
        const size_t v = q.front();
        q.pop_front();
        visit(grounded, v, [&](size_t u) { q.push_back(u); });
    }
    // Every other static solid piece starts falling as one block.
    std::vector<uint8_t> seen = grounded;
    size_t solid = 0;
    for (size_t v = 0; v < n; ++v) {
        if (world_.mat[v]) ++solid;
        if (seen[v] || !world_.mat[v] || world_.chunk[v] >= 0) continue;
        Chunk c;
        c.id = nextChunkId_++;
        seen[v] = 1;
        std::vector<size_t> stack{v};
        while (!stack.empty()) {
            const size_t u = stack.back();
            stack.pop_back();
            c.voxels.push_back(u);
            visit(seen, u, [&](size_t w) { stack.push_back(w); });
        }
        for (size_t u : c.voxels) world_.chunk[u] = c.id;
        chunks_.push_back(std::move(c));
        voxelsChanged_ = true;
    }
    stats_.solidVoxels = solid;
    fem_.build(world_, grounded, &pool_);
    fem_.restart(pool_);
    begin_solve();
    stats_.buildMsTotal += ms_since(tb);
    ++stats_.rebuilds;
}

void Simulation::begin_solve() {
    stats_.startResidual = fem_.relative_residual();
    stressChecked_ = false;
    solving_ = true;
    solveWallMs_ = 0;
    stats_.iterationsThisSolve = 0;
    setStable_ = false;
    haveSet_ = false;
    nextCheckpoint_ = tuning_.firstSetCheck;
}

void Simulation::overloaded_voxels(std::vector<int32_t>& out) {
    // The voxels check_stress would fail right now (same shock rule), sorted.
    fem_.compute_stress(world_, probeStress_, pool_);
    const float extra = shockPending_ ? tuning_.shockFactor - 1.f : 0.f;
    const bool havePrev = util_.size() == world_.count();
    out.clear();
    for (size_t e = 0; e < probeStress_.size(); ++e) {
        const int32_t v = fem_.element_voxel(e);
        const float u = probeStress_[e].utilization;
        const float prev = havePrev ? util_[size_t(v)] : 0.f;
        if (u + extra * std::max(0.f, u - prev) >= 1.f) out.push_back(v);
    }
}

// Share of voxels in one sorted list but not the other, relative to the larger list.
float Simulation::set_changed(const std::vector<int32_t>& a, const std::vector<int32_t>& b) {
    size_t i = 0, j = 0, diff = 0;
    while (i < a.size() && j < b.size()) {
        if (a[i] == b[j]) { ++i; ++j; }
        else if (a[i] < b[j]) { ++diff; ++i; }
        else { ++diff; ++j; }
    }
    diff += (a.size() - i) + (b.size() - j);
    const size_t n = std::max(a.size(), b.size());
    return n ? float(double(diff) / double(n)) : 0.f;
}

void Simulation::checkpoint() {
    // Most re-solves settle which voxels fail long before the residual reaches the
    // tolerance, and near-broken structures may not reach it at all. So list the
    // overloaded voxels at checkpoints; two equal, non-empty lists in a row end the solve.
    // (An empty list never ends it early: the load view then still converges.)
    const auto ts = Clock::now();
    overloaded_voxels(set_);
    stats_.stressMsTotal += ms_since(ts);
    if (haveSet_ && !set_.empty() && set_changed(set_, lastSet_) <= tuning_.setChangeTolerance) {
        setStable_ = true;
        ++stats_.earlyChecks;
    }
    lastSet_.swap(set_);
    haveSet_ = true;
    nextCheckpoint_ = std::max(nextCheckpoint_ + 1, int(std::ceil(nextCheckpoint_ * tuning_.setCheckGrowth)));
}

void Simulation::check_stress() {
    // A voxel fails when the load it carries exceeds its strength (design.md §5.2). All
    // overloaded voxels fail together, then the structure is solved
    // again so their load moves to the neighbours, which may fail in the next wave.
    const auto tsc = Clock::now();
    ++stats_.stressChecks;
    stressChecked_ = true;
    fem_.compute_stress(world_, elemStress_, pool_);
    prevUtil_.swap(util_);
    util_.assign(world_.count(), 0.f);
    if (prevUtil_.size() != util_.size()) prevUtil_.assign(util_.size(), 0.f);
    std::fill(s1_.begin(), s1_.end(), 0.f);
    std::fill(s3_.begin(), s3_.end(), 0.f);
    int over = 0;
    float maxU = 0;
    for (size_t e = 0; e < elemStress_.size(); ++e) {
        const auto& s = elemStress_[e];
        const size_t v = size_t(fem_.element_voxel(e));
        util_[v] = s.utilization;
        s1_[v] = s.s1;
        s3_[v] = s.s3;
        maxU = std::max(maxU, s.utilization);
        if (s.utilization >= 1.f) ++over;
    }
    stats_.overstressed = over;
    stats_.maxUtilization = maxU;
    stressChanged_ = true;
    // Shock: right after voxels fail, the load they shed arrives suddenly, and a suddenly
    // applied load strains a structure up to twice as much as the same load applied slowly.
    // So on the first check after a failure, each voxel's increase in load since the last
    // check counts shockFactor times over. The views still show the static load.
    const float extra = shockPending_ ? tuning_.shockFactor - 1.f : 0.f;
    shockPending_ = false;
    for (size_t e = 0; e < elemStress_.size(); ++e) {
        const size_t v = size_t(fem_.element_voxel(e));
        const float u = elemStress_[e].utilization;
        const float ue = u + extra * std::max(0.f, u - prevUtil_[v]);
        if (ue >= 1.f) fail_voxel(v);
    }
    stats_.stressMsTotal += ms_since(tsc);
}

void Simulation::publish() {
    std::lock_guard lk(pubMu_);
    pub_.stats = stats_;
    if (!voxelsChanged_ && !stressChanged_) {
        ++pub_.version;
        return;
    }
    pub_.nx = world_.nx;
    pub_.ny = world_.ny;
    pub_.nz = world_.nz;
    const size_t n = world_.count();
    pub_.voxels.resize(n);
    for (size_t v = 0; v < n; ++v) {
        const uint32_t m = world_.mat[v];
        const uint32_t d = uint32_t(std::clamp(world_.damage[v], 0.f, 1.f) * 255.f + 0.5f);
        const uint32_t u = m ? uint32_t(std::clamp(util_[v], 0.f, 2.f) * 127.5f + 0.5f) : 0;
        const uint32_t f = world_.chunk[v] >= 0 ? kFlagFalling : 0;
        pub_.voxels[v] = m | (d << 8) | (u << 16) | (f << 24);
    }
    if (stressChanged_) {
        pub_.s1 = s1_;
        pub_.s3 = s3_;
        pub_.util = util_;
        ++pub_.stressVersion;
    }
    ++pub_.voxelVersion;
    voxelsChanged_ = stressChanged_ = false;
    ++pub_.version;
}
