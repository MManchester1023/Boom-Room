#include "sim/simulation.h"
#include "sim/loadpath.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <deque>

#include "sim/material.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <timeapi.h>
#endif

namespace {
using Clock = std::chrono::steady_clock;
double ms_since(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

// #27a: a voxel of a piece that cracks, at its centre p (m) in whatever frame the crack is given in.
struct CrackCell {
    V3 p;
    uint8_t mat;
    float dmg;
    bool failed = false;
};

double hash01(uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
    return x / 4294967296.0;
}

// Up to `planes` cracks near `point`, each along a plane that contains the impact normal n. A crack
// fails every voxel its plane passes through, right across the piece, and costs (1 - damage) *
// impactEnergy of each of those voxels' material. Cracks run along the weakest line: each one takes
// the cheapest of 12 directions around n (from a random start angle) and 5 offsets (0, +-2, +-4
// voxels from the point), at least 30 degrees off the cracks before it, that leaves voxels on both
// sides. Cracks are paid in turn from `budget` (J); once the cheapest costs more than is left, the
// cracking stops. Returns the voxels failed.
// balanced (STATUS #31): rank planes by cost per voxel on the smaller side instead. *spent (if
// given) gets what the cracks cost.
int crack_cells(std::vector<CrackCell>& cells, V3 point, V3 n, double budget, int planes, uint32_t seed, bool balanced,
                double* spent) {
    if (spent) *spent = 0;
    constexpr double kPi = 3.14159265358979323846;
    constexpr int kAngles = 12;
    constexpr int kOffsets[5] = {0, 2, -2, 4, -4};
    const double h = kVoxelSize;
    const double nl = length(n);
    if (nl <= 0 || planes <= 0 || budget <= 0) return 0;
    n = n * (1.0 / nl);
    V3 t1 = cross(n, std::fabs(n.x) < 0.9 ? V3{1, 0, 0} : V3{0, 1, 0});
    t1 = t1 * (1.0 / length(t1));
    const V3 t2 = cross(n, t1);
    const double th0 = hash01(seed) * kPi;
    int failed = 0;
    double left = budget;
    std::vector<int> used;  // direction indices of the cracks so far
    for (int k = 0; k < planes; ++k) {
        double bestCost = 1e300, bestScore = 1e300;
        int bestJ = -1;
        V3 bestM, bestO;
        double bestHalf = 0;
        for (int j = 0; j < kAngles; ++j) {
            bool tooClose = false;
            for (int u : used) tooClose = tooClose || std::min((j - u + kAngles) % kAngles, (u - j + kAngles) % kAngles) < kAngles / 6;
            if (tooClose) continue;
            const double th = th0 + j * kPi / kAngles;
            const V3 m = t1 * std::cos(th) + t2 * std::sin(th);  // plane normal
            // The thinnest band of voxels that still leaves no face-connected path across: centres
            // within [-w/2, w/2) of the plane, w = the largest component of m times the voxel size
            // (one face step changes the distance by at most w, so it cannot jump the band).
            const double half = 0.5 * std::max({std::fabs(m.x), std::fabs(m.y), std::fabs(m.z)}) * h;
            for (int s : kOffsets) {
                const V3 o = point + m * ((s + 0.01) * h);  // 0.01: off exact voxel boundaries
                double cost = 0;
                bool below = false, above = false, any = false;
                size_t nBelow = 0, nAbove = 0;
                for (const CrackCell& cl : cells) {
                    if (cl.failed) continue;
                    const double d = dot(cl.p - o, m);
                    if (d < -half) { below = true; ++nBelow; }
                    else if (d >= half) { above = true; ++nAbove; }
                    else {
                        any = true;
                        cost += (1.0 - std::min(1.f, cl.dmg)) * material(cl.mat).impactEnergy;
                    }
                }
                const double score = balanced ? cost / double(std::max<size_t>(1, std::min(nBelow, nAbove))) : cost;
                if (any && below && above && score < bestScore) {
                    bestScore = score;
                    bestCost = cost;
                    bestJ = j;
                    bestM = m;
                    bestO = o;
                    bestHalf = half;
                }
            }
        }
        if (bestJ < 0 || bestCost > left) break;
        left -= bestCost;
        if (spent) *spent += bestCost;
        used.push_back(bestJ);
        for (CrackCell& cl : cells) {
            if (cl.failed) continue;
            const double d = dot(cl.p - bestO, bestM);
            if (d >= -bestHalf && d < bestHalf) {
                cl.failed = true;
                ++failed;
            }
        }
    }
    return failed;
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
    if (tuning_.rotatingDebris && tuning_.debrisThread) {
        debrisRunning_ = true;
        debrisThread_ = std::thread([this] { debris_main(); });
    }
    thread_ = std::thread([this] { thread_main(); });
}

void Simulation::stop() {
    if (!running_) return;
    running_ = false;
    thread_.join();
    if (debrisRunning_) {
        debrisRunning_ = false;
        debrisThread_.join();
    }
}

// Debris thread: steps every rigid piece at a fixed 60 Hz and publishes their poses.
void Simulation::debris_main() {
#ifdef _WIN32
    // Windows sleeps in 15.6 ms steps by default, which made the 60 Hz steps uneven (measured
    // gaps up to 47 ms); 1 ms timer resolution while the thread runs.
    timeBeginPeriod(1);
#endif
    constexpr auto kStep = std::chrono::microseconds(16667);
    auto next = Clock::now();
    while (debrisRunning_) {
        next += kStep;
        {
            std::lock_guard lk(worldMu_);
            debris_tick(1.0 / 60.0);
            publish_debris();
        }
        const auto now = Clock::now();
        if (now > next + std::chrono::milliseconds(100)) next = now;  // fell far behind: do not race to catch up
        std::this_thread::sleep_until(next);
    }
#ifdef _WIN32
    timeEndPeriod(1);
#endif
}

void Simulation::debris_tick(double dt) {
    const auto t = Clock::now();
    for (Chunk& c : chunks_)
        if (c.rigid && !c.landed && advance_rigid(c, dt)) c.landed = true;
    for (Chunk& p : crackParts_) chunks_.push_back(std::move(p));  // pieces split off by cracks
    crackParts_.clear();
    debrisMs_ += ms_since(t);
    ++debrisTicks_;
}

// STATUS #27a: a piece cracks on a hard landing (see Tuning::crackOnLanding). A rigid piece (debris
// thread or sim thread, worldMu_ held, never writes world_) clears the failed cells and splits into
// its connected parts, each a rigid piece of its own (new ones go to crackParts_). A big piece that
// fell straight (sim thread) has just joined the grid: its failed voxels go to crackWorldFails_ and
// the next topology rebuild sees the parts. The contact point and normal come from the piece:
// recorded by rigid_substep for a rigid one, the voxels resting on something for a straight one.
void Simulation::crack_on_landing(Chunk& c, double impactEnergy) {
    // impactAbsorbed 0 means landings do no damage at all, cracks included.
    if (!tuning_.crackOnLanding || tuning_.impactAbsorbed <= 0.f || impactEnergy <= 0 || c.crackCooldown > 0) return;
    const double h = kVoxelSize;
    std::vector<CrackCell> cc;
    std::vector<size_t> where;  // local cell (rigid) or world voxel (straight) of each crack cell
    double mass = 0;
    V3 point, normal{0, 1, 0};
    if (c.rigid) {
        mass = c.mass;
        if (impactEnergy < tuning_.crackEnergyPerKg * mass) return;
        for (int z = 0; z < c.dim[2]; ++z)
            for (int y = 0; y < c.dim[1]; ++y)
                for (int x = 0; x < c.dim[0]; ++x) {
                    const size_t l = size_t(x + c.dim[0] * (y + c.dim[1] * z));
                    const uint32_t pk = c.cells[l];
                    if (!(pk & 0xff)) continue;
                    cc.push_back({V3{(x + 0.5) * h, (y + 0.5) * h, (z + 0.5) * h}, uint8_t(pk & 0xff), float((pk >> 8) & 0xff) / 255.f});
                    where.push_back(l);
                }
        point = c.crackPoint;
        normal = transpose(to_matrix(c.q)) * c.crackNormal;  // into the piece's frame
    } else {
        int contacts = 0;
        for (size_t v : c.voxels) {
            if (!world_.mat[v]) continue;
            int x, y, z;
            world_.coords(v, x, y, z);
            mass += material(world_.mat[v]).density * h * h * h;
            const V3 p{(x + 0.5) * h, (y + 0.5) * h, (z + 0.5) * h};
            cc.push_back({p, world_.mat[v], world_.damage[v]});
            where.push_back(v);
            if (y == 0 || (world_.mat[world_.index(x, y - 1, z)] && world_.chunk[world_.index(x, y - 1, z)] < 0)) {
                point = point + p;
                ++contacts;
            }
        }
        if (contacts == 0 || mass <= 0 || impactEnergy < tuning_.crackEnergyPerKg * mass) return;
        point = point * (1.0 / contacts);
    }
    if (int(cc.size()) < tuning_.crackMinVoxels) return;
    c.crackCooldown = tuning_.crackCooldown;
    const int planes = std::clamp(int(impactEnergy / (tuning_.crackEnergyPerKg * mass)), 1, std::max(1, tuning_.crackMaxPlanes));
    const uint32_t seed = uint32_t(c.id) * 2654435761u + uint32_t(c.cracks++) * 40503u;
    const double budget = double(tuning_.crackAbsorbed) * impactEnergy;
    double spent = 0;
    const int failed = crack_cells(cc, point, normal, budget, planes, seed, tuning_.crackBalanced, &spent);
    if (failed == 0) return;
    if (tuning_.crackAccumulate && budget > 0) c.hitPerKg *= std::max(0.0, 1.0 - spent / budget);  // #31: the rest stays
    if (c.rigid) {
        for (size_t i = 0; i < cc.size(); ++i)
            if (cc[i].failed) c.cells[where[i]] = 0;
        c.cellsDirty = true;
        ++debrisCracked_;
        debrisCrackFailed_ += failed;
        debrisFailed_ += failed;
        split_rigid(c);
    } else {
        for (size_t i = 0; i < cc.size(); ++i)
            if (cc[i].failed) crackWorldFails_.push_back(where[i]);
        ++stats_.piecesCracked;
        stats_.crackFailedVoxels += failed;
    }
}

// The cells `list` (local indices of c) as a rigid piece of their own in c's pose, moving with
// c's velocity at their centre of mass.
bool Simulation::build_part(const Chunk& c, const std::vector<int32_t>& list, Chunk& out) {
    const double h = kVoxelSize;
    int lo[3] = {1 << 30, 1 << 30, 1 << 30}, hi[3] = {-1, -1, -1};
    for (int32_t l : list) {
        const int p[3] = {l % c.dim[0], (l / c.dim[0]) % c.dim[1], l / (c.dim[0] * c.dim[1])};
        for (int a = 0; a < 3; ++a) { lo[a] = std::min(lo[a], p[a]); hi[a] = std::max(hi[a], p[a]); }
    }
    const int dim[3] = {hi[0] - lo[0] + 1, hi[1] - lo[1] + 1, hi[2] - lo[2] + 1};
    std::vector<uint32_t> cells(size_t(dim[0]) * dim[1] * dim[2], 0u);
    std::vector<int32_t> order;
    order.reserve(list.size());
    for (int32_t l : list) {
        const int x = l % c.dim[0] - lo[0], y = (l / c.dim[0]) % c.dim[1] - lo[1], z = l / (c.dim[0] * c.dim[1]) - lo[2];
        const int32_t nl = x + dim[0] * (y + dim[1] * z);
        cells[size_t(nl)] = c.cells[size_t(l)];
        order.push_back(nl);
    }
    if (!setup_rigid(out, dim, cells, order)) return false;
    const V3 r = to_matrix(c.q) * (V3{lo[0] * h, lo[1] * h, lo[2] * h} + out.com - c.com);
    out.pos = c.pos + r;
    out.q = c.q;
    out.v = c.v + cross(c.w, r);
    out.w = c.w;
    out.restTime = 0;
    out.age = c.age;
    out.crackCooldown = c.crackCooldown;
    out.hitPerKg = c.hitPerKg;
    out.cracks = c.cracks;
    return true;
}

// After a crack: the piece's face-connected parts become separate rigid pieces (the biggest keeps
// c's id). Parts beyond maxRigidChunks, or with too many contact samples, stay with the biggest.
void Simulation::split_rigid(Chunk& c) {
    const int nx = c.dim[0], ny = c.dim[1], nz = c.dim[2];
    const size_t N = c.cells.size();
    std::vector<uint8_t> seen(N, 0);
    std::vector<std::vector<int32_t>> parts;
    for (size_t s = 0; s < N; ++s) {
        if (seen[s] || !(c.cells[s] & 0xff)) continue;
        parts.emplace_back();
        std::vector<int32_t>& part = parts.back();
        std::vector<int32_t> stack{int32_t(s)};
        seen[s] = 1;
        while (!stack.empty()) {
            const int32_t l = stack.back();
            stack.pop_back();
            part.push_back(l);
            const int x = l % nx, y = (l / nx) % ny, z = l / (nx * ny);
            const int nb[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
            for (auto& d : nb) {
                const int a = x + d[0], b = y + d[1], e = z + d[2];
                if (a < 0 || b < 0 || e < 0 || a >= nx || b >= ny || e >= nz) continue;
                const size_t u = size_t(a + nx * (b + ny * e));
                if (seen[u] || !(c.cells[u] & 0xff)) continue;
                seen[u] = 1;
                stack.push_back(int32_t(u));
            }
        }
    }
    if (parts.empty()) {  // nothing left: an empty piece writes nothing when it lands
        c.landed = true;
        return;
    }
    std::stable_sort(parts.begin(), parts.end(), [](const auto& a, const auto& b) { return a.size() > b.size(); });
    int rigidCount = int(crackParts_.size());
    for (const Chunk& o : chunks_) rigidCount += o.rigid ? 1 : 0;
    int room = tuning_.maxRigidChunks - rigidCount;
    std::vector<int32_t> keep = parts[0];
    std::vector<Chunk> split;
    for (size_t k = 1; k < parts.size(); ++k) {
        Chunk p;
        if (room > 0 && build_part(c, parts[k], p)) {
            split.push_back(std::move(p));
            --room;
        } else {
            keep.insert(keep.end(), parts[k].begin(), parts[k].end());
            ++stats_.crackPartsMerged;
        }
    }
    Chunk body;
    // Too many contact samples for the rest: keep the old body (cleared cells and all), no split.
    if (!build_part(c, keep, body)) return;
    body.id = c.id;
    body.voxels = std::move(c.voxels);
    c = std::move(body);
    for (Chunk& p : split) {
        p.id = nextChunkId_++;
        crackParts_.push_back(std::move(p));
    }
}

// STATUS #27b: stress-check a freshly cut-off piece on its own, before it falls. The piece is
// loaded with its own weight and held at its last attachments: the faces it shares with voxels
// that were in the solved structure and are gone now (failed or removed since the last mesh
// build), as if hanging there at the moment it lets go. It is solved on its own (a separate CPU
// solver on a grid the size of the piece, iteration-capped); every voxel with utilization >= 1
// fails (a few fly off as fragments), and what is left is split into its face-connected parts:
// the first stays in c, the others go to out. Pieces never held by the structure (no attachment
// faces) and pieces outside cutCheckMinVoxels..cutCheckMaxVoxels are left alone.
void Simulation::check_cut_piece(Chunk& c, std::vector<Chunk>& out) {
    const size_t nv = c.voxels.size();
    if (nv < size_t(std::max(1, tuning_.cutCheckMinVoxels)) || nv > size_t(tuning_.cutCheckMaxVoxels)) return;
    if (prevGrounded_.size() != world_.count()) return;
    const auto t0 = Clock::now();
    int lo[3] = {1 << 30, 1 << 30, 1 << 30}, hi[3] = {-1, -1, -1};
    for (size_t v : c.voxels) {
        int p[3];
        world_.coords(v, p[0], p[1], p[2]);
        for (int a = 0; a < 3; ++a) { lo[a] = std::min(lo[a], p[a]); hi[a] = std::max(hi[a], p[a]); }
    }
    // The piece on its own grid, one empty voxel of margin all round (so no node sits on the
    // local ground plane y = 0, which the solver holds fixed).
    World local;
    local.resize(hi[0] - lo[0] + 3, hi[1] - lo[1] + 3, hi[2] - lo[2] + 3);
    const int gnx = local.nx + 1, gny = local.ny + 1, gnz = local.nz + 1;
    std::vector<uint8_t> active(local.count(), 0), fixed(size_t(gnx) * gny * gnz, 0);
    auto grid = [&](int x, int y, int z) { return size_t(x) + size_t(gnx) * (size_t(y) + size_t(gny) * size_t(z)); };
    static const int nb[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    int faces = 0;
    for (size_t v : c.voxels) {
        int x, y, z;
        world_.coords(v, x, y, z);
        const int lx = x - lo[0] + 1, ly = y - lo[1] + 1, lz = z - lo[2] + 1;
        const size_t l = local.index(lx, ly, lz);
        local.mat[l] = world_.mat[v];
        local.damage[l] = world_.damage[v];
        active[l] = 1;
        for (int k = 0; k < 6; ++k) {
            const int a = x + nb[k][0], b = y + nb[k][1], cz = z + nb[k][2];
            if (!world_.inside(a, b, cz)) continue;
            const size_t u = world_.index(a, b, cz);
            if (!prevGrounded_[u] || world_.mat[u] != MAT_AIR) continue;
            // Attachment face: hold its four corners.
            ++faces;
            const int axis = k / 2, side = (k % 2 == 0) ? 1 : 0;
            const int base[3] = {lx, ly, lz};
            for (int q = 0; q < 4; ++q) {
                int g[3];
                const int a1 = (axis + 1) % 3, a2 = (axis + 2) % 3;
                g[axis] = base[axis] + side;
                g[a1] = base[a1] + (q & 1);
                g[a2] = base[a2] + ((q >> 1) & 1);
                fixed[grid(g[0], g[1], g[2])] = 1;
            }
        }
    }
    if (faces == 0) return;
    std::vector<FemSolver::ElementStress> stress;
    std::vector<int32_t> elemVoxel;
    int iters = 0;
    bool converged = false;
    {
        WorldUnlock unlocked(*this);  // the piece's solve reads only its own copy
        FemSolver fem;
        fem.set_extra_fixed(std::move(fixed));
        fem.build(local, active, &pool_);
        fem.restart(pool_);
        iters = fem.iterate(std::max(1, tuning_.cutCheckIterations), tuning_.cutCheckTolerance, pool_);
        converged = fem.converged();
        if (converged) {
            fem.compute_stress(local, stress, pool_);
            elemVoxel.resize(stress.size());
            for (size_t e = 0; e < stress.size(); ++e) elemVoxel[e] = fem.element_voxel(e);
        }
    }
    // An unfinished solve says nothing reliable (a hanging piece converges slowly, and conjugate
    // gradients' residual is not monotone on the way): such a piece falls unchanged.
    std::vector<size_t> failing;
    for (size_t e = 0; e < stress.size(); ++e) {
        if (stress[e].utilization < 1.f) continue;
        int x, y, z;
        local.coords(size_t(elemVoxel[e]), x, y, z);
        failing.push_back(world_.index(x - 1 + lo[0], y - 1 + lo[1], z - 1 + lo[2]));
    }
    ++stats_.cutPiecesChecked;
    if (!converged) ++stats_.cutChecksUnconverged;
    stats_.cutCheckIterMax = std::max(stats_.cutCheckIterMax, iters);
    if (!failing.empty()) {
        // Failing voxels of a loose piece shed no load onto the structure: no shock, no extra rebuild.
        const bool shock = shockPending_, dirty = topologyDirty_;
        const size_t stride = std::max<size_t>(1, failing.size() / size_t(std::max(1, tuning_.fragmentsPerWave)));
        for (size_t i = 0; i < failing.size(); ++i) {
            const size_t v = failing[i];
            world_.chunk[v] = -1;
            if (!(i % stride == 0 && spawn_fragment(v))) fail_voxel(v);
        }
        shockPending_ = shock;
        topologyDirty_ = dirty;
        stats_.cutFailedVoxels += int(failing.size());
        // Split what is left into face-connected parts (BFS on the local grid).
        std::vector<int32_t> part(local.count(), -1);
        std::vector<std::vector<size_t>> parts;
        for (size_t v : c.voxels) {
            if (world_.mat[v] == MAT_AIR || world_.chunk[v] != c.id) continue;
            int x, y, z;
            world_.coords(v, x, y, z);
            const size_t l0 = local.index(x - lo[0] + 1, y - lo[1] + 1, z - lo[2] + 1);
            if (part[l0] >= 0) continue;
            const int32_t id = int32_t(parts.size());
            parts.emplace_back();
            std::vector<size_t> stack{v};
            part[l0] = id;
            while (!stack.empty()) {
                const size_t u = stack.back();
                stack.pop_back();
                parts.back().push_back(u);
                int ux, uy, uz;
                world_.coords(u, ux, uy, uz);
                for (auto& d : nb) {
                    const int a = ux + d[0], b = uy + d[1], cz = uz + d[2];
                    if (!world_.inside(a, b, cz)) continue;
                    const size_t w = world_.index(a, b, cz);
                    if (world_.mat[w] == MAT_AIR || world_.chunk[w] != c.id) continue;
                    const size_t lw = local.index(a - lo[0] + 1, b - lo[1] + 1, cz - lo[2] + 1);
                    if (part[lw] >= 0) continue;
                    part[lw] = id;
                    stack.push_back(w);
                }
            }
        }
        c.voxels = parts.empty() ? std::vector<size_t>{} : std::move(parts[0]);
        for (size_t k = 1; k < parts.size(); ++k) {
            Chunk p;
            p.id = nextChunkId_++;
            p.voxels = std::move(parts[k]);
            for (size_t u : p.voxels) world_.chunk[u] = p.id;
            out.push_back(std::move(p));
        }
    }
    const double ms = ms_since(t0);
    stats_.cutCheckMsTotal += ms;
    stats_.cutCheckMsMax = std::max(stats_.cutCheckMsMax, ms);
}

// Sim thread: damage from debris hits and pieces that came to rest go into the world.
void Simulation::apply_debris_events() {
    for (auto& [v, e] : hitQueue_) hit_voxel(v, e);
    hitQueue_.clear();
    stats_.failedVoxels += debrisFailed_;
    debrisFailed_ = 0;
    stats_.piecesCracked += debrisCracked_;
    stats_.crackFailedVoxels += debrisCrackFailed_;
    debrisCracked_ = debrisCrackFailed_ = 0;
    for (size_t ci = 0; ci < chunks_.size();) {
        Chunk& c = chunks_[ci];
        if (!c.landed) { ++ci; continue; }
        if (c.restReason) {
            stats_.restTouchMax = std::max(stats_.restTouchMax, c.restTouch);
            stats_.restTouchSum += c.restTouch;
        }
        if (c.restReason == 1) ++stats_.restedStill;
        else if (c.restReason >= 2) {
            ++(c.restReason == 2 ? stats_.restedTouchLimit : stats_.restedAge);
            stats_.restCapVMax = std::max(stats_.restCapVMax, c.restV);
            stats_.restCapWMax = std::max(stats_.restCapWMax, c.restW);
            stats_.restCapVSum += c.restV;
            stats_.restCapWSum += c.restW;
            if (!c.restSupported) ++stats_.restCapUnsupported;
        }
        land_rigid(c);
        if (c.restReason >= 2) stats_.restCapLargest = std::max(stats_.restCapLargest, int(c.voxels.size()));
        if (c.voxels.size() >= 2) {
            ++stats_.landedPieces;
            stats_.largestLanded = std::max(stats_.largestLanded, int(c.voxels.size()));
        }
        if (int(c.voxels.size()) < tuning_.smallDebrisVoxels) pendingLanded_ += int(c.voxels.size());
        else topologyDirty_ = true;
        voxelsChanged_ = true;
        chunks_.erase(chunks_.begin() + long(ci));
    }
    stats_.debrisMsTotal = debrisMs_;
    stats_.debrisTicks = debrisTicks_;
}

void Simulation::damage_sphere(float cx, float cy, float cz, float radius, float amount) {
    std::lock_guard lk(editMu_);
    edits_.push_back({Edit::Damage, cx, cy, cz, radius, amount});
}

void Simulation::reset_scene() {
    std::lock_guard lk(editMu_);
    edits_.push_back({Edit::Reset, 0, 0, 0, 0, 0});
}

bool Simulation::fetch(Snapshot& out) {
    std::lock_guard lk(pubMu_);
    if (pub_.version == out.version) return false;
    out.version = pub_.version;
    out.stats = pub_.stats;
    out.debris = pub_.debris;
    out.debrisTime = pub_.debrisTime;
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
            std::lock_guard wl(worldMu_);
            std::lock_guard lk(editMu_);
            idle = edits_.empty() && !hitDamagePending_ && failQueue_.empty() && chunks_.empty() && !topologyDirty_ && !stiffnessDirty_ && stressChecked_ &&
                   pendingLanded_ == 0;
        }
        if (idle) std::this_thread::sleep_for(std::chrono::milliseconds(4));
        else if (stats_.tickMs < 2) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// Releases the next slice of the queued failure wave. The topology rebuild (and so the next
// solve) waits until the whole wave is out.
void Simulation::release_failures(double dt) {
    if (failHead_ >= failQueue_.size()) return;
    const bool wasDirty = topologyDirty_;
    const size_t n = std::max<size_t>(1, size_t(std::ceil(double(failTotal_) * dt / std::min(tuning_.spreadSeconds, double(failTotal_) * 0.0003))));  // small waves go out in about one tick
    for (size_t k = 0; k < n && failHead_ < failQueue_.size(); ++k, ++failHead_) {
        const size_t v = failQueue_[failHead_];
        if (!world_.mat[v]) continue;
        if (!(failHead_ % failStride_ == 0 && spawn_fragment(v))) fail_voxel(v);
    }
    const bool done = failHead_ >= failQueue_.size();
    if (done) { failQueue_.clear(); failHead_ = 0; }
    else topologyDirty_ = wasDirty;
    shockPending_ = true;
}

void Simulation::step(double dt) {
    const auto t0 = Clock::now();
    std::unique_lock worldLock(worldMu_);
    worldLocked_ = true;
    apply_edits();
    release_failures(dt);
    const auto tc = Clock::now();
    update_chunks(dt);
    apply_debris_events();
    if (!restShapes_.empty()) sync_rest_shapes();  // #34
    stats_.chunksMsTotal += ms_since(tc);
    // Small landed pieces wait for a batch, a forced rebuild, or the end of the collapse.
    // Deferred hit damage goes in once the running solve has been checked (or nothing is solving).
    if (hitDamagePending_ && stressChecked_) {
        hitDamagePending_ = false;
        if (!stiffnessDirty_ && !topologyDirty_) ++stats_.stiffFromHits;
        stiffnessDirty_ = true;
    }
    if (pendingLanded_ > 0 && (chunks_.empty() || pendingLanded_ >= tuning_.debrisBatchVoxels)) {
        if (!topologyDirty_) ++stats_.rebuildsForLanding;
        topologyDirty_ = true;
    }
    if (topologyDirty_) rebuild_topology();
    else if (stiffnessDirty_ && fem_.windowed()) rebuild_topology();  // the mesh is only a window
    else if (stiffnessDirty_) {
        const auto tb = Clock::now();
        WorldUnlock unlocked(*this);
        fem_.update_stiffness(world_, &pool_);
        prevDamage_ = world_.damage;
        fem_.restart(pool_);
        stiffnessDirty_ = false;
        begin_solve();
        stats_.buildMsTotal += ms_since(tb);
        stats_.stiffMsTotal += ms_since(tb);
        ++stats_.stiffUpdates;
    }

    const auto ts = Clock::now();
    if (!solve_done()) {
        WorldUnlock unlocked(*this);
        // Until converged or the tick budget is spent: one iteration at a time on the CPU
        // (~5 ms on the M1 room), up to 8 per submit on the GPU, so a tick overruns its
        // budget by at most one call.
        while (!solve_done() && ms_since(ts) < tuning_.tickBudgetMs)
        {
            // The GPU runs a few iterations per submit; never past the next checkpoint.
            const int room = std::min(nextCheckpoint_ - stats_.iterationsThisSolve,
                                      iteration_cap() - stats_.iterationsThisSolve);
            const int batch = fem_.on_gpu() ? std::clamp(room, 1, 8) : 1;
            const auto ti = Clock::now();
            const int n = fem_.iterate(batch, tuning_.solveTolerance, pool_);
            stats_.iterateMsTotal += ms_since(ti);
            stats_.iterationsThisSolve += n;
            stats_.totalIterations += n;
            if (n == 0) {
                // No progress possible (breakdown): treat like reaching the iteration cap.
                if (!fem_.converged()) stats_.iterationsThisSolve = iteration_cap();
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
    if (!debrisRunning_) publish_debris();
    worldLocked_ = false;
    worldLock.unlock();
    stats_.tickMs = ms_since(t0);
    stats_.tickMsTotal += stats_.tickMs;
    ++stats_.ticks;
    const auto tp = Clock::now();
    publish();
    stats_.publishMsTotal += ms_since(tp);
}

int Simulation::solve(int maxIters) {
    if (hitDamagePending_) { hitDamagePending_ = false; stiffnessDirty_ = true; }
    if (topologyDirty_) rebuild_topology();
    if (stiffnessDirty_ && fem_.windowed()) rebuild_topology();
    else if (stiffnessDirty_) {
        fem_.update_stiffness(world_, &pool_);
        prevDamage_ = world_.damage;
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
    if (trackLost_) lost_[v] = 1;
    world_.mat[v] = MAT_AIR;
    world_.damage[v] = 0;
    world_.chunk[v] = -1;
    ++stats_.failedVoxels;
    shockPending_ = true;
    topologyDirty_ = true;
    voxelsChanged_ = true;
}

// A failed voxel next to open air flies off as a one-voxel rigid piece instead of vanishing: moved
// one voxel into the free space, pushed outward with a little random speed and spin. Returns false
// (caller deletes the voxel as before) when fragments are off, too many are alive, or it is enclosed.
bool Simulation::spawn_fragment(size_t v) {
    if (!tuning_.fragments || !tuning_.rotatingDebris || !world_.mat[v] || world_.chunk[v] >= 0) return false;
    int alive = 0;
    for (const Chunk& o : chunks_) alive += o.fragment ? 1 : 0;
    if (alive >= tuning_.maxFragments) return false;
    int x, y, z;
    world_.coords(v, x, y, z);
    static const int nb[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    int freeDirs[6], nFree = 0;
    for (int k = 0; k < 6; ++k) {
        const int a = x + nb[k][0], b = y + nb[k][1], c = z + nb[k][2];
        if (!world_.inside(a, b, c) || b < 1) continue;
        if (world_.mat[world_.index(a, b, c)] == MAT_AIR) freeDirs[nFree++] = k;
    }
    if (nFree == 0) return false;
    auto U = [&](double lo, double hi) { return lo + (hi - lo) * std::uniform_real_distribution<double>(0, 1)(fragRng_); };
    const int dir = freeDirs[int(U(0, nFree - 0.001))];
    Chunk c;
    c.id = nextChunkId_++;
    c.voxels = {v};
    world_.chunk[v] = c.id;
    if (!make_rigid(c)) {
        world_.chunk[v] = -1;
        --nextChunkId_;
        return false;
    }
    c.fragment = true;
    const double h = kVoxelSize;
    const V3 d{double(nb[dir][0]), double(nb[dir][1]), double(nb[dir][2])};
    c.pos = c.pos + d * h;
    c.v = d * (double(tuning_.fragmentSpeed) * U(0.3, 1.0)) + V3{U(-0.3, 0.3), U(0.0, 0.6), U(-0.3, 0.3)};
    c.w = V3{U(-4, 4), U(-4, 4), U(-4, 4)};
    ++stats_.failedVoxels;
    ++stats_.fragmentsSpawned;
    shockPending_ = true;
    topologyDirty_ = true;
    voxelsChanged_ = true;
    if (trackLost_) lost_[v] = 1;
    chunks_.push_back(std::move(c));
    return true;
}

void Simulation::apply_edits() {
    std::vector<Edit> edits;
    {
        std::lock_guard lk(editMu_);
        edits.swap(edits_);
    }
    for (const Edit& e : edits) {
        if (e.kind == Edit::Reset) {
            world_.clear();
            if (sceneBuilder_) sceneBuilder_(world_);
            chunks_.clear();
            rubble_.assign(world_.count(), 0);
            restShapes_.clear();
            restOwner_.assign(world_.count(), -1);
            dirtyAll_ = true;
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
    for (auto& [p, b] : contacts) {
        hit_voxel(p, share);
        if (b != SIZE_MAX) hit_voxel(b, share);
    }
}

// Adds damage to a voxel of the world from an energy share (J).
void Simulation::hit_voxel(size_t v, double energyShare) {
    if (!world_.mat[v]) return;
    const float add = float(energyShare / material(world_.mat[v]).impactEnergy);
    world_.damage[v] = std::min(1.f, world_.damage[v] + add);
    voxelsChanged_ = true;
    if (world_.damage[v] >= 0.999f) fail_voxel(v);
    else if (tuning_.deferHitDamage) hitDamagePending_ = true;
    else stiffnessDirty_ = true;
}

// ---- Rotating debris (STATUS #11) -------------------------------------------------------------

bool Simulation::rigid_solid(int x, int y, int z) const {
    if (x < 0 || z < 0 || y < 0 || x >= world_.nx || z >= world_.nz) return true;  // ground and side walls
    if (y >= world_.ny) return false;
    return world_.mat[world_.index(x, y, z)] != MAT_AIR;
}

// Turns a freshly cut-off piece into a rigid body, taking its voxels out of the world grid.
// Returns false (piece stays in the grid and falls straight) when it is too big or too many fly.
bool Simulation::make_rigid(Chunk& c) {
    if (!tuning_.rotatingDebris || c.voxels.empty()) return false;
    int rigidCount = 0;
    for (const Chunk& o : chunks_) rigidCount += o.rigid ? 1 : 0;
    if (rigidCount >= tuning_.maxRigidChunks) {
        ++stats_.straightByCount;
        stats_.largestStraight = std::max(stats_.largestStraight, int(c.voxels.size()));
        return false;
    }
    int lo[3] = {1 << 30, 1 << 30, 1 << 30}, hi[3] = {-1, -1, -1};
    for (size_t v : c.voxels) {
        int p[3];
        world_.coords(v, p[0], p[1], p[2]);
        for (int a = 0; a < 3; ++a) { lo[a] = std::min(lo[a], p[a]); hi[a] = std::max(hi[a], p[a]); }
    }
    int dim[3];
    long long cellCount = 1;
    for (int a = 0; a < 3; ++a) { dim[a] = hi[a] - lo[a] + 1; cellCount *= dim[a]; }
    if (cellCount > tuning_.maxRigidCells) {
        ++stats_.straightByCells;
        stats_.largestStraight = std::max(stats_.largestStraight, int(c.voxels.size()));
        return false;
    }
    const double h = kVoxelSize;
    auto local = [&](int x, int y, int z) { return x + dim[0] * (y + dim[1] * z); };
    std::vector<uint32_t> cells(size_t(cellCount), 0u);
    std::vector<int32_t> order;
    order.reserve(c.voxels.size());
    for (size_t v : c.voxels) {
        int p[3];
        world_.coords(v, p[0], p[1], p[2]);
        const int l = local(p[0] - lo[0], p[1] - lo[1], p[2] - lo[2]);
        const uint32_t d = uint32_t(std::clamp(world_.damage[v], 0.f, 1.f) * 255.f + 0.5f);
        cells[size_t(l)] = uint32_t(world_.mat[v]) | (d << 8);
        order.push_back(l);
    }
    if (!setup_rigid(c, dim, cells, order)) {
        ++stats_.straightBySamples;
        stats_.largestStraight = std::max(stats_.largestStraight, int(c.voxels.size()));
        return false;
    }
    stats_.largestRigid = std::max(stats_.largestRigid, int(c.voxels.size()));
    for (size_t v : c.voxels) {
        world_.mat[v] = MAT_AIR;
        world_.damage[v] = 0;
        world_.chunk[v] = -1;
    }
    c.pos = V3{lo[0] * h, lo[1] * h, lo[2] * h} + c.com;
    c.v = V3{};
    c.w = V3{};
    c.q = Q{};
    c.restTime = 0;
    c.age = 0;
    voxelsChanged_ = true;
    return true;
}

bool Simulation::setup_rigid(Chunk& c, const int dim[3], std::vector<uint32_t>& cells, const std::vector<int32_t>& order) {
    const double h = kVoxelSize;
    auto local = [&](int x, int y, int z) { return x + dim[0] * (y + dim[1] * z); };
    auto at = [&](int32_t l, int p[3]) { p[0] = l % dim[0]; p[1] = (l / dim[0]) % dim[1]; p[2] = l / (dim[0] * dim[1]); };
    double mass = 0;
    V3 com;
    for (int32_t l : order) {
        int p[3];
        at(l, p);
        const double m = material(uint8_t(cells[size_t(l)] & 0xff)).density * h * h * h;
        mass += m;
        com = com + V3{(p[0] + 0.5) * h, (p[1] + 0.5) * h, (p[2] + 0.5) * h} * m;
    }
    if (mass <= 0) return false;
    com = com * (1.0 / mass);
    // Inertia tensor about the centre of mass (voxels as point masses plus their own cube inertia).
    double ixx = 0, iyy = 0, izz = 0, ixy = 0, ixz = 0, iyz = 0;
    for (int32_t l : order) {
        int p[3];
        at(l, p);
        const double m = material(uint8_t(cells[size_t(l)] & 0xff)).density * h * h * h;
        const V3 d = V3{(p[0] + 0.5) * h, (p[1] + 0.5) * h, (p[2] + 0.5) * h} - com;
        const double own = m * h * h / 6.0;
        ixx += m * (d.y * d.y + d.z * d.z) + own;
        iyy += m * (d.x * d.x + d.z * d.z) + own;
        izz += m * (d.x * d.x + d.y * d.y) + own;
        ixy -= m * d.x * d.y;
        ixz -= m * d.x * d.z;
        iyz -= m * d.y * d.z;
    }
    M3 inertia;
    inertia.m[0] = ixx; inertia.m[1] = ixy; inertia.m[2] = ixz;
    inertia.m[3] = ixy; inertia.m[4] = iyy; inertia.m[5] = iyz;
    inertia.m[6] = ixz; inertia.m[7] = iyz; inertia.m[8] = izz;
    // Contact points: the corners of every voxel that has an empty face.
    std::vector<std::pair<long long, int32_t>> keyed;
    auto filled = [&](int x, int y, int z) {
        return x >= 0 && y >= 0 && z >= 0 && x < dim[0] && y < dim[1] && z < dim[2] && (cells[size_t(local(x, y, z))] & 0xff);
    };
    for (int32_t l : order) {
        int p[3];
        at(l, p);
        const int x = p[0], y = p[1], z = p[2];
        const bool surface = !filled(x + 1, y, z) || !filled(x - 1, y, z) || !filled(x, y + 1, z) || !filled(x, y - 1, z) ||
                             !filled(x, y, z + 1) || !filled(x, y, z - 1);
        if (!surface) continue;
        for (int k = 0; k < 8; ++k) {
            const long long cx = x + (k & 1), cy = y + ((k >> 1) & 1), cz = z + ((k >> 2) & 1);
            keyed.emplace_back((cx << 40) | (cy << 20) | cz, int32_t(local(x, y, z)));
        }
    }
    std::sort(keyed.begin(), keyed.end());
    keyed.erase(std::unique(keyed.begin(), keyed.end(), [](auto& a, auto& b) { return a.first == b.first; }), keyed.end());
    if (int(keyed.size()) > tuning_.maxRigidSamples) {
        if (!tuning_.subsampleContacts) return false;
        // Keep about maxRigidSamples corners, picked by a hash of their position so the subset is
        // spread evenly over the surface (no stripes from the sort order) and the same every run.
        const uint64_t keepBelow = uint64_t(double(tuning_.maxRigidSamples) / double(keyed.size()) * 4294967296.0);
        auto mix = [](uint64_t k) {
            k ^= k >> 33; k *= 0xff51afd7ed558ccdull; k ^= k >> 33; k *= 0xc4ceb9fe1a85ec53ull; k ^= k >> 33;
            return k & 0xffffffffull;
        };
        keyed.erase(std::remove_if(keyed.begin(), keyed.end(), [&](const auto& kc) { return mix(uint64_t(kc.first)) >= keepBelow; }),
                    keyed.end());
        ++stats_.subsampledPieces;
    }
    c.samples.clear();
    double radius = 0;
    for (auto& [key, cell] : keyed) {
        const int cx = int(key >> 40), cy = int((key >> 20) & 0xfffff), cz = int(key & 0xfffff);
        c.samples.push_back({int16_t(cx), int16_t(cy), int16_t(cz), cell});
        radius = std::max(radius, length(V3{cx * h, cy * h, cz * h} - com));
    }
    c.rigid = true;
    c.dim[0] = dim[0]; c.dim[1] = dim[1]; c.dim[2] = dim[2];
    c.cells = std::move(cells);
    c.com = com;
    c.mass = mass;
    c.invIBody = inverse(inertia);
    c.radius = radius;
    c.cellsDirty = true;
    return true;
}

bool Simulation::rigid_substep(Chunk& c, double dt) {
    const double h = kVoxelSize;
    constexpr double kRestitution = 0.15, kFriction = 0.6, kSlop = 0.002;
    c.v.y -= kGravity * dt;
    c.pos = c.pos + c.v * dt;
    c.q = integrate(c.q, c.w, dt);
    const M3 R = to_matrix(c.q);
    const M3 invI = R * c.invIBody * transpose(R);
    const double invM = 1.0 / c.mass;
    struct Contact {
        V3 r, n;
        double depth;
        int32_t cell;     // piece voxel (local index)
        size_t world;     // static voxel hit, or SIZE_MAX (ground, walls)
        double energy = 0;
    };
    static thread_local std::vector<Contact> cs;
    cs.clear();
    static const int dirs[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    for (const Sample& s : c.samples) {
        const V3 r = R * (V3{s.cx * h, s.cy * h, s.cz * h} - c.com);
        const V3 p = c.pos + r;
        // Points within kSlop above a surface count as touching it, so a piece lying flat
        // pushes up evenly under all its bottom corners instead of tipping about whichever
        // corner happens to sink in first.
        const double pc[3] = {p.x / h, (p.y - kSlop) / h, p.z / h};
        const int cell[3] = {int(std::floor(pc[0])), int(std::floor(pc[1])), int(std::floor(pc[2]))};
        if (!rigid_solid(cell[0], cell[1], cell[2])) continue;
        // Leave the solid cell through its nearest empty face.
        double best = 1e30;
        int bd = 2;
        bool found = false;
        for (int d = 0; d < 6; ++d) {
            if (rigid_solid(cell[0] + dirs[d][0], cell[1] + dirs[d][1], cell[2] + dirs[d][2])) continue;
            const int a = d / 2;
            const double f = pc[a] - cell[a];
            const double dist = (dirs[d][a] > 0 ? 1.0 - f : f) * h;
            if (dist < best) { best = dist; bd = d; found = true; }
        }
        Contact ct;
        ct.r = r;
        ct.cell = s.cell;
        if (found) {
            ct.n = V3{double(dirs[bd][0]), double(dirs[bd][1]), double(dirs[bd][2])};
            ct.depth = best - (bd == 2 ? kSlop : 0.0);
        } else {
            ct.n = V3{0, 1, 0};
            ct.depth = (cell[1] + 1) * h - p.y;
        }
        ct.world = (cell[0] >= 0 && cell[1] >= 0 && cell[2] >= 0 && cell[0] < world_.nx && cell[1] < world_.ny && cell[2] < world_.nz)
                       ? world_.index(cell[0], cell[1], cell[2])
                       : SIZE_MAX;
        cs.push_back(ct);
        if (cs.size() >= 256) break;
    }
    if (cs.empty()) return false;
    // Contacts with the same surface direction act as one: a single impulse at their centre, so a
    // flat landing pushes straight up and a corner or edge landing tips the piece about it.
    struct Group {
        Contact ct;
        int count = 0;
        V3 rsum;
        double depth = 0;
    };
    Group groups[6];
    auto dirIndex = [](const V3& n) {
        return n.x > 0.5 ? 0 : n.x < -0.5 ? 1 : n.y > 0.5 ? 2 : n.y < -0.5 ? 3 : n.z > 0.5 ? 4 : 5;
    };
    for (const Contact& ct : cs) {
        Group& g = groups[dirIndex(ct.n)];
        g.ct.n = ct.n;
        g.rsum = g.rsum + ct.r;
        g.depth = std::max(g.depth, std::max(ct.depth, 0.0));
        ++g.count;
    }
    std::vector<Contact*> active;
    for (Group& g : groups)
        if (g.count) {
            g.ct.r = g.rsum * (1.0 / g.count);
            g.ct.depth = g.depth;
            active.push_back(&g.ct);
        }
    for (int pass = 0; pass < 4; ++pass) {
        for (Contact* ctp : active) {
            Contact& ct = *ctp;
            V3 vr = c.v + cross(c.w, ct.r);
            const double vn = dot(vr, ct.n);
            if (vn >= 0) continue;
            const double denom = invM + dot(cross(invI * cross(ct.r, ct.n), ct.r), ct.n);
            const double e = (pass == 0 && -vn > 1.0) ? kRestitution : 0.0;
            const double j = -(1.0 + e) * vn / denom;
            const V3 imp = ct.n * j;
            c.v = c.v + imp * invM;
            c.w = c.w + invI * cross(ct.r, imp);
            if (pass == 0 && -vn > 0.5) ct.energy = 0.5 * j * (-vn);  // slower touches are resting, not impacts
            vr = c.v + cross(c.w, ct.r);
            const V3 vt = vr - ct.n * dot(vr, ct.n);
            const double vtl = length(vt);
            if (vtl > 1e-9) {
                const V3 t = vt * (1.0 / vtl);
                const double dt2 = invM + dot(cross(invI * cross(ct.r, t), ct.r), t);
                const double jt = std::min(vtl / dt2, kFriction * j);
                const V3 fi = t * (-jt);
                c.v = c.v + fi * invM;
                c.w = c.w + invI * cross(ct.r, fi);
            }
        }
    }
    // #27a: remember the hardest hit (all directions together) for crack_on_landing, at the
    // centre of the contacts of its strongest direction.
    if (tuning_.crackOnLanding && c.crackCooldown <= 0) {
        double e = 0;
        const Group* best = nullptr;
        for (const Group& g : groups)
            if (g.count) {
                e += g.ct.energy;
                if (!best || g.ct.energy > best->ct.energy) best = &g;
            }
        if (best && e > c.crackEnergy) {
            c.crackEnergy = e;
            c.crackNormal = best->ct.n;
            c.crackPoint = transpose(R) * best->ct.r + c.com;
        }
    }
    // Push the piece out of the deepest overlap along each axis direction.
    c.pos = c.pos + V3{groups[0].depth - groups[1].depth, groups[2].depth - groups[3].depth, groups[4].depth - groups[5].depth};
    // Impact damage: a share of the energy lost in the collision, half to each side, spread over
    // the contact points of that direction.
    if (tuning_.impactAbsorbed > 0.f) {
        for (const Contact& ct : cs) {
            const Group& g = groups[dirIndex(ct.n)];
            const double e = g.ct.energy / g.count;
            if (e < 0.02) continue;
            const double share = tuning_.impactAbsorbed * e * 0.5;
            const uint32_t cellv = c.cells[size_t(ct.cell)];
            const uint8_t m = uint8_t(cellv & 0xff);
            if (m) {
                const double dmg = ((cellv >> 8) & 0xff) / 255.0 + share / material(m).impactEnergy;
                if (dmg >= 0.999) {
                    c.cells[size_t(ct.cell)] = 0;
                    ++debrisFailed_;
                } else {
                    c.cells[size_t(ct.cell)] = m | (uint32_t(dmg * 255.0 + 0.5) << 8);
                }
                c.cellsDirty = true;
            }
            if (ct.world != SIZE_MAX) hitQueue_.emplace_back(ct.world, share);  // applied by the sim thread
        }
    }
    return true;
}

bool Simulation::advance_rigid(Chunk& c, double dt) {
    const double h = kVoxelSize;
    c.age += dt;
    c.crackCooldown = std::max(0.0, c.crackCooldown - dt);
    const double speed = length(c.v) + length(c.w) * c.radius;
    const int n = std::clamp(int(std::ceil(std::max(speed * dt / (0.3 * h), dt / 0.008))), 1, 40);
    bool touching = false;
    for (int i = 0; i < n; ++i) touching = rigid_substep(c, dt / n);
    if (c.crackEnergy > 0) {  // #27a: a hard hit this step may crack the piece (and split it)
        double e = c.crackEnergy;
        c.crackEnergy = 0;
        if (tuning_.crackAccumulate && c.mass > 0) {  // #31: hits add up
            if (e >= tuning_.crackMinHitPerKg * c.mass) {
                c.hitPerKg += e / c.mass;
                crack_on_landing(c, c.hitPerKg * c.mass);
            }
        } else {
            crack_on_landing(c, e);
        }
    }
    c.touchTime = touching ? c.touchTime + dt : 0.0;
    if (tuning_.settleBeforeRest) {
        // #30: rolling friction only on a piece standing on its contacts; one tipping over an edge
        // or sliding off a ledge keeps the light damping and finishes its move.
        const bool slowish = touching && length(c.v) < 0.5;
        const bool supported = slowish && rigid_supported(c);
        if (touching) c.w = c.w * std::exp(-(supported ? tuning_.settleRollDamping : 1.5) * dt);
        // Still = moved less than settleSpeed / settleSpin on average since the spell began. The
        // contact solver keeps a standing piece rocking in place at up to ~1.6 rad/s (measured), so
        // the speed of one step says little; the net move over the spell does.
        if (!supported) {
            c.restTime = 0.0;
        } else {
            if (c.restTime == 0.0) { c.settlePos = c.pos; c.settleQ = c.q; }
            const Q a = c.settleQ, d = c.q * Q{a.w, -a.x, -a.y, -a.z};
            const double turned = 2.0 * std::acos(std::min(1.0, std::fabs(d.w)));
            const double span = tuning_.settleSeconds;
            if (length(c.pos - c.settlePos) > tuning_.settleSpeed * span || turned > tuning_.settleSpin * span)
                c.restTime = 0.0;  // still moving: a new spell starts next step from here
            else
                c.restTime += dt;
        }
        c.restReason = c.restTime >= tuning_.settleSeconds ? 1 : c.touchTime >= tuning_.settleMaxTouch ? 2 : c.age > 10.0 ? 3 : 0;
    } else {
        if (touching) c.w = c.w * std::exp(-(length(c.v) < 0.5 ? 8.0 : 1.5) * dt);  // rolling friction: lets tumbles die out
        const bool slow = length(c.v) < 0.25 && length(c.w) < 0.8;
        c.restTime = (touching && slow) ? c.restTime + dt : 0.0;
        c.restReason = c.restTime >= 0.2 ? 1 : c.touchTime >= tuning_.maxRollSeconds ? 2 : c.age > 10.0 ? 3 : 0;
    }
    if (c.restReason) {  // the sim thread writes it into the grid (apply_debris_events)
        c.restV = length(c.v);
        c.restW = length(c.w);
        c.restTouch = c.touchTime;
        c.restSupported = c.restReason == 1 || rigid_supported(c);
        return true;
    }
    return false;
}

bool Simulation::rigid_supported(const Chunk& c) const {
    const double h = kVoxelSize, tol = 0.1 * h;
    const M3 R = to_matrix(c.q);
    using P2 = std::pair<double, double>;  // (x, z)
    static thread_local std::vector<P2> pts;
    pts.clear();
    for (const Sample& s : c.samples) {
        const V3 p = c.pos + R * (V3{s.cx * h, s.cy * h, s.cz * h} - c.com);
        const double pc[3] = {p.x, p.y, p.z};
        int lo[3], hi[3];
        for (int a = 0; a < 3; ++a) {
            lo[a] = int(std::floor((pc[a] - tol) / h));
            hi[a] = int(std::floor((pc[a] + tol) / h));
        }
        bool touch = false;
        for (int z = lo[2]; z <= hi[2] && !touch; ++z)
            for (int y = lo[1]; y <= hi[1] && !touch; ++y)
                for (int x = lo[0]; x <= hi[0] && !touch; ++x) touch = rigid_solid(x, y, z);
        if (touch) pts.push_back({p.x, p.z});
    }
    if (pts.empty()) return false;
    // Horizontal convex hull (monotone chain), then: is the centre of mass inside it (or within
    // eps of it, so a piece standing on one edge or point exactly above its centre counts)?
    std::sort(pts.begin(), pts.end());
    pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
    auto crossz = [](const P2& o, const P2& a, const P2& b) {
        return (a.first - o.first) * (b.second - o.second) - (a.second - o.second) * (b.first - o.first);
    };
    std::vector<P2> hull(2 * pts.size());
    size_t k = 0;
    for (size_t i = 0; i < pts.size(); ++i) {
        while (k >= 2 && crossz(hull[k - 2], hull[k - 1], pts[i]) <= 0) --k;
        hull[k++] = pts[i];
    }
    for (size_t i = pts.size() - 1, t = k + 1; i-- > 0;) {
        while (k >= t && crossz(hull[k - 2], hull[k - 1], pts[i]) <= 0) --k;
        hull[k++] = pts[i];
    }
    if (k > 1) --k;  // last point repeats the first
    hull.resize(k);
    const P2 g{c.pos.x, c.pos.z};
    const double eps = 0.02 * h;
    auto segDist = [](const P2& a, const P2& b, const P2& p) {
        const double dx = b.first - a.first, dz = b.second - a.second, l2 = dx * dx + dz * dz;
        const double t = l2 > 0 ? std::clamp(((p.first - a.first) * dx + (p.second - a.second) * dz) / l2, 0.0, 1.0) : 0.0;
        const double ex = a.first + t * dx - p.first, ez = a.second + t * dz - p.second;
        return std::sqrt(ex * ex + ez * ez);
    };
    if (k < 3) return segDist(hull[0], hull[k - 1], g) <= eps;
    bool inside = true;
    for (size_t i = 0; i < k && inside; ++i) inside = crossz(hull[i], hull[(i + 1) % k], g) >= 0;
    if (inside) return true;
    for (size_t i = 0; i < k; ++i)
        if (segDist(hull[i], hull[(i + 1) % k], g) <= eps) return true;
    return false;
}

// Puts a resting piece back into the grid: turned to the nearest of the 24 axis-aligned
// orientations, moved onto the voxel lattice, lifted out of any overlap and lowered onto its support.
void Simulation::land_rigid(Chunk& c) {
    const double h = kVoxelSize;
    const M3 R = to_matrix(c.q);
    M3 best;
    double bestScore = -1e30;
    const int perms[6][3] = {{0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0}};
    const int permSign[6] = {1, -1, -1, 1, 1, -1};
    for (int pi = 0; pi < 6; ++pi)
        for (int sg = 0; sg < 8; ++sg) {
            const double s[3] = {(sg & 1) ? -1.0 : 1.0, (sg & 2) ? -1.0 : 1.0, (sg & 4) ? -1.0 : 1.0};
            if (permSign[pi] * s[0] * s[1] * s[2] < 0) continue;  // keep proper rotations only
            M3 t;
            for (int i = 0; i < 9; ++i) t.m[i] = 0;
            for (int row = 0; row < 3; ++row) t.m[row * 3 + perms[pi][row]] = s[row];
            double score = 0;
            for (int i = 0; i < 9; ++i) score += t.m[i] * R.m[i];
            if (score > bestScore) { bestScore = score; best = t; }
        }
    struct Cell { int x, y, z; uint32_t packed; int32_t src; };  // src: local cell it came from (#34)
    std::vector<Cell> out;
    out.reserve(c.cells.size() / 4 + 8);
    double shift[3] = {0, 0, 0};
    bool first = true;
    for (int z = 0; z < c.dim[2]; ++z)
        for (int y = 0; y < c.dim[1]; ++y)
            for (int x = 0; x < c.dim[0]; ++x) {
                const uint32_t pk = c.cells[size_t(x + c.dim[0] * (y + c.dim[1] * z))];
                if (!(pk & 0xff)) continue;
                const V3 w = c.pos + best * (V3{(x + 0.5) * h, (y + 0.5) * h, (z + 0.5) * h} - c.com);
                const double a[3] = {w.x / h - 0.5, w.y / h - 0.5, w.z / h - 0.5};
                if (first) {
                    for (int k = 0; k < 3; ++k) shift[k] = std::round(a[k]) - a[k];
                    first = false;
                }
                out.push_back({int(std::lround(a[0] + shift[0])), int(std::lround(a[1] + shift[1])),
                               int(std::lround(a[2] + shift[2])), pk, int32_t(x + c.dim[0] * (y + c.dim[1] * z))});
            }
    stats_.landVoxelsIn += long(out.size());
    if (tuning_.landKeepAngle && !out.empty()) {
        // Rasterize the piece at its real pose: every voxel centre goes to the cell it lies in
        // (forward), plus every cell whose centre lies inside a voxel of the piece (inverse), so a
        // tilted piece gets neither holes nor lost voxels. Forward cells keep their own material.
        out.clear();
        const M3 Rt = transpose(R);
        for (int z = 0; z < c.dim[2]; ++z)
            for (int y = 0; y < c.dim[1]; ++y)
                for (int x = 0; x < c.dim[0]; ++x) {
                    const uint32_t pk = c.cells[size_t(x + c.dim[0] * (y + c.dim[1] * z))];
                    if (!(pk & 0xff)) continue;
                    const V3 w = c.pos + R * (V3{(x + 0.5) * h, (y + 0.5) * h, (z + 0.5) * h} - c.com);
                    out.push_back({int(std::floor(w.x / h)), int(std::floor(w.y / h)), int(std::floor(w.z / h)), pk,
                                   int32_t(x + c.dim[0] * (y + c.dim[1] * z))});
                }
        int blo[3] = {1 << 30, 1 << 30, 1 << 30}, bhi[3] = {-(1 << 30), -(1 << 30), -(1 << 30)};
        for (const Cell& k : out) {
            blo[0] = std::min(blo[0], k.x - 1); bhi[0] = std::max(bhi[0], k.x + 1);
            blo[1] = std::min(blo[1], k.y - 1); bhi[1] = std::max(bhi[1], k.y + 1);
            blo[2] = std::min(blo[2], k.z - 1); bhi[2] = std::max(bhi[2], k.z + 1);
        }
        for (int Z = blo[2]; Z <= bhi[2]; ++Z)
            for (int Y = blo[1]; Y <= bhi[1]; ++Y)
                for (int X = blo[0]; X <= bhi[0]; ++X) {
                    const V3 l = Rt * (V3{(X + 0.5) * h, (Y + 0.5) * h, (Z + 0.5) * h} - c.pos) + c.com;
                    const int lx = int(std::floor(l.x / h)), ly = int(std::floor(l.y / h)), lz = int(std::floor(l.z / h));
                    if (lx < 0 || ly < 0 || lz < 0 || lx >= c.dim[0] || ly >= c.dim[1] || lz >= c.dim[2]) continue;
                    const int32_t li = int32_t(lx + c.dim[0] * (ly + c.dim[1] * lz));
                    const uint32_t pk = c.cells[size_t(li)];
                    if (pk & 0xff) out.push_back({X, Y, Z, pk, li});
                }
        auto key = [](const Cell& k) { return (int64_t(k.x + 4096) << 26) | (int64_t(k.y + 4096) << 13) | int64_t(k.z + 4096); };
        std::stable_sort(out.begin(), out.end(), [&](const Cell& a, const Cell& b) { return key(a) < key(b); });
        out.erase(std::unique(out.begin(), out.end(), [&](const Cell& a, const Cell& b) { return key(a) == key(b); }), out.end());
    }
    stats_.landVoxelsOut += long(out.size());
    c.voxels.clear();
    if (out.empty()) return;
    int dx = 0, dy = 0, dz = 0;
    int lo[3] = {1 << 30, 1 << 30, 1 << 30}, hi[3] = {-(1 << 30), -(1 << 30), -(1 << 30)};
    for (const Cell& k : out) {
        lo[0] = std::min(lo[0], k.x); hi[0] = std::max(hi[0], k.x);
        lo[1] = std::min(lo[1], k.y); hi[1] = std::max(hi[1], k.y);
        lo[2] = std::min(lo[2], k.z); hi[2] = std::max(hi[2], k.z);
    }
    if (lo[0] < 0) dx = -lo[0]; else if (hi[0] >= world_.nx) dx = world_.nx - 1 - hi[0];
    if (lo[2] < 0) dz = -lo[2]; else if (hi[2] >= world_.nz) dz = world_.nz - 1 - hi[2];
    auto overlaps = [&](int ox, int oy, int oz) {
        for (const Cell& k : out)
            if (rigid_solid(k.x + ox, k.y + oy, k.z + oz)) return true;
        return false;
    };
    dy = std::max(0, -lo[1]);
    const int dy0 = dy;
    std::vector<uint8_t> keep(out.size(), 1);
    if (tuning_.landSearchRadius <= 0) {
        while (dy < world_.ny && overlaps(dx, dy, dz)) ++dy;
    } else if (overlaps(dx, dy, dz)) {
        // Nearest free offset (by distance, then lower first), within landSearchRadius; big
        // pieces search a smaller box to bound the cost.
        const int R = out.size() > 20000 ? std::min(2, tuning_.landSearchRadius) : tuning_.landSearchRadius;
        std::vector<std::array<int, 4>> offs;
        for (int oz = -R; oz <= R; ++oz)
            for (int oy = -R; oy <= R; ++oy)
                for (int ox = -R; ox <= R; ++ox) offs.push_back({ox * ox + oy * oy + oz * oz, oy, ox, oz});
        std::sort(offs.begin(), offs.end());
        bool found = false;
        for (const auto& o : offs) {
            if (lo[1] + dy + o[1] < 0) continue;
            if (!overlaps(dx + o[2], dy + o[1], dz + o[3])) {
                dx += o[2]; dy += o[1]; dz += o[3];
                found = true;
                break;
            }
        }
        if (!found) {
            // Nowhere free nearby: stay put and drop the blocked cells rather than teleport.
            for (size_t i = 0; i < out.size(); ++i)
                if (rigid_solid(out[i].x + dx, out[i].y + dy, out[i].z + dz)) { keep[i] = 0; ++stats_.landVoxelsDropped; }
        }
    }
    // Lower onto whatever is underneath.
    for (;;) {
        bool supported = false;
        for (const Cell& k : out)
            if (rigid_solid(k.x + dx, k.y + dy - 1 + 0, k.z + dz)) { supported = true; break; }
        if (supported || dy <= -lo[1]) break;
        --dy;
    }
    stats_.maxLandLift = std::max(stats_.maxLandLift, dy - dy0);
    if (dy - dy0 > 4) ++stats_.bigLandLifts;
    std::vector<std::pair<size_t, int32_t>> written;
    written.reserve(out.size());
    for (size_t i = 0; i < out.size(); ++i) {
        if (!keep[i]) continue;
        const Cell& k = out[i];
        const int x = k.x + dx, y = k.y + dy, z = k.z + dz;
        if (!world_.inside(x, y, z)) continue;
        const size_t v = world_.index(x, y, z);
        world_.mat[v] = uint8_t(k.packed & 0xff);
        world_.damage[v] = float((k.packed >> 8) & 0xff) / 255.f;
        world_.chunk[v] = -1;
        if (rubble_.size() == world_.count()) rubble_[v] = 1;
        c.voxels.push_back(v);
        written.emplace_back(v, k.src);
    }
    voxelsChanged_ = true;
    // #34: keep the piece as it lay (moved by the same whole-voxel shift as its grid copy).
    if (tuning_.keepRestShape && c.rigid && !written.empty()) keep_rest_shape(c, written, V3{dx * h, dy * h, dz * h});
}

// STATUS #34: remembers a landed rigid piece for drawing (see Tuning::keepRestShape).
void Simulation::keep_rest_shape(const Chunk& c, const std::vector<std::pair<size_t, int32_t>>& written, const V3& shift) {
    const size_t n = world_.count();
    if (restOwner_.size() != n) restOwner_.assign(n, -1);
    RestShape rs;
    rs.body.id = c.id;
    rs.body.rigid = true;
    for (int a = 0; a < 3; ++a) rs.body.dim[a] = c.dim[a];
    rs.body.cells.assign(c.cells.size(), 0u);
    rs.map = written;
    // Cells that lost their grid voxel to a neighbour when the piece was rasterized (two cells in
    // one voxel) follow the voxel their centre lies in, if that voxel was written for this piece;
    // otherwise they are not in the grid and are not drawn either.
    std::vector<uint8_t> mapped(c.cells.size(), 0);
    for (const auto& [v, l] : written) mapped[size_t(l)] = 1;
    std::vector<size_t> mine;
    mine.reserve(written.size());
    for (const auto& [v, l] : written) mine.push_back(v);
    std::sort(mine.begin(), mine.end());
    const double h = kVoxelSize;
    const M3 R = to_matrix(c.q);
    for (int z = 0; z < c.dim[2]; ++z)
        for (int y = 0; y < c.dim[1]; ++y)
            for (int x = 0; x < c.dim[0]; ++x) {
                const size_t l = size_t(x + c.dim[0] * (y + c.dim[1] * z));
                if (mapped[l] || !(c.cells[l] & 0xffu)) continue;
                const V3 w = c.pos + shift + R * (V3{(x + 0.5) * h, (y + 0.5) * h, (z + 0.5) * h} - c.com);
                const int X = int(std::floor(w.x / h)), Y = int(std::floor(w.y / h)), Z = int(std::floor(w.z / h));
                if (!world_.inside(X, Y, Z)) continue;
                const size_t v = world_.index(X, Y, Z);
                if (std::binary_search(mine.begin(), mine.end(), v)) {
                    rs.map.emplace_back(v, int32_t(l));
                    mapped[l] = 1;
                }
            }
    for (const auto& [v, l] : rs.map) rs.body.cells[size_t(l)] = c.cells[size_t(l)];
    rs.body.com = c.com;
    rs.body.pos = c.pos + shift;
    rs.body.q = c.q;
    rs.body.cracks = c.cracks;
    rs.order = restOrder_++;
    for (const auto& [v, l] : written) {
        const int32_t old = restOwner_[v];
        if (old >= 0 && old != c.id) voxelsChanged_ = true;  // the old owner loses it at the next sync
        restOwner_[v] = c.id;
    }
    restShapes_.push_back(std::move(rs));
    while (int(restShapes_.size()) > std::max(0, tuning_.restShapeMax)) {
        size_t oldest = 0;
        for (size_t i = 1; i < restShapes_.size(); ++i)
            if (restShapes_[i].order < restShapes_[oldest].order) oldest = i;
        give_up_rest_shape(oldest);
        ++stats_.restShapesGivenUp;
    }
    stats_.restShapes = int(restShapes_.size());
}

// Its voxels go back to being drawn by the grid.
void Simulation::give_up_rest_shape(size_t i) {
    RestShape& rs = restShapes_[i];
    for (const auto& [v, l] : rs.map)
        if (restOwner_[v] == rs.body.id) restOwner_[v] = -1;
    voxelsChanged_ = true;
    restShapes_.erase(restShapes_.begin() + long(i));
    stats_.restShapes = int(restShapes_.size());
}

// A kept cell stays while any of its grid voxels is still solid, static and owned by the piece;
// its damage follows the first of those.
void Simulation::sync_rest_shapes() {
    const size_t n = world_.count();
    if (restOwner_.size() != n) restOwner_.assign(n, -1);
    for (size_t i = 0; i < restShapes_.size();) {
        RestShape& rs = restShapes_[i];
        std::vector<uint32_t> now(rs.body.cells.size(), 0u);
        size_t alive = 0;
        for (auto it = rs.map.begin(); it != rs.map.end();) {
            const size_t v = it->first;
            const int32_t l = it->second;
            if (restOwner_[v] != rs.body.id || !world_.mat[v] || world_.chunk[v] >= 0) {
                if (restOwner_[v] == rs.body.id) restOwner_[v] = -1;
                it = rs.map.erase(it);
                voxelsChanged_ = true;
                continue;
            }
            if (!now[size_t(l)]) {
                const uint32_t d = uint32_t(std::clamp(world_.damage[v], 0.f, 1.f) * 255.f + 0.5f);
                now[size_t(l)] = (rs.body.cells[size_t(l)] & 0xffu) | (d << 8);
            }
            ++alive;
            ++it;
        }
        if (alive == 0) {
            restShapes_.erase(restShapes_.begin() + long(i));
            continue;
        }
        for (size_t k = 0; k < now.size(); ++k)
            if (now[k] != rs.body.cells[k]) {
                rs.body.cells.swap(now);
                rs.dirty = true;
                break;
            }
        ++i;
    }
    stats_.restShapes = int(restShapes_.size());
}

// A kept piece whose remaining voxels have all come loose together, in this one piece c, continues
// as the rigid piece it was (same id, shape and pose); its voxels leave the grid and c.
void Simulation::restore_rest_shapes(Chunk& c, std::vector<Chunk>& out) {
    if (restShapes_.empty() || restOwner_.size() != world_.count()) return;
    std::vector<int32_t> ids;
    for (size_t v : c.voxels)
        if (restOwner_[v] >= 0) ids.push_back(restOwner_[v]);
    if (ids.empty()) return;
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    std::vector<uint8_t> take(world_.count(), 0);  // sparse use: cleared below
    std::vector<size_t> taken;
    for (int32_t id : ids) {
        size_t si = restShapes_.size();
        for (size_t i = 0; i < restShapes_.size(); ++i)
            if (restShapes_[i].body.id == id) { si = i; break; }
        if (si == restShapes_.size()) continue;
        RestShape& rs = restShapes_[si];
        bool whole = true;
        for (const auto& [v, l] : rs.map)
            if (restOwner_[v] == id && world_.mat[v] && world_.chunk[v] != c.id) { whole = false; break; }
        if (!whole) continue;
        std::vector<int32_t> list;
        for (size_t k = 0; k < rs.body.cells.size(); ++k)
            if (rs.body.cells[k] & 0xffu) list.push_back(int32_t(k));
        Chunk p;
        if (list.empty() || !build_part(rs.body, list, p)) continue;
        p.id = id;
        for (const auto& [v, l] : rs.map) {
            if (restOwner_[v] != id || !world_.mat[v]) continue;
            take[v] = 1;
            taken.push_back(v);
            world_.mat[v] = MAT_AIR;
            world_.damage[v] = 0;
            world_.chunk[v] = -1;
            if (rubble_.size() == world_.count()) rubble_[v] = 0;
            restOwner_[v] = -1;
        }
        restShapes_.erase(restShapes_.begin() + long(si));
        out.push_back(std::move(p));
        ++stats_.restShapesRestored;
        voxelsChanged_ = true;
    }
    if (!taken.empty())
        c.voxels.erase(std::remove_if(c.voxels.begin(), c.voxels.end(), [&](size_t v) { return take[v] != 0; }), c.voxels.end());
    stats_.restShapes = int(restShapes_.size());
}

void Simulation::update_chunks(double dt) {
    const float h = kVoxelSize;
    std::vector<std::vector<size_t>> landedStraight;  // voxels of straight pieces that landed (stats)
    for (size_t ci = 0; ci < chunks_.size();) {
        Chunk& c = chunks_[ci];
        if (c.rigid) {
            // Without the debris thread, rigid pieces step here; landings go in via apply_debris_events.
            if (!debrisRunning_ && !c.landed) {
                const auto t = Clock::now();
                if (advance_rigid(c, dt)) c.landed = true;
                debrisMs_ += ms_since(t);
            }
            ++ci;
            continue;
        }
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
            for (size_t v : c.voxels)
                if (world_.mat[v]) {
                    world_.chunk[v] = -1;
                    if (rubble_.size() == world_.count()) rubble_[v] = 1;
                }
            // #27a: a hard landing cracks it; its failed voxels go after this loop (fragments).
            if (tuning_.crackOnLanding) {
                double mass = 0;
                for (size_t v : c.voxels) mass += material(world_.mat[v]).density * double(kVoxelSize) * kVoxelSize * kVoxelSize;
                crack_on_landing(c, 0.5 * mass * double(c.vy) * c.vy);
            }
            if (int(c.voxels.size()) < tuning_.smallDebrisVoxels) pendingLanded_ += int(c.voxels.size());
            else topologyDirty_ = true;
            voxelsChanged_ = true;
            landedStraight.push_back(std::move(c.voxels));
            chunks_.erase(chunks_.begin() + long(ci));
        } else {
            ++ci;
        }
    }
    for (Chunk& p : crackParts_) chunks_.push_back(std::move(p));  // split off without the debris thread
    crackParts_.clear();
    if (!crackWorldFails_.empty()) {
        // A few of a crack's failed voxels fly off as fragments, the rest vanish (as in check_stress).
        const size_t stride = std::max<size_t>(1, crackWorldFails_.size() / size_t(std::max(1, tuning_.fragmentsPerWave)));
        for (size_t i = 0; i < crackWorldFails_.size(); ++i) {
            const size_t v = crackWorldFails_[i];
            if (!world_.mat[v]) continue;
            if (!(i % stride == 0 && spawn_fragment(v))) fail_voxel(v);
        }
        crackWorldFails_.clear();
    }
    for (const auto& vox : landedStraight) largest_parts(vox);
}

// Landed-piece stats of a piece that fell straight: its face-connected parts after cracking.
void Simulation::largest_parts(const std::vector<size_t>& voxels) {
    std::vector<size_t> list;
    for (size_t v : voxels)
        if (world_.mat[v]) list.push_back(v);
    std::sort(list.begin(), list.end());
    std::vector<uint8_t> seen(list.size(), 0);
    auto find = [&](size_t v) {
        auto it = std::lower_bound(list.begin(), list.end(), v);
        return (it != list.end() && *it == v) ? long(it - list.begin()) : -1L;
    };
    for (size_t s = 0; s < list.size(); ++s) {
        if (seen[s]) continue;
        seen[s] = 1;
        std::vector<size_t> stack{s};
        int size = 0;
        while (!stack.empty()) {
            const size_t i = stack.back();
            stack.pop_back();
            ++size;
            int x, y, z;
            world_.coords(list[i], x, y, z);
            const int nb[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
            for (auto& d : nb) {
                if (!world_.inside(x + d[0], y + d[1], z + d[2])) continue;
                const long j = find(world_.index(x + d[0], y + d[1], z + d[2]));
                if (j < 0 || seen[size_t(j)]) continue;
                seen[size_t(j)] = 1;
                stack.push_back(size_t(j));
            }
        }
        if (size >= 2) {
            ++stats_.landedPieces;
            stats_.largestLanded = std::max(stats_.largestLanded, size);
        }
    }
}

void Simulation::rebuild_topology() {
    const auto tb = Clock::now();
    topologyDirty_ = false;
    stiffnessDirty_ = false;
    hitDamagePending_ = false;  // the build reads the current damage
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
    if (tuning_.overhangReach > 0) release_overhangs(grounded);  // #24: cut-loose overhangs fall below
    // Every other static solid piece starts falling as one block.
    std::vector<uint8_t> seen = grounded;
    size_t solid = 0;
    for (size_t v = 0; v < n; ++v) solid += world_.mat[v] ? 1 : 0;
    for (size_t v = 0; v < n; ++v) {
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
        if (trackLost_) for (size_t u : c.voxels) lost_[u] = 1;
        std::vector<Chunk> groups;
        if (tuning_.keepRestShape && !restShapes_.empty()) {
            // #34: kept pieces that came loose as a whole continue as they were; the rest of c
            // (other rubble, structure) may now be in separate parts.
            std::vector<Chunk> restored;
            const size_t before = c.voxels.size();
            restore_rest_shapes(c, restored);
            for (Chunk& p : restored) {
                ++stats_.piecesCutOff;
                chunks_.push_back(std::move(p));
            }
            if (c.voxels.size() != before && !c.voxels.empty()) {
                std::vector<uint8_t> in(n, 0);
                for (size_t u : c.voxels) in[u] = 1;
                bool firstGroup = true;
                for (size_t s0 : c.voxels) {
                    if (in[s0] != 1) continue;
                    Chunk g;
                    g.id = firstGroup ? c.id : nextChunkId_++;
                    firstGroup = false;
                    in[s0] = 2;
                    std::vector<size_t> st{s0};
                    while (!st.empty()) {
                        const size_t u = st.back();
                        st.pop_back();
                        g.voxels.push_back(u);
                        world_.chunk[u] = g.id;
                        int x, y, z;
                        world_.coords(u, x, y, z);
                        const int nb[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
                        for (auto& d : nb) {
                            const int a = x + d[0], b = y + d[1], e = z + d[2];
                            if (!world_.inside(a, b, e)) continue;
                            const size_t w = world_.index(a, b, e);
                            if (in[w] == 1) { in[w] = 2; st.push_back(w); }
                        }
                    }
                    groups.push_back(std::move(g));
                }
            } else if (!c.voxels.empty()) {
                groups.push_back(std::move(c));
            }
        } else {
            groups.push_back(std::move(c));
        }
        for (Chunk& g : groups) {
            std::vector<Chunk> parts;
            if (tuning_.checkCutPieces) check_cut_piece(g, parts);  // may fail voxels and split the piece
            if (!g.voxels.empty()) parts.insert(parts.begin(), std::move(g));
            for (Chunk& p : parts) {
                ++stats_.piecesCutOff;
                stats_.largestCutOff = std::max(stats_.largestCutOff, int(p.voxels.size()));
                make_rigid(p);
                chunks_.push_back(std::move(p));
            }
        }
        voxelsChanged_ = true;
    }
    stats_.solidVoxels = solid;
    stats_.bfsMsTotal += ms_since(tb);
    const auto tdiff = Clock::now();
    if (tuning_.weakLinkCheck) {
        const auto tw = Clock::now();
        WeakLinkResult wl;
        find_weak_links(world_, grounded, wl);
        stats_.weakLinkMs += ms_since(tw);
        stats_.lastFlowRatio = wl.flowRatio;
        if (!wl.fail.empty()) {
            for (uint32_t v : wl.fail) fail_voxel(v);
            stats_.weakLinkFails += int(wl.fail.size());
            dirtyAll_ = true;
            rebuild_topology();  // the cut-off part becomes debris; fewer voxels each time, so it ends
            return;
        }
    }
    // Local re-solve: if little changed since the mesh was built, solve only around the change.
    std::vector<uint8_t> window;
    bool useWindow = false;
    size_t changed = 0;
    if ((tuning_.localSolve || tuning_.skipUnchanged || tuning_.gateEdits) && !dirtyAll_ && !fem_.empty() && prevGrounded_.size() == n &&
        prevDamage_.size() == n) {
        size_t groundedCount = 0;
        int lo[3] = {1 << 30, 1 << 30, 1 << 30}, hi[3] = {-1, -1, -1};
        std::vector<uint8_t> mark(n, 0);
        for (size_t v = 0; v < n; ++v) {
            groundedCount += grounded[v];
            if (grounded[v] != prevGrounded_[v] || (grounded[v] && world_.damage[v] != prevDamage_[v])) {
                mark[v] = 1;
                ++changed;
                int p[3];
                world_.coords(v, p[0], p[1], p[2]);
                for (int a = 0; a < 3; ++a) { lo[a] = std::min(lo[a], p[a]); hi[a] = std::max(hi[a], p[a]); }
            }
        }
        if (changed == 0 && tuning_.skipUnchanged) {
            // Nothing in the mesh differs (a piece landed on nothing that matters, a hit missed
            // the structure): the solution stands, no rebuild.
            ++stats_.skippedRebuilds;
            stats_.buildMsTotal += ms_since(tb);
            return;
        }
        if (tuning_.gateEdits && changed > 0 && gateSkipsInRow_ < tuning_.gateMaxSkips && util_.size() == n) {
            // Did the changed voxels carry any load, and is anything near them close to failing?
            float maxChanged = 0, maxNear = 0;
            int blo[3], bhi[3];
            const int dims[3] = {world_.nx, world_.ny, world_.nz};
            for (int a = 0; a < 3; ++a) { blo[a] = std::max(0, lo[a] - tuning_.gateRadius); bhi[a] = std::min(dims[a] - 1, hi[a] + tuning_.gateRadius); }
            for (int z = blo[2]; z <= bhi[2]; ++z)
                for (int y = blo[1]; y <= bhi[1]; ++y)
                    for (int x = blo[0]; x <= bhi[0]; ++x) {
                        const size_t v = world_.index(x, y, z);
                        // A voxel that joined the structure (a landed piece) adds load: never gated.
                        if (mark[v]) maxChanged = std::max(maxChanged, (grounded[v] && !prevGrounded_[v]) ? 1.f : util_[v]);
                        else if (grounded[v]) maxNear = std::max(maxNear, util_[v]);
                    }
            if (maxChanged < tuning_.gateUtil && maxNear < tuning_.gateNearUtil) {
                ++stats_.gateSkips;
                ++gateSkipsInRow_;
                stats_.buildMsTotal += ms_since(tb);
                return;  // prevGrounded_ and prevDamage_ stay as the mesh was built, so changes keep adding up
            }
        }
        gateSkipsInRow_ = 0;
        const double cap = tuning_.windowMaxFraction * double(groundedCount);
        if (tuning_.localSolve && changed > 0 && double(changed) <= cap && windowedRuns_ < tuning_.maxWindowedRuns &&
            double(changedSinceFull_ + changed) <= tuning_.driftLimit * double(groundedCount)) {
            // Grow the changed voxels by windowRadius along each axis in turn (a box around each).
            const int R = tuning_.windowRadius;
            const int dims[3] = {world_.nx, world_.ny, world_.nz};
            int blo[3], bhi[3];
            for (int a = 0; a < 3; ++a) { blo[a] = std::max(0, lo[a] - R); bhi[a] = std::min(dims[a] - 1, hi[a] + R); }
            std::vector<uint8_t> tmp(n, 0);
            for (int ax = 0; ax < 3; ++ax) {
                const int a1 = (ax + 1) % 3, a2 = (ax + 2) % 3;
                const long stride = ax == 0 ? 1 : ax == 1 ? world_.nx : long(world_.nx) * world_.ny;
                int c[3];
                for (c[a1] = blo[a1]; c[a1] <= bhi[a1]; ++c[a1])
                    for (c[a2] = blo[a2]; c[a2] <= bhi[a2]; ++c[a2]) {
                        c[ax] = blo[ax];
                        const size_t start = world_.index(c[0], c[1], c[2]);
                        const int len = bhi[ax] - blo[ax] + 1;
                        int dist = 1 << 20;
                        for (int k = 0; k < len; ++k) {  // forward
                            const size_t v = size_t(long(start) + k * stride);
                            dist = mark[v] ? 0 : dist + 1;
                            if (dist <= R) tmp[v] = 1;
                        }
                        dist = 1 << 20;
                        for (int k = len - 1; k >= 0; --k) {  // backward
                            const size_t v = size_t(long(start) + k * stride);
                            dist = mark[v] ? 0 : dist + 1;
                            if (dist <= R) tmp[v] = 1;
                        }
                    }
                mark.swap(tmp);
                std::fill(tmp.begin(), tmp.end(), 0);
            }
            size_t windowCount = 0;
            for (size_t v = 0; v < n; ++v) {
                mark[v] = mark[v] && grounded[v];
                windowCount += mark[v];
            }
            if (windowCount > 0 && double(windowCount) <= cap) {
                window.swap(mark);
                useWindow = true;
                stats_.windowElements = windowCount;
            }
        }
    }
    stats_.diffMsTotal += ms_since(tdiff);
    const auto tfb = Clock::now();
    WorldUnlock unlockedBuild(*this);  // the mesh build only reads the world
    if (useWindow) {
        fem_.build(world_, grounded, &pool_, &window);
        changedSinceFull_ += changed;
        ++windowedRuns_;
        ++stats_.windowedRebuilds;
    } else {
        fem_.build(world_, grounded, &pool_);
        changedSinceFull_ = 0;
        windowedRuns_ = 0;
    }
    stats_.femBuildMsTotal += ms_since(tfb);
    const auto trs = Clock::now();
    prevGrounded_ = grounded;
    prevDamage_ = world_.damage;
    dirtyAll_ = false;
    fem_.restart(pool_);
    begin_solve();
    stats_.restartMsTotal += ms_since(trs);
    stats_.buildMsTotal += ms_since(tb);
    ++stats_.rebuilds;
}

// STATUS #24, #32: unsupported overhangs fall first. Marks which grounded voxels are held up:
//  anchored = a column of grounded solid straight down to the bottom layer (or landed rubble);
//             a voxel in a row (x or z) with anchored voxels on both sides in the same solid run
//             (a span: left to the stress solve); a voxel resting on or hanging from an anchored one.
//  held     = anchored, or within overhangReach of an anchored voxel along its row, or resting on /
//             hanging from a held one. Only anchored voxels support others along rows, so overhangs
//             cannot chain. Repeated until nothing new is anchored (#32: roof held by beams or by a
//             span the other way, and strips beside holes, were cut loose when only wall columns
//             counted as support).
// Then grounded is redone from the bottom layer through held voxels only; what drops out falls.
void Simulation::release_overhangs(std::vector<uint8_t>& grounded) {
    const auto t0 = Clock::now();
    const int NX = world_.nx, NY = world_.ny, NZ = world_.nz;
    const size_t n = world_.count();
    if (rubble_.size() != n) rubble_.assign(n, 0);
    auto at = [&](int x, int y, int z) { return world_.index(x, y, z); };
    std::vector<uint8_t> anc(n, 0), held(n, 0);
    for (int y = 0; y < NY; ++y)
        for (int z = 0; z < NZ; ++z)
            for (int x = 0; x < NX; ++x) {
                const size_t v = at(x, y, z);
                if (grounded[v] && (y == 0 || rubble_[v] || anc[at(x, y - 1, z)])) anc[v] = held[v] = 1;
            }
    const int R = tuning_.overhangReach, INF = 1 << 29;
    std::vector<int> fwd(size_t(std::max(NX, NZ)));
    int it = 0;
    for (; it < tuning_.overhangMaxPasses; ++it) {
        size_t added = 0;
        for (int axis = 0; axis < 2; ++axis) {  // rows along x, then along z
            const int len = axis == 0 ? NX : NZ, other = axis == 0 ? NZ : NX;
            for (int y = 0; y < NY; ++y)
                for (int o = 0; o < other; ++o) {
                    auto cell = [&](int k) { return axis == 0 ? at(k, y, o) : at(o, y, k); };
                    int d = INF;
                    for (int k = 0; k < len; ++k) {
                        const size_t v = cell(k);
                        d = !grounded[v] ? INF : anc[v] ? 0 : (d >= INF ? INF : d + 1);
                        fwd[size_t(k)] = d;
                    }
                    d = INF;
                    for (int k = len - 1; k >= 0; --k) {
                        const size_t v = cell(k);
                        d = !grounded[v] ? INF : anc[v] ? 0 : (d >= INF ? INF : d + 1);
                        if (!grounded[v] || anc[v]) continue;
                        const int f = fwd[size_t(k)];
                        if (f < INF && d < INF) {  // a span: anchored on both sides
                            anc[v] = held[v] = 1;
                            ++added;
                        } else if (std::min(f, d) <= R) {
                            held[v] = 1;
                        }
                    }
                }
        }
        for (int y = 1; y < NY; ++y)  // resting on an anchored / held voxel
            for (int z = 0; z < NZ; ++z)
                for (int x = 0; x < NX; ++x) {
                    const size_t v = at(x, y, z), b = at(x, y - 1, z);
                    if (!grounded[v]) continue;
                    if (!anc[v] && anc[b]) { anc[v] = held[v] = 1; ++added; }
                    else if (!held[v] && held[b]) held[v] = 1;
                }
        for (int y = NY - 2; y >= 0; --y)  // hanging from one
            for (int z = 0; z < NZ; ++z)
                for (int x = 0; x < NX; ++x) {
                    const size_t v = at(x, y, z), a = at(x, y + 1, z);
                    if (!grounded[v]) continue;
                    if (!anc[v] && anc[a]) { anc[v] = held[v] = 1; ++added; }
                    else if (!held[v] && held[a]) held[v] = 1;
                }
        if (added == 0) break;
    }
    stats_.overhangMaxPasses = std::max(stats_.overhangMaxPasses, it + 1);
    size_t dropped = 0;
    for (size_t v = 0; v < n; ++v) dropped += (grounded[v] && !held[v]) ? 1 : 0;
    if (dropped > 0) {
        // Grounded again, from the bottom layer through held voxels only.
        std::vector<uint8_t> g(n, 0);
        std::deque<size_t> q;
        for (int z = 0; z < NZ; ++z)
            for (int x = 0; x < NX; ++x) {
                const size_t v = at(x, 0, z);
                if (grounded[v] && held[v]) { g[v] = 1; q.push_back(v); }
            }
        while (!q.empty()) {
            const size_t v = q.front();
            q.pop_front();
            int x, y, z;
            world_.coords(v, x, y, z);
            const int nb[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
            for (auto& dd : nb) {
                const int a = x + dd[0], b = y + dd[1], c = z + dd[2];
                if (!world_.inside(a, b, c)) continue;
                const size_t u = at(a, b, c);
                if (g[u] || !grounded[u] || !held[u]) continue;
                g[u] = 1;
                q.push_back(u);
            }
        }
        size_t lost = 0;
        for (size_t v = 0; v < n; ++v) lost += (grounded[v] && !g[v]) ? 1 : 0;
        if (lost > 0) {
            stats_.overhangReleased += int(lost);
            ++stats_.overhangReleases;
            grounded.swap(g);
        }
    }
    stats_.overhangMs += ms_since(t0);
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
    // A voxel fails when the load it carries exceeds its strength (docs/design.md §5.2). All
    // overloaded voxels fail together, then the structure is solved
    // again so their load moves to the neighbours, which may fail in the next wave.
    const auto tsc = Clock::now();
    ++stats_.stressChecks;
    stressChecked_ = true;
    {
        WorldUnlock unlocked(*this);
        fem_.compute_stress(world_, elemStress_, pool_);
    }
    prevUtil_.swap(util_);
    if (prevUtil_.size() != world_.count()) prevUtil_.assign(world_.count(), 0.f);
    int over = 0;
    float maxU = 0;
    if (fem_.windowed() && prevGrounded_.size() == world_.count()) {
        // Only the window was solved: everything else keeps its stress from the last check
        // (zeroed once it is no longer part of the grounded structure).
        util_ = prevUtil_;
        for (size_t v = 0; v < util_.size(); ++v)
            if (!prevGrounded_[v]) util_[v] = s1_[v] = s3_[v] = 0.f;
        for (size_t e = 0; e < elemStress_.size(); ++e) {
            const auto& s = elemStress_[e];
            const size_t v = size_t(fem_.element_voxel(e));
            util_[v] = s.utilization;
            s1_[v] = s.s1;
            s3_[v] = s.s3;
        }
        for (size_t v = 0; v < util_.size(); ++v)
            if (prevGrounded_[v]) {
                maxU = std::max(maxU, util_[v]);
                if (util_[v] >= 1.f) ++over;
            }
    } else {
        util_.assign(world_.count(), 0.f);
        std::fill(s1_.begin(), s1_.end(), 0.f);
        std::fill(s3_.begin(), s3_.end(), 0.f);
        for (size_t e = 0; e < elemStress_.size(); ++e) {
            const auto& s = elemStress_[e];
            const size_t v = size_t(fem_.element_voxel(e));
            util_[v] = s.utilization;
            s1_[v] = s.s1;
            s3_[v] = s.s3;
            maxU = std::max(maxU, s.utilization);
            if (s.utilization >= 1.f) ++over;
        }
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
    std::vector<size_t> failing;
    for (size_t e = 0; e < elemStress_.size(); ++e) {
        const size_t v = size_t(fem_.element_voxel(e));
        const float u = elemStress_[e].utilization;
        const float ue = u + extra * std::max(0.f, u - prevUtil_[v]);
        if (ue >= 1.f) failing.push_back(v);
    }
    // A few of the failed voxels (spread evenly over the wave) fly off as fragments, the rest vanish.
    const size_t stride = std::max<size_t>(1, failing.size() / size_t(std::max(1, tuning_.fragmentsPerWave)));
    if (tuning_.spreadSeconds <= 0) {
        for (size_t i = 0; i < failing.size(); ++i)
            if (!(i % stride == 0 && spawn_fragment(failing[i]))) fail_voxel(failing[i]);
    } else if (!failing.empty()) {
        // Most overloaded first; released a slice per tick by release_failures().
        std::vector<std::pair<float, size_t>> byLoad;
        byLoad.reserve(failing.size());
        for (size_t v : failing) byLoad.emplace_back(-util_[v], v);
        std::sort(byLoad.begin(), byLoad.end());
        failQueue_.clear();
        for (auto& pr : byLoad) failQueue_.push_back(pr.second);
        failHead_ = 0;
        failTotal_ = failQueue_.size();
        failStride_ = stride;
        shockPending_ = true;
    }
    lastWave_ = failing.size();
    stats_.stressMsTotal += ms_since(tsc);
}

void Simulation::publish_debris() {
    std::lock_guard lk(pubMu_);
    pub_.debris.clear();
    pub_.debrisTime = std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
    for (Chunk& c : chunks_) {
        if (!c.rigid) continue;
        if (c.cellsDirty || !c.shared) {
            c.shared = std::make_shared<const std::vector<uint32_t>>(c.cells);
            c.cellsDirty = false;
        }
        DebrisPose d;
        d.id = c.id;
        const double h = kVoxelSize;
        d.pos[0] = float(c.pos.x / h); d.pos[1] = float(c.pos.y / h); d.pos[2] = float(c.pos.z / h);
        d.quat[0] = float(c.q.w); d.quat[1] = float(c.q.x); d.quat[2] = float(c.q.y); d.quat[3] = float(c.q.z);
        d.com[0] = float(c.com.x / h); d.com[1] = float(c.com.y / h); d.com[2] = float(c.com.z / h);
        d.vel[0] = float(c.v.x / h); d.vel[1] = float(c.v.y / h); d.vel[2] = float(c.v.z / h);
        d.angVel[0] = float(c.w.x); d.angVel[1] = float(c.w.y); d.angVel[2] = float(c.w.z);
        d.resting = c.restTime > 0;
        d.dim[0] = c.dim[0]; d.dim[1] = c.dim[1]; d.dim[2] = c.dim[2];
        d.cells = c.shared;
        pub_.debris.push_back(std::move(d));
    }
    // #34: rested pieces, drawn as they lay (after the moving ones: the renderer drops the tail).
    for (RestShape& rs : restShapes_) {
        Chunk& c = rs.body;
        if (rs.dirty || !c.shared) {
            c.shared = std::make_shared<const std::vector<uint32_t>>(c.cells);
            rs.dirty = false;
        }
        DebrisPose d;
        d.id = c.id;
        const double h = kVoxelSize;
        d.pos[0] = float(c.pos.x / h); d.pos[1] = float(c.pos.y / h); d.pos[2] = float(c.pos.z / h);
        d.quat[0] = float(c.q.w); d.quat[1] = float(c.q.x); d.quat[2] = float(c.q.y); d.quat[3] = float(c.q.z);
        d.com[0] = float(c.com.x / h); d.com[1] = float(c.com.y / h); d.com[2] = float(c.com.z / h);
        d.resting = true;
        d.dim[0] = c.dim[0]; d.dim[1] = c.dim[1]; d.dim[2] = c.dim[2];
        d.cells = c.shared;
        pub_.debris.push_back(std::move(d));
    }
    ++pub_.version;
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
    const bool hidden = restOwner_.size() == n;
    for (size_t v = 0; v < n; ++v) {
        const uint32_t m = world_.mat[v];
        const uint32_t d = uint32_t(std::clamp(world_.damage[v], 0.f, 1.f) * 255.f + 0.5f);
        const uint32_t u = m ? uint32_t(std::clamp(util_[v], 0.f, 2.f) * 127.5f + 0.5f) : 0;
        uint32_t f = world_.chunk[v] >= 0 ? kFlagFalling : 0;
        if (m && f == 0 && hidden && restOwner_[v] >= 0) f = kFlagHidden;  // #34: drawn by its rest shape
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
