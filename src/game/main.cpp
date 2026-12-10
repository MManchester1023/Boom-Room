// Boom Room: M1 destruction core.
// Interactive by default; `--selftest out.json` renders offscreen and writes numbers for the
// scripted checks (no window, no screenshots).
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_vulkan.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <random>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "game/camera.h"
#include "game/materials.h"
#include "game/scenes.h"
#include "render/debris_smooth.h"
#include "render/renderer.h"
#include "render/vk_context.h"
#include "sim/material.h"
#include "sim/simulation.h"

namespace {

constexpr int kNX = 128, kNY = 48, kNZ = 128;

struct UiState {
    int mode = 0;           // 0 art, 1 lab
    int labView = 0;        // 0 load, 1 health, 2 material
    float brushRadius = 0.3f;   // m
    float brushStrength = 3.0f; // damage per second at the centre
};

void fill_view(Renderer::View& v, const Camera& cam, const UiState& ui, double time, const RayHit& hover) {
    cam.basis(v.fwd, v.right, v.up);
    for (int i = 0; i < 3; ++i) v.camPos[i] = cam.pos[i] / kVoxelSize;
    v.tanHalfFov = std::tan(cam.fovY * 0.5f);
    v.time = float(time);
    v.brushRadius = ui.brushRadius / kVoxelSize;
    v.mode = ui.mode;
    v.labView = ui.labView;
    v.hoverValid = hover.hit;
    v.hover[0] = hover.x; v.hover[1] = hover.y; v.hover[2] = hover.z;
}

void ray_dir(const Camera& cam, float ndcX, float ndcY, float aspect, float dir[3]) {
    float f[3], r[3], u[3];
    cam.basis(f, r, u);
    const float t = std::tan(cam.fovY * 0.5f);
    float len = 0;
    for (int i = 0; i < 3; ++i) {
        dir[i] = f[i] + ndcX * t * aspect * r[i] - ndcY * t * u[i];
        len += dir[i] * dir[i];
    }
    len = std::sqrt(len);
    for (int i = 0; i < 3; ++i) dir[i] /= len;
}

// Budgets from docs/design.md §13.2 (ms per frame).
void timing_row(const char* name, double ms, double budget) {
    const bool over = budget > 0 && ms > budget;
    if (over) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.35f, 0.35f, 1));
    if (budget > 0) ImGui::Text("%-18s %6.2f ms  (budget %.1f)", name, ms, budget);
    else ImGui::Text("%-18s %6.2f ms", name, ms);
    if (over) ImGui::PopStyleColor();
}

void draw_lab_panel(UiState& ui, Simulation& sim, const Simulation::Snapshot& snap, const RayHit& hover,
                    double frameMs, float gpuMs, const std::string& gpuName) {
    const auto& s = snap.stats;
    ImGui::SetNextWindowPos(ImVec2(10, 10), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(370, 0), ImGuiCond_FirstUseEver);
    ImGui::Begin("Lab");
    ImGui::RadioButton("Art", &ui.mode, 0);
    ImGui::SameLine();
    ImGui::RadioButton("Lab", &ui.mode, 1);
    ImGui::SameLine();
    ImGui::TextDisabled("(Tab)");
    if (ui.mode == 1) {
        ImGui::RadioButton("Load", &ui.labView, 0);
        ImGui::SameLine();
        ImGui::RadioButton("Health", &ui.labView, 1);
        ImGui::SameLine();
        ImGui::RadioButton("Material", &ui.labView, 2);
        if (ui.labView == 0) ImGui::TextWrapped("Load = stress / strength. Green low, yellow half, red at strength, magenta over (failing).");
        if (ui.labView == 1) ImGui::TextWrapped("Health: green intact, yellow half, red nearly failed.");
    }

    if (ImGui::CollapsingHeader("Frame time", ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::Text("%s", gpuName.c_str());
        timing_row("Frame", frameMs, 16.7);
        timing_row("Render (GPU)", gpuMs, 0);
        timing_row("Sim tick", s.tickMs, 4.0);
        timing_row("Load path solve", s.solveMs, 1.5);
    }
    if (ImGui::CollapsingHeader("Load paths", ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::Text("Voxels %zu   elements %zu   nodes %zu", s.solidVoxels, s.elements, s.nodes);
        if (s.gpuSolve) ImGui::Text("Solver: GPU (%s)", sim.gpu_name().c_str());
        else if (!sim.has_gpu()) ImGui::Text("Solver: %s", sim.gpu_name().c_str());  // "CPU (reason)"
        else if (s.elements > 0) ImGui::Text("Solver: CPU (mesh over the GPU limits)");
        else ImGui::Text("Solver: CPU");
        ImGui::Text("Solve: %s  residual %.1e", s.converged ? "converged" : "solving...", s.relativeResidual);
        ImGui::Text("Last solve: %d iterations, %.0f ms", s.lastSolveIterations, s.lastFullSolveMs);
        ImGui::Text("Max load %.0f%%   overstressed %d", s.maxUtilization * 100.f, s.overstressed);
        ImGui::Text("Failed voxels %d   falling pieces %d", s.failedVoxels, s.fallingChunks);
    }
    if (ImGui::CollapsingHeader("Hovered voxel", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (hover.hit && !snap.voxels.empty()) {
            const size_t i = size_t(hover.x) + size_t(kNX) * (size_t(hover.y) + size_t(kNY) * hover.z);
            const uint32_t v = snap.voxels[i];
            ImGui::Text("(%d, %d, %d)  %s%s", hover.x, hover.y, hover.z, material(uint8_t(v & 0xff)).name,
                        (v >> 24) & Simulation::kFlagFalling ? "  falling" : "");
            ImGui::Text("Health %.0f%%", 100.f * (1.f - float((v >> 8) & 0xff) / 255.f));
            if (i < snap.util.size()) {
                ImGui::Text("Load %.1f%% of strength", snap.util[i] * 100.f);
                ImGui::Text("Principal stress  %.3f / %.3f MPa", snap.s1[i] * 1e-6f, snap.s3[i] * 1e-6f);
            }
        } else {
            ImGui::TextDisabled("nothing under the cursor");
        }
    }
    if (ImGui::CollapsingHeader("Damage tool", ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::SliderFloat("Radius (m)", &ui.brushRadius, 0.05f, 1.0f, "%.2f");
        ImGui::SliderFloat("Strength (/s)", &ui.brushStrength, 0.5f, 20.f, "%.1f");
        if (ImGui::Button("Reset room (R)")) sim.reset_scene();
    }
    ImGui::Separator();
    ImGui::TextDisabled("RMB drag: look   WASD/QE: move   Shift: fast");
    ImGui::TextDisabled("LMB hold: damage   Tab: art/lab   1-3: lab view");
    ImGui::End();
}

// ---------------------------------------------------------------- self-test

struct ImageStats {
    double nonSky = 0, meanLuma = 0;
    double frac[8] = {};  // per-class fractions (meaning depends on the view)
};

ImageStats image_stats(const std::vector<uint8_t>& px, int view, int mode) {
    ImageStats st;
    const size_t n = px.size() / 4;
    size_t nonSky = 0;
    for (size_t i = 0; i < n; ++i) {
        const float r = px[i * 4] / 255.f, g = px[i * 4 + 1] / 255.f, b = px[i * 4 + 2] / 255.f;
        st.meanLuma += 0.2126 * r + 0.7152 * g + 0.0722 * b;
        const bool sky = mode == 1 ? (std::fabs(r - 0.08f) < 0.02f && std::fabs(g - 0.08f) < 0.02f && std::fabs(b - 0.09f) < 0.02f)
                                   : (std::fabs(r - g) < 0.02f && std::fabs(g - b) < 0.02f && r > 0.80f);
        if (sky) continue;
        ++nonSky;
        if (mode != 1) continue;
        // Classify by colour direction (shading only scales the colour in lab mode).
        const float s = r + g + b + 1e-6f;
        const float cr = r / s, cg = g / s, cb = b / s;
        auto near = [&](float a, float bb, float c) {
            const float t = a + bb + c;
            return std::fabs(cr - a / t) < 0.03f && std::fabs(cg - bb / t) < 0.03f && std::fabs(cb - c / t) < 0.03f;
        };
        if (view == 2) {
            if (near(0.60f, 0.60f, 0.60f) && r > 0.3f) st.frac[1]++;
            else if (near(0.30f, 0.30f, 0.45f)) st.frac[2]++;
            else if (near(0.65f, 0.45f, 0.20f)) st.frac[3]++;
            else if (near(0.40f, 0.80f, 0.75f)) st.frac[4]++;
        } else {
            // 0: green (low), 1: yellowish, 2: red, 3: magenta (over)
            if (near(0.85f, 0.10f, 0.85f)) st.frac[3]++;
            else if (cg > cr && cg > cb) st.frac[0]++;
            else if (cr > 0.45f && cg < 0.25f) st.frac[2]++;
            else st.frac[1]++;
        }
    }
    st.meanLuma /= double(n);
    st.nonSky = double(nonSky) / double(n);
    for (double& f : st.frac) f /= double(n);
    return st;
}

int run_selftest(const char* outPath, bool validation) {
    using Clock = std::chrono::steady_clock;
    VkContext ctx;
    ctx.init(nullptr, {validation, true});
    Renderer renderer;
    renderer.init(ctx, kNX, kNY, kNZ);

    Simulation sim(kNX, kNY, kNZ);
    build_m1_room(sim.world());
    sim.structure_changed();
    sim.tuning().tickBudgetMs = 1e9;  // solve fully each tick
    const auto t0 = Clock::now();
    sim.step(0.0);
    sim.step(0.0);
    const double solveMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    Simulation::Snapshot snap;
    sim.fetch(snap);
    const auto stInitial = snap.stats;

    FILE* f = std::fopen(outPath, "w");
    if (!f) return 2;
    std::fprintf(f, "{\n  \"gpu\": \"%s\",\n", ctx.gpuName.c_str());
    std::fprintf(f, "  \"solver\": \"%s\",\n", sim.gpu_name().c_str());
    std::fprintf(f, "  \"initial\": {\"solve_ms\": %.1f, \"iterations\": %d, \"elements\": %zu, \"max_util\": %.4f, \"overstressed\": %d, \"converged\": %s},\n",
                 solveMs, stInitial.lastSolveIterations, stInitial.elements, stInitial.maxUtilization, stInitial.overstressed,
                 stInitial.converged ? "true" : "false");

    Camera cam;
    UiState ui;
    RayHit none;
    struct Shot { const char* name; int mode, view; };
    const Shot shots[] = {{"art", 0, 0}, {"lab_load", 1, 0}, {"lab_health", 1, 1}, {"lab_material", 1, 2}};
    std::vector<uint8_t> px;
    auto shoot = [&](const char* name, int mode, int view, uint32_t w, uint32_t h, bool last) {
        ui.mode = mode;
        ui.labView = view;
        Renderer::View v;
        fill_view(v, cam, ui, 0.0, none);
        renderer.set_voxels(snap.voxels);
        renderer.render_offscreen(v, w, h, px);
        renderer.render_offscreen(v, w, h, px);  // second run for a warm timing
        ImageStats st = image_stats(px, view, mode);
        std::fprintf(f, "    \"%s\": {\"gpu_ms\": %.2f, \"non_sky\": %.3f, \"mean_luma\": %.3f, \"classes\": [%.4f, %.4f, %.4f, %.4f, %.4f]}%s\n",
                     name, renderer.gpu_ms(), st.nonSky, st.meanLuma, st.frac[0], st.frac[1], st.frac[2], st.frac[3], st.frac[4],
                     last ? "" : ",");
    };

    // Inside the room looking at the +z wall windows and the roof.
    cam.pos[0] = 6.2f; cam.pos[1] = 1.7f; cam.pos[2] = 3.0f; cam.yaw = 0.f; cam.pitch = 0.15f;
    std::fprintf(f, "  \"intact_1080p\": {\n");
    for (size_t i = 0; i < 4; ++i) shoot(shots[i].name, shots[i].mode, shots[i].view, 1920, 1080, i == 3);
    std::fprintf(f, "  },\n");

    {
        // Rotating-debris drawing (STATUS #11): empty world (ground and sky only), a 6x2x2 concrete
        // piece floating in open air. Compare each render pixel by pixel with the empty baseline.
        Camera dcam;
        dcam.pos[0] = 9.0f; dcam.pos[1] = 0.9f; dcam.pos[2] = 4.5f;  // metres, outside the room
        dcam.yaw = 0.f; dcam.pitch = -0.25f;
        UiState dui;
        dui.mode = 0;
        Renderer::View dv;
        fill_view(dv, dcam, dui, 0.0, none);
        const uint32_t dw = 640, dh = 360;
        renderer.set_debris({});
        renderer.set_voxels(std::vector<uint32_t>(size_t(kNX) * kNY * kNZ, 0u));
        std::vector<uint8_t> base, pxU, pxR;
        renderer.render_offscreen(dv, dw, dh, base);
        const double baseline = image_stats(base, 0, 0).nonSky;

        DebrisPose dp;
        dp.id = 1;
        dp.pos[0] = 90.f; dp.pos[1] = 5.f; dp.pos[2] = 60.f;  // centre of mass, voxel units (bottom ~4 above ground)
        dp.com[0] = 3.f; dp.com[1] = 1.f; dp.com[2] = 1.f;
        dp.dim[0] = 6; dp.dim[1] = 2; dp.dim[2] = 2;
        dp.cells = std::make_shared<const std::vector<uint32_t>>(size_t(6 * 2 * 2), uint32_t(MAT_CONCRETE));
        renderer.set_debris({dp});
        renderer.render_offscreen(dv, dw, dh, pxU);

        // 90 degrees about the vertical axis, then 45 degrees about z (applied first, in the world frame).
        const double h90 = 0.78539816339744831, h45 = 0.39269908169872414;  // half angles
        const double qy[4] = {std::cos(h90), 0, std::sin(h90), 0}, qz[4] = {std::cos(h45), 0, 0, std::sin(h45)};
        // q = qy * qz
        dp.quat[0] = float(qy[0] * qz[0] - qy[1] * qz[1] - qy[2] * qz[2] - qy[3] * qz[3]);
        dp.quat[1] = float(qy[0] * qz[1] + qy[1] * qz[0] + qy[2] * qz[3] - qy[3] * qz[2]);
        dp.quat[2] = float(qy[0] * qz[2] - qy[1] * qz[3] + qy[2] * qz[0] + qy[3] * qz[1]);
        dp.quat[3] = float(qy[0] * qz[3] + qy[1] * qz[2] - qy[2] * qz[1] + qy[3] * qz[0]);
        renderer.set_debris({dp});
        renderer.render_offscreen(dv, dw, dh, pxR);

        const size_t np = size_t(dw) * dh;
        std::vector<uint8_t> chU(np, 0), chR(np, 0);
        double cuX = 0, cuY = 0, crX = 0, crY = 0;
        size_t nU = 0, nR = 0, nDiff = 0, nEither = 0;
        auto differs = [&](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, size_t i) {
            for (int c = 0; c < 4; ++c)
                if (a[i * 4 + c] != b[i * 4 + c]) return true;
            return false;
        };
        for (size_t i = 0; i < np; ++i) {
            const double x = (double(i % dw) + 0.5) / dw, y = (double(i / dw) + 0.5) / dh;
            if (differs(pxU, base, i)) { chU[i] = 1; ++nU; cuX += x; cuY += y; }
            if (differs(pxR, base, i)) { chR[i] = 1; ++nR; crX += x; crY += y; }
            if (chU[i] || chR[i]) { ++nEither; if (chU[i] != chR[i]) ++nDiff; }
        }
        const double upFrac = double(nU) / double(np), roFrac = double(nR) / double(np);
        if (nU) { cuX /= nU; cuY /= nU; }
        if (nR) { crX /= nR; crY /= nR; }
        const bool inside = nU && nR && cuX >= 0 && cuX <= 1 && cuY >= 0 && cuY <= 1 && crX >= 0 && crX <= 1 && crY >= 0 && crY <= 1;
        const bool pass = upFrac > 0.002 && roFrac > 0.002 && nEither && double(nDiff) >= 0.01 * double(nEither) && inside;
        std::fprintf(f, "  \"debris_render\": {\"baseline_non_sky\": %.4f, \"upright_changed_fraction\": %.5f, \"rotated_changed_fraction\": %.5f, "
                        "\"upright_centroid_x\": %.4f, \"upright_centroid_y\": %.4f, \"rotated_centroid_x\": %.4f, \"rotated_centroid_y\": %.4f, "
                        "\"mask_diff_fraction\": %.4f, \"debris_pass\": %s},\n",
                     baseline, upFrac, roFrac, cuX, cuY, crX, crY, nEither ? double(nDiff) / double(nEither) : 0.0, pass ? "true" : "false");
        renderer.set_debris({});

        // Hidden voxels (STATUS #34): a 4x4x4 concrete block where the piece was must show when
        // plain and render exactly like the empty world when every voxel carries the hidden flag.
        std::vector<uint32_t> block(size_t(kNX) * kNY * kNZ, 0u);
        auto fill_block = [&](uint32_t word) {
            for (int z = 58; z < 62; ++z)
                for (int y = 3; y < 7; ++y)
                    for (int x = 88; x < 92; ++x) block[size_t(x) + size_t(kNX) * (size_t(y) + size_t(kNY) * z)] = word;
        };
        std::vector<uint8_t> pxV, pxH;
        fill_block(uint32_t(MAT_CONCRETE));
        renderer.set_voxels(block);
        renderer.render_offscreen(dv, dw, dh, pxV);
        fill_block(uint32_t(MAT_CONCRETE) | (Simulation::kFlagHidden << 24));
        renderer.set_voxels(block);
        renderer.render_offscreen(dv, dw, dh, pxH);
        size_t nV = 0, nH = 0;
        for (size_t i = 0; i < np; ++i) {
            if (differs(pxV, base, i)) ++nV;
            if (differs(pxH, base, i)) ++nH;
        }
        const double visFrac = double(nV) / double(np), hidFrac = double(nH) / double(np);
        std::fprintf(f, "  \"hidden_voxels\": {\"plain_changed_fraction\": %.5f, \"hidden_changed_fraction\": %.5f, \"hidden_pass\": %s},\n",
                     visFrac, hidFrac, visFrac > 0.001 && nH == 0 ? "true" : "false");
    }

    {
        // Debris cost measurement: same intact-room frame with 0/32/128/256/512/1024 synthetic pieces in
        // front of the camera. Wall time around render_offscreen (submit + wait + readback) and the
        // renderer's existing GPU timestamps.
        Camera pcam;
        pcam.pos[0] = 6.2f; pcam.pos[1] = 1.7f; pcam.pos[2] = 3.0f; pcam.yaw = 0.f; pcam.pitch = 0.15f;
        UiState pui;
        pui.mode = 0;
        Renderer::View pv;
        fill_view(pv, pcam, pui, 0.0, none);
        renderer.set_voxels(snap.voxels);  // intact room (snapshot taken before any damage)
        std::mt19937 rng(12345);
        auto rnd = [&](float a, float b) { return a + (b - a) * (rng() / 4294967296.0f); };
        std::vector<DebrisPose> all;
        for (int i = 0; i < 1024; ++i) {
            DebrisPose dp;
            dp.id = uint32_t(i + 1);
            dp.dim[0] = 1 + int(rng() % 3); dp.dim[1] = 1 + int(rng() % 3); dp.dim[2] = 1 + int(rng() % 3);
            dp.com[0] = dp.dim[0] * 0.5f; dp.com[1] = dp.dim[1] * 0.5f; dp.com[2] = dp.dim[2] * 0.5f;
            // Inside the room volume ahead of the camera (voxel units; the camera is at x=62, z=30).
            dp.pos[0] = rnd(30.f, 95.f); dp.pos[1] = rnd(6.f, 28.f); dp.pos[2] = rnd(45.f, 95.f);
            float q[4] = {rnd(-1, 1), rnd(-1, 1), rnd(-1, 1), rnd(-1, 1)};
            float ql = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]) + 1e-6f;
            for (int c = 0; c < 4; ++c) dp.quat[c] = q[c] / ql;
            dp.cells = std::make_shared<const std::vector<uint32_t>>(size_t(dp.dim[0]) * dp.dim[1] * dp.dim[2], uint32_t(MAT_CONCRETE));
            all.push_back(dp);
        }
        const uint32_t pw = 1280, ph = 720;
        auto pct = [](std::vector<double> v, double p) {
            std::sort(v.begin(), v.end());
            return v[size_t(p * double(v.size() - 1) + 0.5)];
        };
        // Each case with the coarse grid of piece lists ("grid") and with the old every-piece loop
        // ("loop"); "behind" = the same pieces squeezed into the strip behind the camera (no ray reaches them).
        auto run = [&](const char* label, int n, const std::vector<DebrisPose>& pieces, bool loop) {
            renderer.set_debris(pieces);
            pv.debrisLoop = loop;
            std::vector<double> wall, gpu;
            for (int i = 0; i < 5 + 40; ++i) {
                const auto a = Clock::now();
                renderer.render_offscreen(pv, pw, ph, px);
                const double ms = std::chrono::duration<double, std::milli>(Clock::now() - a).count();
                if (i >= 5) { wall.push_back(ms); gpu.push_back(renderer.gpu_ms()); }
            }
            std::printf("debris_perf %s pieces %d %s: median %.3f ms per frame, p95 %.3f ms (wall, 1280x720 offscreen incl. readback); gpu median %.3f ms, p95 %.3f ms\n",
                        label, n, loop ? "loop" : "grid", pct(wall, 0.5), pct(wall, 0.95), pct(gpu, 0.5), pct(gpu, 0.95));
            std::fflush(stdout);
        };
        for (int n : {0, 32, 128, 256, 512, 1024}) {
            const std::vector<DebrisPose> pieces(all.begin(), all.begin() + n);
            run("front", n, pieces, true);
            run("front", n, pieces, false);
        }
        std::vector<DebrisPose> behind = all;
        for (DebrisPose& d : behind) d.pos[2] = 4.f + (d.pos[2] - 45.f) * 0.4f;  // z 4..24, inside the grid, camera at z=30 looking +z
        run("behind", 1024, behind, true);
        run("behind", 1024, behind, false);
        // The grid must not change the picture: 1024 pieces, both paths, pixel by pixel.
        std::vector<uint8_t> pxLoop, pxGrid;
        renderer.set_debris(all);
        pv.debrisLoop = true;
        renderer.render_offscreen(pv, pw, ph, pxLoop);
        pv.debrisLoop = false;
        renderer.render_offscreen(pv, pw, ph, pxGrid);
        size_t nDiff = 0;
        for (size_t i = 0; i < size_t(pw) * ph; ++i)
            if (std::memcmp(&pxLoop[i * 4], &pxGrid[i * 4], 4) != 0) ++nDiff;
        std::fprintf(f, "  \"debris_grid\": {\"pixels_differing_from_loop\": %zu, \"grid_pass\": %s},\n", nDiff, nDiff == 0 ? "true" : "false");
        renderer.set_debris({});
    }

    // Knock a hole through the -x wall under a roof beam and let the structure respond.
    sim.tuning().tickBudgetMs = 50;
    sim.damage_sphere(2.1f, 1.2f, 4.2f, 0.6f, 2.0f);
    sim.damage_sphere(2.1f, 2.2f, 4.2f, 0.6f, 2.0f);
    sim.damage_sphere(2.1f, 3.2f, 4.2f, 0.6f, 2.0f);
    int maxFalling = 0;
    for (int i = 0; i < 400; ++i) {
        sim.step(1.0 / 30.0);
        maxFalling = std::max(maxFalling, sim.stats().fallingChunks);
    }
    sim.fetch(snap);
    const auto& sd = snap.stats;
    std::fprintf(f, "  \"after_damage\": {\"failed\": %d, \"max_falling\": %d, \"falling_now\": %d, \"overstressed\": %d, \"max_util\": %.3f, \"solid\": %zu},\n",
                 sd.failedVoxels, maxFalling, sd.fallingChunks, sd.overstressed, sd.maxUtilization, sd.solidVoxels);
    size_t damaged = 0;
    for (uint32_t v : snap.voxels)
        if ((v & 0xff) && ((v >> 8) & 0xff) > 38) ++damaged;
    std::fprintf(f, "  \"damaged_voxels_over_15pct\": %zu,\n", damaged);

    // View the damaged -x wall from inside.
    cam.pos[0] = 6.0f; cam.pos[1] = 1.7f; cam.pos[2] = 4.2f; cam.yaw = -1.5708f; cam.pitch = 0.f;
    std::fprintf(f, "  \"damaged_720p\": {\n");
    shoot("art", 0, 0, 1280, 720, false);
    shoot("lab_load", 1, 0, 1280, 720, false);
    shoot("lab_health", 1, 1, 1280, 720, true);
    std::fprintf(f, "  },\n");

    // Collapse scenario: take out the -x, +x and -z walls below the roof, so the roof hangs
    // as a cantilever from the +z wall alone. It should tear off and fall.
    build_m1_room(sim.world());
    sim.world().fill(20, 2, 22, 21, 31, 101, MAT_AIR);
    sim.world().fill(102, 2, 22, 103, 31, 101, MAT_AIR);
    sim.world().fill(22, 2, 20, 101, 31, 21, MAT_AIR);
    sim.structure_changed();
    maxFalling = 0;
    int firstFail = -1, landedAt = -1;
    const int failed0 = sim.stats().failedVoxels;
    const auto tc = Clock::now();
    for (int i = 0; i < 600; ++i) {
        sim.step(1.0 / 30.0);
        const auto& s2 = sim.stats();
        maxFalling = std::max(maxFalling, s2.fallingChunks);
        if (firstFail < 0 && s2.failedVoxels > failed0) firstFail = i;
        if (maxFalling > 0 && s2.fallingChunks == 0 && landedAt < 0) landedAt = i;
    }
    sim.fetch(snap);
    std::fprintf(f, "  \"collapse_one_wall\": {\"first_failure_step\": %d, \"failed\": %d, \"max_falling\": %d, \"all_landed_step\": %d, \"falling_now\": %d, \"wall_s\": %.1f, \"checks\": %d, \"iterations\": %lld}\n}\n",
                 firstFail, snap.stats.failedVoxels - failed0, maxFalling, landedAt, snap.stats.fallingChunks,
                 std::chrono::duration<double>(Clock::now() - tc).count(), snap.stats.stressChecks, snap.stats.totalIterations);
    std::fclose(f);

    renderer.shutdown();
    ctx.shutdown();
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    bool validation = false, vsync = true;
    const char* selftest = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--validate")) validation = true;
        else if (!std::strcmp(argv[i], "--novsync")) vsync = false;
        else if (!std::strcmp(argv[i], "--selftest") && i + 1 < argc) selftest = argv[++i];
    }
    register_game_materials();  // before any Simulation or Renderer
    try {
        if (selftest) return run_selftest(selftest, validation);

        if (!SDL_Init(SDL_INIT_VIDEO)) {
            std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
            return 1;
        }
        SDL_Window* window = SDL_CreateWindow("Boom Room", 1600, 900, SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
        if (!window) {
            std::fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError());
            return 1;
        }
        VkContext ctx;
        ctx.init(window, {validation, vsync});
        ctx.create_swapchain();
        Renderer renderer;
        renderer.init(ctx, kNX, kNY, kNZ);

        ImGui::CreateContext();
        ImGui::GetIO().IniFilename = nullptr;
        ImGui::StyleColorsDark();
        ImGui_ImplSDL3_InitForVulkan(window);
        renderer.init_imgui();

        Simulation sim(kNX, kNY, kNZ);
        sim.set_scene(build_m1_room);
        sim.reset_scene();
        sim.start();

        Camera cam;
        UiState ui;
        Simulation::Snapshot snap;
        bool running = true, looking = false, needRecreate = false;
        auto last = std::chrono::steady_clock::now();
        const auto start = last;
        double frameMs = 0;
        // Opt-in live stats log for watching a playtest: set BOOM_LOG to a file path. One line per
        // 100 ms: time, worst frame in that window, failures, pieces, sim tick and solver counters.
        FILE* statLog = nullptr;
        if (const char* lp = std::getenv("BOOM_LOG")) {
            statLog = std::fopen(lp, "w");
            if (statLog) std::fprintf(statLog, "t_s worst_frame_ms failed falling debris tick_ms rebuilds stiff_updates stress_checks iterations max_util sim_busy_pct\n");
        }
        double logNext = 0, worstFrame = 0;
        // STATUS #33: tick_ms is only the last tick before the line (ticks swing from ~0.1 to 450 ms),
        // so each line also has the sim thread's busy share over its window: tick time / wall time.
        double logPrevT = 0, logPrevTickTotal = 0;
        // Debris smoothing between sim snapshots (STATUS #26a); BOOM_NO_SMOOTH=1 turns it off.
        const char* ns = std::getenv("BOOM_NO_SMOOTH");
        const bool smoothDebris = !(ns && ns[0] == '1');
        DebrisSmoother debrisSmoother;
        std::vector<DebrisPose> smoothed;
        while (running) {
            SDL_Event e;
            while (SDL_PollEvent(&e)) {
                ImGui_ImplSDL3_ProcessEvent(&e);
                const bool uiKeys = ImGui::GetIO().WantCaptureKeyboard;
                switch (e.type) {
                case SDL_EVENT_QUIT: running = false; break;
                case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: needRecreate = true; break;
                case SDL_EVENT_MOUSE_BUTTON_DOWN:
                    if (e.button.button == SDL_BUTTON_RIGHT && !ImGui::GetIO().WantCaptureMouse) {
                        looking = true;
                        SDL_SetWindowRelativeMouseMode(window, true);
                    }
                    break;
                case SDL_EVENT_MOUSE_BUTTON_UP:
                    if (e.button.button == SDL_BUTTON_RIGHT && looking) {
                        looking = false;
                        SDL_SetWindowRelativeMouseMode(window, false);
                    }
                    break;
                case SDL_EVENT_MOUSE_MOTION:
                    if (looking) cam.look(e.motion.xrel * 0.003f, -e.motion.yrel * 0.003f);
                    break;
                case SDL_EVENT_KEY_DOWN:
                    if (uiKeys || e.key.repeat) break;
                    if (e.key.key == SDLK_TAB) ui.mode ^= 1;
                    else if (e.key.key == SDLK_1) { ui.mode = 1; ui.labView = 0; }
                    else if (e.key.key == SDLK_2) { ui.mode = 1; ui.labView = 1; }
                    else if (e.key.key == SDLK_3) { ui.mode = 1; ui.labView = 2; }
                    else if (e.key.key == SDLK_R) sim.reset_scene();
                    else if (e.key.key == SDLK_ESCAPE) running = false;
                    break;
                default: break;
                }
            }
            const auto now = std::chrono::steady_clock::now();
            const double dt = std::min(std::chrono::duration<double>(now - last).count(), 0.1);
            frameMs = 0.9 * frameMs + 0.1 * dt * 1000.0;
            last = now;

            if (!ImGui::GetIO().WantCaptureKeyboard) {
                const bool* k = SDL_GetKeyboardState(nullptr);
                const float speed = float(dt) * (k[SDL_SCANCODE_LSHIFT] ? 12.f : 4.f);
                cam.move(speed * (k[SDL_SCANCODE_W] - k[SDL_SCANCODE_S]), speed * (k[SDL_SCANCODE_D] - k[SDL_SCANCODE_A]),
                         speed * (k[SDL_SCANCODE_E] - k[SDL_SCANCODE_Q]));
            }

            sim.fetch(snap);
            if (statLog) {
                worstFrame = std::max(worstFrame, dt * 1000.0);
                const double t = std::chrono::duration<double>(now - start).count();
                if (t >= logNext) {
                    const auto& st = snap.stats;
                    const double busyMs = st.tickMsTotal - logPrevTickTotal;  // negative after a reset (R)
                    const double busy = (t > logPrevT && busyMs > 0) ? 100.0 * busyMs / ((t - logPrevT) * 1000.0) : 0.0;
                    logPrevT = t;
                    logPrevTickTotal = st.tickMsTotal;
                    std::fprintf(statLog, "%.2f %.1f %d %d %zu %.1f %d %d %d %lld %.3f %.0f\n", t, worstFrame, st.failedVoxels, st.fallingChunks,
                                 snap.debris.size(), st.tickMs, st.rebuilds, st.stiffUpdates, st.stressChecks, st.totalIterations,
                                 double(st.maxUtilization), busy);
                    std::fflush(statLog);
                    worstFrame = 0;
                    logNext = t + 0.1;
                }
            }
            if (snap.voxelVersion) {
                static uint64_t uploaded = 0;
                if (uploaded != snap.voxelVersion) {
                    renderer.set_voxels(snap.voxels);
                    uploaded = snap.voxelVersion;
                }
            }
            if (smoothDebris) {
                const double nowS = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
                debrisSmoother.update(snap.debris, snap.debrisTime, nowS, smoothed);
                renderer.set_debris(smoothed);
            } else {
                renderer.set_debris(snap.debris);
            }

            // Hover: under the mouse, or the screen centre while looking around.
            int ww, wh;
            SDL_GetWindowSize(window, &ww, &wh);
            float mx = ww * 0.5f, my = wh * 0.5f;
            SDL_MouseButtonFlags buttons = SDL_GetMouseState(&mx, &my);
            if (looking) { mx = ww * 0.5f; my = wh * 0.5f; }
            float dir[3];
            ray_dir(cam, mx / ww * 2.f - 1.f, my / wh * 2.f - 1.f, float(ww) / float(std::max(wh, 1)), dir);
            RayHit hover = raycast_voxels(snap.voxels, kNX, kNY, kNZ, cam.pos, dir, 100.f, kVoxelSize);
            if (hover.hit && (buttons & SDL_BUTTON_LMASK) && !ImGui::GetIO().WantCaptureMouse)
                sim.damage_sphere(hover.point[0], hover.point[1], hover.point[2], ui.brushRadius, ui.brushStrength * float(dt));

            ImGui_ImplVulkan_NewFrame();
            ImGui_ImplSDL3_NewFrame();
            ImGui::NewFrame();
            draw_lab_panel(ui, sim, snap, hover, frameMs, renderer.gpu_ms(), ctx.gpuName);
            ImGui::Render();

            if (needRecreate) {
                if (ctx.create_swapchain()) {
                    renderer.on_swapchain_recreated();
                    needRecreate = false;
                } else {
                    SDL_Delay(16);
                    continue;
                }
            }
            Renderer::View view;
            fill_view(view, cam, ui, std::chrono::duration<double>(now - start).count(), hover);
            if (!renderer.draw_frame(view, ImGui::GetDrawData())) needRecreate = true;
        }

        sim.stop();
        renderer.shutdown();
        ImGui_ImplSDL3_Shutdown();
        ImGui::DestroyContext();
        ctx.shutdown();
        SDL_DestroyWindow(window);
        SDL_Quit();
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "fatal: %s\n", ex.what());
        return 1;
    }
    return 0;
}
