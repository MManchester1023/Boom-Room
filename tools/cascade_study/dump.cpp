// Cascade study: for random damage to the M1 room, dump the first-solve load field and which
// voxels in the end failed or were cut off. Usage: dump outdir firstSeed count
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <string>

#include "core/thread_pool.h"
#include "game/materials.h"
#include "game/scenes.h"
#include "sim/material.h"
#include "sim/simulation.h"

using Clock = std::chrono::steady_clock;
static double ms_since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

int main(int argc, char** argv) {
    register_game_materials();
    const std::string dir = argv[1];
    const int seed0 = std::atoi(argv[2]), count = std::atoi(argv[3]);
    ThreadPool pool(0);
    std::FILE* meta = std::fopen((dir + "/meta.csv").c_str(), "a");
    for (int s = seed0; s < seed0 + count; ++s) {
        std::mt19937 rng(unsigned(s) * 7919u + 13u);
        auto U = [&](double a, double b) { return a + (b - a) * std::uniform_real_distribution<double>(0, 1)(rng); };
        auto make = [&](std::unique_ptr<Simulation>& simp) {
        rng.seed(unsigned(s) * 7919u + 13u);
        simp = std::make_unique<Simulation>(128, 64, 128);
        Simulation& sim = *simp;
        build_m1_room(sim.world());
        sim.structure_changed();
        sim.tuning().tickBudgetMs = 1e9;
        sim.tuning().rotatingDebris = false;
        sim.tuning().impactAbsorbed = 0.f;
        sim.step(0.0);
        sim.step(0.0);
        World& w = sim.world();
        // Random damage: 1-4 edits; spheres (remove or weaken) and slabs (cut through a wall).
        const int edits = 1 + int(U(0, 4));
        for (int k = 0; k < edits; ++k) {
            const double kind = U(0, 1);
            if (kind < 0.5) {
                // cut a span out of one of the four walls (2 voxels thick): random length and height
                const int wallSide = int(U(0, 3.999));
                const bool full = U(0, 1) < 0.25;
                const int len0 = full ? 22 : int(U(22, 70)), len1 = full ? 101 : len0 + int(U(15, 80)), y0 = full ? 2 : int(U(2, 10)), y1 = full ? 31 : y0 + int(U(8, 28));
                for (int a = len0; a <= std::min(len1, 101); ++a)
                    for (int y = y0; y <= std::min(y1, 33); ++y)
                        for (int t = 0; t < 2; ++t) {
                            const int x = wallSide == 0 ? 20 + t : wallSide == 1 ? 102 + t : a;
                            const int z = wallSide == 2 ? 20 + t : wallSide == 3 ? 102 + t : a;
                            if (w.inside(x, y, z)) w.mat[w.index(x, y, z)] = MAT_AIR;
                        }
            } else if (kind < 0.8) {
                const double cx = U(10, 118), cy = U(2, 40), cz = U(10, 118), r = U(3, 20);
                const double remove = U(0, 1) < 0.6 ? 1.0 : 0.0, amount = U(0.3, 0.95);
                for (int z = int(cz - r); z <= int(cz + r); ++z)
                    for (int y = int(cy - r); y <= int(cy + r); ++y)
                        for (int x = int(cx - r); x <= int(cx + r); ++x) {
                            if (!w.inside(x, y, z) || y < 1) continue;
                            const double d = std::sqrt((x - cx) * (x - cx) + (y - cy) * (y - cy) + (z - cz) * (z - cz));
                            if (d > r) continue;
                            const size_t v = w.index(x, y, z);
                            if (!w.mat[v]) continue;
                            if (remove > 0.5) w.mat[v] = MAT_AIR;
                            else w.damage[v] = std::min(0.99f, w.damage[v] + float(amount * (1 - d / r)));
                        }
            } else {
                // axis-aligned slab: thin in one axis, wide in the others
                const int ax = int(U(0, 2.999));
                int lo[3] = {int(U(5, 100)), int(U(2, 30)), int(U(5, 100))}, hi[3];
                for (int a = 0; a < 3; ++a) hi[a] = lo[a] + int(U(2, 28));
                hi[ax] = lo[ax] + int(U(1, 4));
                for (int z = lo[2]; z <= hi[2]; ++z)
                    for (int y = lo[1]; y <= hi[1]; ++y)
                        for (int x = lo[0]; x <= hi[0]; ++x)
                            if (w.inside(x, y, z) && y >= 1) w.mat[w.index(x, y, z)] = MAT_AIR;
            }
        }
        };
        std::unique_ptr<Simulation> A, B;
        make(A);
        Simulation& sim = *A;
        World& w = sim.world();
        sim.structure_changed();
        const auto t0 = Clock::now();
        const int it0 = sim.solve();
        const double solveMs = ms_since(t0);
        std::vector<FemSolver::ElementStress> st;
        sim.fem().compute_stress(w, st, pool);
        const size_t n = w.count();
        std::vector<uint8_t> grounded(n, 0), mat(n), dmg(n);
        std::vector<float> util(n, 0.f);
        int over0 = 0;
        for (size_t e = 0; e < st.size(); ++e) {
            const size_t v = size_t(sim.fem().element_voxel(e));
            grounded[v] = 1;
            util[v] = st[e].utilization;
            over0 += st[e].utilization >= 1.f;
        }
        for (size_t v = 0; v < n; ++v) {
            mat[v] = w.mat[v];
            dmg[v] = uint8_t(std::min(255.f, w.damage[v] * 255.f));
        }
        const size_t groundedCount = st.size();
        make(B);
        Simulation& simB = *B;
        simB.track_lost(true);
        simB.structure_changed();
        const int rebuilds0 = simB.stats().rebuilds;
        const auto t1 = Clock::now();
        int quiet = 0, lastFailed = simB.stats().failedVoxels, lastRebuilds = rebuilds0;
        for (int i = 0; i < 900 && quiet < 90; ++i) {
            simB.step(1.0 / 30.0);
            const bool same = simB.stats().failedVoxels == lastFailed && simB.stats().rebuilds == lastRebuilds && simB.stats().fallingChunks == 0;
            quiet = same ? quiet + 1 : 0;
            lastFailed = simB.stats().failedVoxels;
            lastRebuilds = simB.stats().rebuilds;
        }
        const double cascadeMs = ms_since(t1);
        const auto& lost = simB.lost();
        size_t lostGrounded = 0;
        for (size_t v = 0; v < n; ++v) lostGrounded += (grounded[v] && lost[v]);
        char name[256];
        std::snprintf(name, sizeof name, "%s/s%04d.bin", dir.c_str(), s);
        std::FILE* f = std::fopen(name, "wb");
        const uint32_t hdr[4] = {uint32_t(w.nx), uint32_t(w.ny), uint32_t(w.nz), uint32_t(n)};
        std::fwrite(hdr, 4, 4, f);
        std::fwrite(grounded.data(), 1, n, f);
        std::fwrite(util.data(), 4, n, f);
        std::fwrite(mat.data(), 1, n, f);
        std::fwrite(dmg.data(), 1, n, f);
        std::fwrite(lost.data(), 1, n, f);
        std::fclose(f);
        std::fprintf(meta, "%d,%zu,%d,%d,%.0f,%d,%.0f,%zu,%d\n", s, groundedCount, over0, it0, solveMs,
                     simB.stats().rebuilds - rebuilds0, cascadeMs, lostGrounded, simB.stats().totalIterations);
        std::fflush(meta);
        std::printf("seed %d grounded %zu overloaded0 %d lost %zu waves %d cascade %.0f ms\n", s, groundedCount, over0,
                    lostGrounded, simB.stats().rebuilds - rebuilds0, cascadeMs);
        std::fflush(stdout);
    }
}
