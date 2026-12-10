#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "core/thread_pool.h"
#include "sim/debris_types.h"
#include "sim/fem.h"
#include "sim/gpu_fem.h"
#include "sim/rigid.h"
#include "sim/world.h"

// Destruction simulation for M1: load paths (FemSolver), damage, failure and collapse.
//
// Each tick: apply queued edits, move falling chunks, rebuild the mesh if the structure
// changed, run conjugate-gradient iterations within a time budget, and once the solve has
// converged, check every voxel's stress against its strength. Overloaded voxels fail and are
// removed together, and the load they carried moves to their neighbours on the next solve.
// Damage (health) comes from the damage tool: it lowers stiffness and effective strength. Pieces no longer connected to the ground fall as a block and
// rest where they land.
//
// Runs on its own thread (start/stop) or synchronously through step() for tests.
class Simulation {
public:
    struct Tuning {
        double solveTolerance = 1e-3;   // relative CG residual counted as converged; stress error
                                        // vs. a 1e-8 solve measured at 0.002% of strength
        double tickBudgetMs = 8.0;      // CG time per tick on the sim thread
        int maxSolveIterations = 400;   // after this many CG iterations, check stress anyway (guess)
        float shockFactor = 2.0f;       // load multiplier for the first check after voxels fail (guess)
        // Early check: from this many iterations on, the overloaded voxels are listed at
        // checkpoints growing by setCheckGrowth; when two checkpoints in a row give the same,
        // non-empty list, those voxels fail without waiting for full convergence (guess).
        int firstSetCheck = 30;
        float setCheckGrowth = 1.5f;
        // The list counts as stable when it differs from the last one by at most this
        // fraction of its size (voxels in one list but not the other), so a solve that
        // never quite settles (a piece hanging by a few weak links) still ends early.
        // 0 = the lists must be equal (guess).
        float setChangeTolerance = 0.02f;
        // A piece smaller than this many voxels that lands on the ground or the structure does
        // not trigger a new solve by itself: it waits until debrisBatchVoxels have piled up,
        // another change forces a solve, or nothing is falling any more. 0 = every landing
        // solves at once (guesses).
        int smallDebrisVoxels = 100;
        int debrisBatchVoxels = 1000;
        // Impact damage (STATUS #11): when a falling piece lands, this share of its kinetic
        // energy goes into damage, half to the piece and half to what it hits, spread evenly
        // over the touching voxels; each voxel's damage is its share / the material's
        // impactEnergy. 0 = landings do no damage (guess).
        float impactAbsorbed = 0.1f;
        // Pieces that tumble as rigid bodies (up to maxRigidChunks at a time, each at most
        // maxRigidCells local grid cells and maxRigidSamples contact points); anything bigger
        // falls straight down as before. false = nothing tumbles (guesses).
        bool rotatingDebris = true;
        int maxRigidChunks = 256;  // was 32: at 32, 22 of 51 falling pieces in the room collapse fell straight (playtest round 3 #3); needs Renderer::kMaxDebris to match
        int maxRigidCells = 200000;
        int maxRigidSamples = 3000;
        // STATUS #28: a piece with more contact corners than maxRigidSamples keeps an even random
        // subset of them (the same every run) and still tumbles as a rigid body, instead of falling
        // straight through the grid. false = old behaviour.
        bool subsampleContacts = true;
        // Local re-solve (STATUS #10): after a change, only the voxels within windowRadius of it
        // are solved again (the rest keeps its last displacements), when that is under
        // windowMaxFraction of the structure. A full solve is forced after maxWindowedRuns
        // windows in a row or once driftLimit of the structure has changed since the last full
        // one, so errors from the frozen part cannot pile up. false = always solve everything
        // (all guesses).
        // Weak-link pre-check (loadpath.h): before each solve, voxels at the edge of a part whose
        // weight the faces around it cannot carry fail at once. Off until measured (guess).
        bool weakLinkCheck = false;
        // Overhangs first (STATUS #24): before each solve, a part of the structure that hangs out
        // sideways more than overhangReach voxels from anything holding it up from below, with no
        // support on the far side, is cut loose and falls at once, so unsupported corners and
        // eaves go before the rest. Held = a column of solid down to the ground, or landed rubble;
        // a row with support at both ends is a span and is left to the stress solve, as is
        // anything resting on or hanging from a held voxel. 10 = 1 m, a guess. 0 = off.
        int overhangReach = 10;
        // #32: passes that spread anchoring through spans and beams (each ~6 ms on the M1 room;
        // stops early once nothing new is anchored). Guess.
        int overhangMaxPasses = 6;
        bool localSolve = false;  // off: a window freezes the far field, which hides cascades (changelog)
        // Skip the rebuild and re-solve when the grounded voxels and their damage are exactly
        // what the current mesh was built from (exact, not an approximation).
        bool skipUnchanged = true;
        // Edit gate (STATUS #12): skip the rebuild and re-solve when the voxels that changed carried
        // almost no load (last stress check below gateUtil) and nothing near them is near
        // failing (below gateNearUtil within gateRadius voxels). The mesh then still holds the old
        // voxels until the next real rebuild, forced after gateMaxSkips skips in a row. All values
        // are guesses; the stress field moved by up to 0.09 per skipped edit in the measurements.
        // Fragments (playtest round 3 #2): a voxel that fails next to open air does not just vanish, it
        // flies off as a one-voxel rigid piece (a few per wave, at most maxFragments alive, the rest
        // of the failed voxels are still deleted). All values are guesses.
        // Spread (STATUS #14): the voxels of one failure wave are released over spreadSeconds of sim
        // time, most overloaded first, instead of all in one tick; the re-solve waits for the last one.
        // 0 = old behaviour. Guess.
        // Debris hits that only add damage wait until the running solve has been checked, instead of
        // restarting it (each restart pushed the next failure check back; 164-312 per room collapse).
        bool deferHitDamage = true;
        // Rigid debris runs on its own thread at a fixed 60 Hz (STATUS #26b), so pieces keep moving
        // smoothly while the solver or a topology rebuild holds the sim thread. Only with start().
        bool debrisThread = true;
        // STATUS #27a: pieces crack on hard landings (fields owned by that work; values are guesses).
        // A piece whose impact energy in one hit is at least crackEnergyPerKg per kg of its mass
        // (1.5 J/kg is about a 0.15 m drop) cracks: crackAbsorbed of that energy pays for up to
        // crackMaxPlanes cracks (one more per crackEnergyPerKg), planes near the contact point
        // that contain the impact direction, each along the cheapest such plane (the weakest line).
        // A crack fails every voxel on its plane right across the piece and costs (1 - damage) *
        // impactEnergy of each; cracking stops when the energy left cannot pay for the next one.
        // The piece then splits into its connected parts. Pieces under
        // crackMinVoxels never crack; a piece and its parts do not crack again for crackCooldown
        // seconds; impactAbsorbed 0 turns cracking off too. All values are guesses.
        // #25: a piece that has touched something for this long comes to rest even if it is still
        // sliding or rolling (single voxels rolled on the floor for 10 s and kept a collapse going). Guess.
        double maxRollSeconds = 1.5;
        // STATUS #30: a piece comes to rest only once it has been nearly still (under settleSpeed and
        // settleSpin) for settleSeconds while touching something, with its centre of mass over the
        // spots it touches (seen from above), so it finishes tipping or sliding first. The strong
        // rolling friction (settleRollDamping per second) works only on a piece standing like that, so
        // it stops rollers and rocking but does not hold up a tip over an edge. Safety cap: a piece
        // touching something for settleMaxTouch seconds (or older than 10 s) rests anyway; counted in
        // Stats::restedTouchLimit. false = old rule (0.2 s under 0.25 m/s and 0.8 rad/s, or
        // maxRollSeconds of contact). All values are guesses.
        bool settleBeforeRest = true;
        double settleSpeed = 0.05;      // m/s
        double settleSpin = 0.2;        // rad/s
        double settleSeconds = 0.5;
        double settleMaxTouch = 6.0;
        double settleRollDamping = 8.0;
        bool crackOnLanding = true;
        double crackEnergyPerKg = 1.5;  // 10 (a 0.9 m drop) never cracked the roof, which comes down in 0.2-1 m stages (measured)
        float crackAbsorbed = 1.0f;     // 0.3 cracked too little (largest landed piece unchanged)
        int crackMaxPlanes = 3;
        int crackMinVoxels = 8;
        double crackCooldown = 0.3;
        // STATUS #31: hits add up. Every hit of at least crackMinHitPerKg adds its energy per kg to
        // the piece's damage total; the piece cracks once the total reaches crackEnergyPerKg, and the
        // energy the cracks cost comes off it (split parts keep the rest). false = one hit must do it.
        bool crackAccumulate = true;
        double crackMinHitPerKg = 0.05;  // ignore resting contact (guess)
        // STATUS #31: a crack runs where the piece is weakest for its size: the plane with the lowest
        // cost per voxel on its smaller side, not the cheapest one (which chipped edges: the roof's
        // first 3 cracks cut off 79 of 8,872 voxels, measured). false = cheapest plane.
        bool crackBalanced = true;
        // STATUS #27b: a big piece that has just been cut off is stress-checked on its own and its
        // weak links fail before it falls (fields owned by that work; values are guesses).
        bool checkCutPieces = true;
        // Only pieces of cutCheckMinVoxels..cutCheckMaxVoxels voxels are checked (bigger ones fall
        // unchecked, to bound the cost); the piece's own solve runs on the CPU for at most
        // cutCheckIterations iterations, to cutCheckTolerance, and fails nothing if unfinished.
        // Measured: a compact 4033-voxel piece converged in 146 iterations (60 ms); the 8.3-8.9k
        // voxel room roof did not converge in 200 (~170 ms per check, wasted), so the size cap
        // leaves it out. All guesses.
        int cutCheckMinVoxels = 200;
        int cutCheckMaxVoxels = 4000;
        int cutCheckIterations = 200;
        double cutCheckTolerance = 1e-3;
        // A resting piece whose snapped voxels overlap something is moved to the nearest free spot
        // within this many voxels (STATUS #22); cells still blocked there are dropped. 0 = old
        // behaviour: moved straight up until free, which could put it on top of the roof.
        int landSearchRadius = 4;
        // A resting piece is written back into the grid at the angle it came to rest at (STATUS #23),
        // instead of being turned to the nearest axis-aligned orientation. false = old snap.
        bool landKeepAngle = true;
        // STATUS #34: a rigid piece that comes to rest keeps its own shape and exact pose for drawing
        // (published in Snapshot::debris with resting = true); its voxels still go into the grid for
        // collisions and loads but carry kFlagHidden. If they come loose again as a whole, the piece
        // continues from that shape and pose instead of from the grid copy. Voxels of it that fail
        // or move are taken off the kept shape. At most restShapeMax kept (oldest given up first,
        // its voxels then drawn from the grid); the renderer draws up to 1024 pieces in all.
        // false = old behaviour.
        bool keepRestShape = true;
        int restShapeMax = 768;
        double spreadSeconds = 0;  // OFF by default: 0.12 s costs 3x iterations and a 2.4x longer collapse in test 14 (see changelog); try 0.12 to see the ripple
        // Runaway mode (STATUS #13): while the last failure wave had at least runawayWave voxels the
        // structure is plainly collapsing, so the next solve stops after runawayIterations (instead of
        // maxSolveIterations) and the stress check uses the cruder answer. 0 = off. Guesses.
        int runawayWave = 0;  // OFF: measured no gain (13.5-17 s vs 14 s baseline)
        int runawayIterations = 60;
        bool fragments = true;
        int maxFragments = 150;
        int fragmentsPerWave = 40;
        float fragmentSpeed = 1.5f;  // m/s, outward
        bool gateEdits = true;
        float gateUtil = 0.05f;
        float gateNearUtil = 0.5f;
        int gateRadius = 6;
        int gateMaxSkips = 4;
        int windowRadius = 8;
        float windowMaxFraction = 0.6f;
        float driftLimit = 0.05f;
        int maxWindowedRuns = 12;
    };

    struct Stats {
        size_t elements = 0, nodes = 0, solidVoxels = 0;
        int lastSolveIterations = 0;    // iterations of the last completed solve
        int iterationsThisSolve = 0;
        double relativeResidual = 0;
        bool converged = false;
        double solveMs = 0;             // CG time in the last tick
        double tickMs = 0;              // whole tick
        double lastFullSolveMs = 0;     // wall time of the last solve from restart to converged
        int fallingChunks = 0;
        int failedVoxels = 0;           // removed by failure since reset
        int overstressed = 0;           // voxels with utilization >= 1 at last check
        int stressChecks = 0;           // since reset
        long long totalIterations = 0;  // since reset
        float maxUtilization = 0;
        int earlyChecks = 0;            // stress checks made early by the stable-set rule, since reset
        bool gpuSolve = false;          // the current mesh is solved on the GPU
        // Where the sim thread's time went since reset (ms), for solver tuning.
        double buildMsTotal = 0;        // topology scan + mesh/levels build + GPU upload + restart
        double iterateMsTotal = 0;      // CG iterations
        double stiffMsTotal = 0; int stiffUpdates = 0;  // damage-only stiffness updates
        double bfsMsTotal = 0, diffMsTotal = 0, femBuildMsTotal = 0, restartMsTotal = 0;  // inside the build
        double chunksMsTotal = 0;       // update_chunks: falling pieces, rigid physics, landing
        double publishMsTotal = 0;      // publish() snapshot copies
        double tickMsTotal = 0;         // all ticks
        long long ticks = 0;            // #33: steps since reset
        int stiffFromHits = 0;          // #33: stiffness updates started by deferred debris-hit damage
        int rebuildsForLanding = 0;     // #33: rebuilds started by landed pieces waiting to join the grid
        double stressMsTotal = 0;       // stress checks and the early-check probes
        int rebuilds = 0;               // mesh rebuilds since reset
        double startResidual = 0;       // relative residual at the start of the current solve (warm start)
        int weakLinkFails = 0;          // voxels failed by the weak-link pre-check
        int overhangReleased = 0;       // voxels cut loose by the overhang rule (#24)
        int overhangReleases = 0;       // rebuilds where it cut something loose
        double overhangMs = 0;          // time spent in it
        int overhangMaxPasses = 0;      // most passes one check needed (#32)
        double weakLinkMs = 0;          // time spent in it
        double lastFlowRatio = 1;       // carried / total weight at the last check
        int fragmentsSpawned = 0;
        int straightByCount = 0, straightByCells = 0, straightBySamples = 0;  // pieces that fell straight, and why
        int largestStraight = 0;        // voxels of the biggest piece that fell straight
        int largestRigid = 0;           // voxels of the biggest rigid piece made
        int subsampledPieces = 0;       // rigid pieces whose contact corners were thinned out
        int piecesCracked = 0, crackFailedVoxels = 0;  // #27a: crack events that failed voxels, and those voxels
        int crackPartsMerged = 0;       // parts of a crack kept on the main piece (piece cap or contact cap)
        int restShapes = 0;             // #34: rested pieces drawn with their own shape now
        int restShapesRestored = 0;     // ... that came loose again and continued from it
        int restShapesGivenUp = 0;      // ... dropped because restShapeMax was reached
        int landedPieces = 0, largestLanded = 0;        // pieces of 2+ voxels written back into the grid; voxels of the biggest
        int cutPiecesChecked = 0, cutFailedVoxels = 0; // #27b
        int piecesCutOff = 0;           // pieces cut off from the ground (split parts counted, fragments not)
        int largestCutOff = 0;          // voxels of the biggest of them
        double cutCheckMsTotal = 0, cutCheckMsMax = 0;  // time in check_cut_piece
        int cutCheckIterMax = 0;        // most solver iterations one check used
        int cutChecksUnconverged = 0;   // checks that hit cutCheckIterations unsolved (piece left whole)
        double debrisMsTotal = 0;       // rigid debris stepping (either thread)
        long long debrisTicks = 0;
        int maxLandLift = 0;            // most voxels a resting piece was moved up from where it stopped
        int bigLandLifts = 0;           // landings moved up more than 4 voxels
        int landVoxelsDropped = 0;
        long long landVoxelsIn = 0, landVoxelsOut = 0;  // voxels of resting pieces before / after writing them back      // voxels of landing pieces with no free cell nearby       // failed voxels that became flying fragments
        // #30: rigid pieces put back in the grid, by the rule that made them rest: still for a while,
        // touching for too long (Tuning::maxRollSeconds or settleMaxTouch), too old. For the last
        // two, the speed (m/s) and spin (rad/s) they still had then.
        int restedStill = 0, restedTouchLimit = 0, restedAge = 0;
        double restCapVMax = 0, restCapVSum = 0, restCapWMax = 0, restCapWSum = 0;
        int restCapUnsupported = 0;     // ... of those, pieces whose centre of mass was not over their contacts
        double restTouchMax = 0, restTouchSum = 0;  // seconds in contact before resting (all rules)
        int restCapLargest = 0;         // voxels of the biggest piece put to rest by those two caps
        int gateSkips = 0;              // rebuilds skipped by the edit gate
        int skippedRebuilds = 0;        // rebuilds skipped because nothing in the mesh had changed
        int windowedRebuilds = 0;       // rebuilds that solved only a window around the change, since reset
        size_t windowElements = 0;      // elements of the last windowed rebuild
    };

    // Per-voxel values the renderer and readouts need, published by the sim thread.
    struct Snapshot {
        uint64_t version = 0, voxelVersion = 0, stressVersion = 0;
        int nx = 0, ny = 0, nz = 0;
        std::vector<uint32_t> voxels;   // RGBA8: material, damage*255, utilization*127.5 (0..2), flags
        std::vector<float> s1, s3, util;  // stress readouts per voxel (Pa, Pa, -)
        Stats stats;
        std::vector<DebrisPose> debris;  // rotating pieces, outside the voxel image
        double debrisTime = 0;           // steady_clock time (s since epoch) the debris poses were taken
    };
    static constexpr uint32_t kFlagFalling = 1;
    static constexpr uint32_t kFlagHidden = 2;   // #34: drawn by a rested piece in Snapshot::debris, not by the grid

    Simulation(int nx, int ny, int nz);
    ~Simulation();

    // --- threaded use ---
    void start();
    void stop();
    // Brings `out` up to date: stats always, voxel and stress arrays only when they changed.
    // Returns true if anything changed. Thread-safe.
    bool fetch(Snapshot& out);
    // Queued edits, applied at the start of the next tick. Thread-safe.
    void damage_sphere(float cx, float cy, float cz, float radius, float amount);
    // The scene builder: the game's function that fills a cleared world with its level.
    // reset_scene() queues a rebuild with it (an empty world if none is set). Set it before start().
    void set_scene(std::function<void(World&)> build) { sceneBuilder_ = std::move(build); }
    void reset_scene();

    // --- synchronous use (tests); do not mix with start() ---
    World& world() { return world_; }
    // Call after editing world() directly.
    void structure_changed() { topologyDirty_ = true; dirtyAll_ = true; }
    void step(double dt);
    // Solves the current structure to convergence (no damage step). Returns iterations.
    int solve(int maxIters = 200000);
    const FemSolver& fem() const { return fem_; }
    // Stress readout of a voxel after the last stress check (zero if not in the mesh).
    FemSolver::ElementStress stress_at(int x, int y, int z) const;
    const Stats& stats() const { return stats_; }
    // GPU used for the load-path solve ("" when the CPU solver is used, see gpu_note()).
    const std::string& gpu_name() const { return gpu_ ? gpu_->device_name() : gpuNote_; }
    bool has_gpu() const { return gpu_ != nullptr; }
    Tuning& tuning() { return tuning_; }
    // Research tool (cascade predictor study): remembers every voxel that failed or was cut off
    // from the ground since track_lost(true), by voxel index. Off by default; no cost then.
    void track_lost(bool on) { trackLost_ = on; lost_.assign(on ? world_.count() : 0, 0); }
    const std::vector<uint8_t>& lost() const { return lost_; }

private:
    std::function<void(World&)> sceneBuilder_;  // set by the game (set_scene)

    // A piece cut off from the ground. Small ones are rigid bodies that tumble (their voxels are
    // out of the world grid while they fly); big ones fall straight down inside the grid.
    struct Sample {
        int16_t cx, cy, cz;  // corner on the local lattice
        int32_t cell;        // local index of a surface voxel owning the corner
    };
    struct Chunk {
        int32_t id;
        std::vector<size_t> voxels;
        float vy = 0;       // m/s, negative = down
        float fall = 0;     // distance fallen since the last whole-voxel move, m
        // Rigid body state (rigid == true).
        bool rigid = false;
        int dim[3] = {0, 0, 0};
        std::vector<uint32_t> cells;  // local grid, RGBA8 like the world image
        std::vector<Sample> samples;  // surface corners used for contact
        V3 com, pos, v, w;            // com: local (m); pos: world (m)
        Q q;
        M3 invIBody;
        double mass = 0, radius = 0, restTime = 0, age = 0;
        bool cellsDirty = true;
        bool fragment = false;
        bool landed = false;          // came to rest; waits for the sim thread to write it into the grid        // a failed voxel that flew off (counts against Tuning::maxFragments)
        std::shared_ptr<const std::vector<uint32_t>> shared;
        // #27a: hardest hit since the last advance (J; contact point in the local frame like com,
        // surface normal in the world frame), time left before it may crack again, cracks so far.
        double crackEnergy = 0, crackCooldown = 0;
        double hitPerKg = 0;            // #31: damage total, J/kg of hits not yet spent on cracks
        double touchTime = 0;         // #25: seconds in continuous contact (rest after Tuning::maxRollSeconds)
        // #30: which rule made it rest (1 still, 2 touch limit, 3 age), and its speed then.
        int restReason = 0;
        double restV = 0, restW = 0, restTouch = 0;
        bool restSupported = false;   // centre of mass over its contacts then
        V3 settlePos;                 // #30: pose when the current still spell began
        Q settleQ;
        V3 crackPoint, crackNormal;
        int cracks = 0;
    };
    // #34: a rested rigid piece kept for drawing and for coming loose again. body holds its cells,
    // dim, com and final pose; map pairs each grid voxel written for it with the local cell it came from.
    struct RestShape {
        Chunk body;
        std::vector<std::pair<size_t, int32_t>> map;
        uint64_t order = 0;           // landing order (oldest given up first)
        bool dirty = true;
    };
    std::vector<RestShape> restShapes_;
    std::vector<int32_t> restOwner_;  // per voxel: id of the rest shape drawing it, -1 = none
    uint64_t restOrder_ = 0;
    void keep_rest_shape(const Chunk& c, const std::vector<std::pair<size_t, int32_t>>& written, const V3& shift);
    void sync_rest_shapes();          // takes failed / moved voxels off the kept shapes
    void give_up_rest_shape(size_t i);
    // Pulls kept pieces that came loose as a whole out of c (their voxels leave the grid) into out.
    void restore_rest_shapes(Chunk& c, std::vector<Chunk>& out);

    void thread_main();
    void apply_edits();
    void update_chunks(double dt);
    void apply_impact(const Chunk& c);
    bool make_rigid(Chunk& c);
    // Mass, centre of mass, inertia and contact samples of a rigid piece from a local cell grid;
    // `order` lists the filled cells in summing order. False (c unchanged): too many samples.
    bool setup_rigid(Chunk& c, const int dim[3], std::vector<uint32_t>& cells, const std::vector<int32_t>& order);
    // #27a: the cells `list` of rigid piece c as a rigid piece of their own, at their place in c's pose.
    bool build_part(const Chunk& c, const std::vector<int32_t>& list, Chunk& out);
    void split_rigid(Chunk& c);
    void largest_parts(const std::vector<size_t>& voxels);  // landed-piece stats of a straight piece
    // Advances a rigid piece by dt; returns true once it has come to rest and been put back in the grid.
    bool advance_rigid(Chunk& c, double dt);
    // #30: true if the piece's centre of mass is over the spots where it touches static voxels or
    // the ground (horizontal hull of its contact corners).
    bool rigid_supported(const Chunk& c) const;
    // One small step of a rigid piece; returns true if it touches something afterwards.
    bool rigid_substep(Chunk& c, double dt);
    void hit_voxel(size_t v, double energyShare);
    void land_rigid(Chunk& c);
    bool rigid_solid(int x, int y, int z) const;
    void rebuild_topology();
    void check_stress();
    bool solve_done() const {
        return fem_.converged() || setStable_ || stats_.iterationsThisSolve >= iteration_cap();
    }
    void begin_solve();
    void overloaded_voxels(std::vector<int32_t>& out);
    void checkpoint();
    static float set_changed(const std::vector<int32_t>& a, const std::vector<int32_t>& b);
    void publish();
    void fail_voxel(size_t v);
    bool spawn_fragment(size_t v);
    void release_failures(double dt);
    // Debris (STATUS #26b). worldMu_ guards chunks_, the hit queue and every write to world_ while
    // the debris thread runs; the debris thread only reads world_.
    void debris_main();
    void debris_tick(double dt);        // worldMu_ held
    void apply_debris_events();         // sim thread, worldMu_ held: hits and landings
    // #27a: called where a piece lands hard; may fail voxels and split the piece (see .cpp).
    void crack_on_landing(Chunk& c, double impactEnergy);
    // #27b: called in rebuild_topology for each freshly cut-off piece before make_rigid; may fail
    // voxels of the piece and split it into several pieces (appended to out).
    void check_cut_piece(Chunk& c, std::vector<Chunk>& out);
    void publish_debris();              // worldMu_ held
    struct WorldUnlock {                // lets go of worldMu_ for a long read-only phase
        Simulation& s;
        bool was;
        explicit WorldUnlock(Simulation& sim) : s(sim), was(sim.worldLocked_) {
            if (was) { s.worldLocked_ = false; s.worldMu_.unlock(); }
        }
        ~WorldUnlock() {
            if (was) { s.worldMu_.lock(); s.worldLocked_ = true; }
        }
    };
    std::mutex worldMu_;
    bool worldLocked_ = false;
    std::thread debrisThread_;
    std::atomic<bool> debrisRunning_{false};
    std::vector<std::pair<size_t, double>> hitQueue_;
    int debrisFailed_ = 0;
    int debrisCracked_ = 0, debrisCrackFailed_ = 0;  // #27a counts from the debris thread
    std::vector<Chunk> crackParts_;          // parts split off while chunks_ is iterated; appended after
    std::vector<size_t> crackWorldFails_;    // voxels of a landed straight piece cracked, failed after the loop
    std::vector<uint8_t> rubble_;            // 1 = static voxel that came from a landed piece (#24: counts as held)
    void release_overhangs(std::vector<uint8_t>& grounded);
    double debrisMs_ = 0;
    long long debrisTicks_ = 0;
    int iteration_cap() const {
        return (tuning_.runawayWave > 0 && lastWave_ >= size_t(tuning_.runawayWave))
                   ? std::min(tuning_.maxSolveIterations, tuning_.runawayIterations) : tuning_.maxSolveIterations;
    }
    size_t lastWave_ = 0;
    bool hitDamagePending_ = false;
    std::vector<size_t> failQueue_;
    size_t failHead_ = 0, failStride_ = 1, failTotal_ = 0;

    World world_;
    std::unique_ptr<GpuFem> gpu_;
    std::string gpuNote_;
    FemSolver fem_;
    ThreadPool pool_;
    Tuning tuning_;
    Stats stats_;

    std::vector<Chunk> chunks_;
    int32_t nextChunkId_ = 0;
    bool topologyDirty_ = true, stiffnessDirty_ = false, stressChecked_ = false;
    bool trackLost_ = false;
    std::vector<uint8_t> lost_;
    std::mt19937 fragRng_{12345u};
    bool shockPending_ = false;  // voxels failed since the last stress check
    // What the current mesh was built from, to find what changed (local re-solve).
    std::vector<uint8_t> prevGrounded_;
    std::vector<float> prevDamage_;
    bool dirtyAll_ = true;       // the world was edited from outside: no window possible
    size_t changedSinceFull_ = 0;
    int windowedRuns_ = 0;
    int gateSkipsInRow_ = 0;
    int pendingLanded_ = 0;      // voxels of small pieces landed but not yet in the mesh
    bool solving_ = false;
    bool setStable_ = false;        // the overloaded set stopped changing (early check)
    int nextCheckpoint_ = 0;
    bool haveSet_ = false;
    std::vector<int32_t> lastSet_, set_;
    std::vector<FemSolver::ElementStress> probeStress_;
    double solveWallMs_ = 0;
    std::vector<FemSolver::ElementStress> elemStress_;
    std::vector<float> s1_, s3_, util_, prevUtil_;
    bool voxelsChanged_ = true, stressChanged_ = true;

    struct Edit {
        enum Kind { Damage, Reset } kind;
        float x, y, z, r, amount;
    };
    std::mutex editMu_;
    std::vector<Edit> edits_;

    std::mutex pubMu_;
    Snapshot pub_;
    std::thread thread_;
    std::atomic<bool> running_{false};
};
