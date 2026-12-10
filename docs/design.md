# Destruction Sandbox: Design Document (Working Draft)

Status: Draft v0.2
Owner: Mat
Last updated: 2026-12-08

---

## 1. Vision

A voxel-based sandbox where the player is also the tester. The game is a playground for breaking things: walls, floors, and buildings made of materials that behave according to real physical properties. The physics is more believable than most sandbox games, and the same systems double as an internal lab for testing new simulation methods.

**Two goals, one product:**
- **Game:** Fun to experiment with. Players discover things and make messes. Goals that reward creative destruction come after v1 (Section 13.4).
- **Lab:** Measurable and repeatable. Developers can inspect what the physics is doing, save scenarios, and compare results before and after code changes.

**Guiding rule:** If a feature makes the physics more accurate but less fun, it needs a reason to exist. If it makes the game more fun but breaks the physics checks, it needs a fix.

---

## 2. Scope

### In scope (v1)
- Voxel world with per-block material properties
- Structural collapse driven by load paths, not just connectivity
- Progressive damage and cracking
- Material-specific failure (brittle, ductile, splitting, spalling)
- Explosions with blast shadowing
- Fire spread driven by material flammability
- Debris as rigid bodies and particles
- Lab overlay with readouts and scenario recording
- Test zones and town block with seven materials (wood, glass, concrete, steel, dirt, rock, fuel) and one tool (charge)

### Out of scope (v1)
- Accurate large-scale water flow (deferred to v2, see Section 9)
- Multiplayer and determinism across machines
- Large open worlds
- Vehicles
- Story or campaign content

---

## 3. Core Concepts

- **Voxel:** The smallest unit of the world (10 cm, Section 13.1), a cube with material type, health, stored load, and temperature.
- **Material:** A set of properties that defines how a voxel behaves (see Section 4).
- **Load path:** The route weight and force take through the structure toward the ground.
- **Chunk:** A group of voxels that breaks away as one rigid body.
- **Scenario:** A saved setup (layout, materials, tool use) that can be replayed for testing.
- **Lab overlay:** Debug view showing physics data on top of the normal scene.

---

## 4. Materials

Each material defines the following values. Starting values are placeholders and need tuning against the validation tests.

| Property | Description | Example use |
|---|---|---|
| Density | Mass per voxel | Determines weight carried by voxels below |
| Compressive strength | Load before crushing | Concrete high, wood medium, glass medium |
| Tensile strength | Pulling force before tearing | Steel high, glass low |
| Fracture style | Brittle, ductile, splitting, or spalling | Determines how failure looks |
| Grain direction | Optional axis for splitting | Wood only |
| Flammability | Rate fire spreads into this material | Wood high, concrete zero |
| Thermal conductivity | Rate heat passes to neighboring voxels (Section 7.1) | Steel high, wood low, glass low |
| Heat resistance | Temperature before damage | Steel high, glass low |
| Blast absorption | How much explosive force is reduced passing through | Concrete high, glass low |
| Fragment behavior | Shard, chunk, or dust | Glass shard, concrete chunk |

**Starting materials for v1:** Wood, glass, concrete, steel, dirt, rock, fuel (flammable liquid in containers). Dirt and rock are defined in Section 17.

---

## 5. Destruction System

### 5.1 Voxel Health
- Each voxel has a health value, starting at its material's full strength.
- Impacts and blast pressure reduce health over time, rather than removing voxels instantly.
- Cracks become visible as health drops below set thresholds.

### 5.2 Load Paths
- Each voxel carries the load of the voxels above it.
- Load is passed downward to the voxels below until it reaches the ground.
- A voxel fails when its carried load exceeds its strength.
- When a voxel fails, its load is redistributed to its neighbors, which may trigger further failures.
- Updates are incremental: only changed voxels and their nearby structure are recalculated each frame.

### 5.3 Failure Styles
- **Brittle (glass):** Breaks into sharp, irregular shards. Fragments are small and numerous.
- **Ductile (metal):** Deforms before breaking. Visible bending precedes failure.
- **Splitting (wood):** Fractures along the grain direction. Long splinters are more likely than cubes.
- **Spalling (concrete):** Surface layers flake off while the core remains. Damage is shallow until the core fails.

### 5.4 Fracture Patterns
- Cracks grow from high-stress points along paths seeded at impact.
- Mitigates the visual bias of straight grid-aligned fractures.
- Resolution is higher near impacts and lower in stable regions.

### 5.5 Debris
- Large connected pieces become rigid bodies with mass, momentum, and rotation.
- Small fragments become particles. Particles have a budget and are removed first when the budget is exceeded.
- Debris carries momentum from the impact or blast that created it.

---

## 6. Explosions

- The blast originates at a point and expands outward.
- **Shadowing:** Rays are cast from the blast origin. Each voxel a ray passes through reduces its remaining force, based on the material's blast absorption. Objects behind walls receive less force.
- Damage applies to voxels proportional to remaining force at their location.
- Voxels that exceed their strength become debris.
- Pressure readout is shown in the lab overlay.

### 6.1 Heat Pulse
- Each explosion emits a thermal pulse in addition to pressure. Heat falls off with distance and is blocked by material with high blast absorption.
- Heat ignites nearby flammable voxels and fuel, which hands off to the fire system (Section 7).
- Heat hits materials as thermal load. Glass can crack from the temperature difference, and nearby surfaces can spall.
- A fireball forms briefly in open space and is shown in the lab overlay as a separate heat field.

### 6.2 Pressure Phases
- Model the blast in two phases: a sharp overpressure front, then a suction phase where air rushes back toward the origin.
- The suction phase pulls loose debris and smoke inward, which is visible and worth showing in gameplay.

### 6.3 Reflection and Channeling
- Shock fronts reflect off hard surfaces and combine. A blast in a corridor carries farther than the same blast in an open field.
- Reflections are approximated with a limited number of bounces so the cost stays bounded.

### 6.4 Fragments as Projectiles
- Glass and debris are launched by the pressure front with velocities based on mass and distance.
- Fragments can strike other voxels, so shrapnel is a damage source, not only a visual effect.

### 6.5 Ground Cratering
- The ground is voxelized like everything else. A blast at or near the surface excavates a crater whose size depends on charge size and soil material.

### 6.6 Explosive Types
- High explosives produce a fast, sharp pressure front.
- Fuel-air or vapor explosions produce a slower, longer pressure pulse and burn longer, so they behave more like fire with a pressure spike.
- Each explosive type is a material with its own pressure curve, heat output, and fragment behavior.

### 6.7 Scaling Check
- Results should follow scaled-distance scaling, meaning a larger charge at proportionally larger distance produces similar damage. This is a useful validation test for consistency.

### 6.8 Player Effects
- The same impulse system that moves debris can knock the player back, cause screen shake, and trigger ringing or muffled hearing when the player is near a blast.
- Sound travels by occlusion: walls muffle it, and open space carries it farther.

### 6.9 Validation Tests (Explosions, additions)
- **Heat falloff:** Measured heat at distance matches the expected falloff curve within tolerance.
- **Corridor channeling:** The same charge deals more damage at the far end of a corridor than in open space at the same distance.
- **Scaling consistency:** Two scenarios with matched scaled distance produce matched damage within tolerance.

---

## 7. Fire

### 7.1 Heat as a Field
- Each voxel stores a temperature, not just a burning/not-burning state.
- Heat conducts between neighboring voxels at a rate set by the material's conductivity. Metal conducts quickly, wood slowly, glass poorly.
- Fire is a heat source. Fire spreads because heat conducts, not because of a random chance roll.

### 7.2 Fuel as a Resource
- Burning consumes mass gradually. A burning voxel loses density over time, which reduces the load it contributes and the load it can carry.
- Burnt voxels change material (wood becomes charcoal, which keeps some strength; then ash, which keeps almost none).
- Moisture slows ignition and burning. Wet wood burns later and more weakly.

### 7.3 Oxygen and Airflow
- Fire consumes oxygen. Sealed rooms burn down and go out, or smolder.
- Breaching a wall or window creates an airflow path. Fire near the opening accelerates, and smoke moves toward the opening.
- This is the main coupling point with destruction: breaking something can make a fire worse.

### 7.4 Thermal Stress and Heat Weakening
- Strength drops as temperature rises. Steel loses strength substantially at high temperatures, and concrete loses strength and spalls.
- Uneven heating causes stress. A glass pane heated on one side and not the other cracks from thermal shock.
- Both effects feed into the destruction system's health and load values.

### 7.5 Smoke
- Smoke is a gas field that spreads through openings and thins with distance.
- Smoke density is shown in the lab overlay. Gameplay effect is optional in v1 (for example, reduced visibility).

### 7.6 Fuel Containers and Ignition Boundaries
- Fuel containers break open and release liquid that spreads as a pool, then ignites when it reaches a heat source.
- A vapor cloud that ignites in a confined space produces a pressure pulse. This is the boundary between fire and explosion, and it feeds the blast system in Section 6.

### 7.7 Burning Debris
- Debris carries its temperature with it. Hot debris can ignite fuel or flammable material where it lands.

### 7.8 Coupled Fire and Destruction Loop
- Fire weakens voxels, which lets the load path system fail them, which opens new airflow paths, which feeds the fire. Collapse can then expose new fuel.
- This loop is what makes fire and destruction feel like one system instead of two effects.

### 7.9 Performance
- Heat diffusion is a neighbor-to-neighbor update. Run it on a lower tick rate than rendering (for example, several times per second) and only over active regions.
- Burning and cooling regions are tracked separately so inactive areas cost nothing.

### 7.10 Validation Tests (Fire)
- **Heat conduction:** A steel rod heated at one end matches the analytic temperature profile within tolerance.
- **Thermal shock:** A glass pane heated on one side cracks at a predicted temperature difference.
- **Coupled loop:** A wall breach near a fire measurably increases burn rate compared to a sealed room with the same fuel.

---

## 8. Learned Physics Pipeline (Future Enhancement)

This section describes how learned models can replace expensive calculations, applied first to the load path system.

1. **Generate ground truth offline.** Run a slow, high-fidelity stress or fracture simulation on many randomized setups. Record inputs (geometry, materials, load) and outputs (which voxels fail, where cracks form).
2. **Train a surrogate model.** A small neural network learns to predict failure patterns from inputs.
3. **Deploy in game.** The fast model handles common cases.
4. **Fallback.** When the model's confidence is low or the setup is unlike its training data, the game uses the full calculation.
5. **Validate.** Compare model predictions against ground truth on a held-out test set. Track errors in the lab overlay.

**Priority:** Stress and fracture prediction first. Water is deferred to Section 9.

---

## 9. Water (Deferred to v2)

- v1 uses a simple grid-based fill that looks reasonable for puddles and small volumes.
- Accurate flow requires particle or fluid simulation, which is expensive.
- v2 plan: use offline fluid simulation to generate training data, then train a fast model for common flow patterns.
- Water should not block v1 milestones.

### 9.1 Hybrid Structure (planned for v2)
1. A real-time coarse fluid simulation is the source of truth for volume and position.
2. A learned model adds fine detail (splashes, foam, ripples) and corrects coarse errors.
3. A conservation step rescales output so total water matches the simulation.
4. A confidence check falls back to the full solver outside the training data.

### 9.2 Learned Components
- Pressure solve approximation (largest expected speedup).
- Sub-grid detail added on top of coarse runs.
- Steady-state puddle extent predicted from room geometry.

### 9.3 Known Limits
- The model does not conserve volume by itself.
- Errors compound over time, so predictions are resynced regularly.
- Splashes are statistically plausible, not exact. The lab overlay reports error metrics rather than claiming exactness.

### 9.4 Training Data
- Offline high-fidelity runs across randomized rooms, breaches, and fill levels.
- Stored compressed to what the model needs.

### 9.5 Validation Tests (Water)
- **Hydrostatic pressure:** Pressure at depth matches the textbook formula (p = ρgh) within tolerance.
- **Dam break:** Results compared against published experimental data for the classic setup.
- **Volume conservation:** Water in equals water out plus water remaining, every frame.

---

## 10. Lab Overlay

Readouts available when lab mode is on:

- Load per voxel (color map)
- Health per voxel and crack visualization
- Blast pressure rings and shadow map
- Fire heat map and spread rate
- Debris count and particle budget usage
- Frame time, split by destruction, fire, and debris

**Scenario recorder (on hold):**
- Save the current setup (layout, materials, tool actions, random seed).
- Replay a scenario and compare results against a saved baseline.
- Flag differences above a set threshold.

---

## 11. Validation Tests

Realism needs checks with known answers. These run as scenarios.

| Test | Setup | Expected result |
|---|---|---|
| Cantilever beam | Wood beam supported at one end, load at free end | Sag matches textbook beam deflection formula within tolerance |
| Stacked columns | Column of concrete blocks under load | Column fails at the expected load, not before |
| Wall breach | Concrete wall, charge at known distance | Breach size is consistent across repeated runs |
| Shadowing | Charge behind a wall with objects at known distances | Protected objects take measurably less damage |
| Glass shatter | Glass pane hit at fixed speed | Shard count and size distribution within expected range |
| Fire spread | Wood and concrete layout, ignition at one point | Fire spreads through wood, stops at concrete |

Tolerances and expected values will be set during prototyping.

---

## 12. Milestones

**M1: Destruction core**
- One room, wood, glass, concrete, and steel
- Load path collapse working
- Health and cracking visible
- Lab overlay shows load and health

**M2: Failure styles and debris**
- Brittle and splitting failure implemented
- Rigid body debris and particle budget
- Validation tests for beam and stacked columns pass

**M3: Explosions**
- Blast with shadowing
- Wall breach test passes
- Shadowing test passes
- Dirt and rock excavation and fracture (needed for craters)

**M4: Fire**
- Fuel material added
- Fire spread with flammability
- Fire spread test passes

**M5: Sandbox complete**
- Town block fully playable as a sandbox
- Scenario recorder working and available to all players (needs the replay decision in Section 13.6 first)
- Playtest with at least three people

**M6: Learned physics (stretch)**
- Offline data generation pipeline
- First surrogate model for load path failures
- Model accuracy compared against ground truth

---

## 13. Open Questions

### 13.1 Decided: Voxel Size
- **Voxel size: 10 cm.** Rooms stay readable, and a typical 10 x 10 x 3 m room is about 300,000 voxels, which is manageable with sparse storage. Revisit only if validation tests show the beam or column results are too coarse to pass tolerances.

### 13.2 Decided: Performance Budget
- **Target:** 60 fps (16.7 ms per frame) on the reference machine: Ryzen 5 5600X, RX 6650 XT, 32 GB RAM.
- **Simulation budget:** 4 ms per frame on average, across all destruction, fire, and debris work. Rendering gets the rest.
- **Spike allowance:** Up to 8 ms for a few frames during explosions, then back to budget.
- **Split of the 4 ms:** Load path updates about 1.5 ms, fire ticks about 0.5 ms amortized (they run at a lower rate), debris and particles about 1.5 ms, and the remaining 0.5 ms as headroom.
- **Threading:** Simulation runs on worker threads, not the render thread. The reference CPU has 12 threads, so the load path solve can be split by region.
- **Lab mode:** Lab overlays are allowed to exceed budget. Their frame times are reported separately so they don't distort play-mode numbers.
- **Enforcement:** The lab overlay shows per-system frame time against these limits. Any system over budget for more than 5 seconds of play triggers a warning in the lab log (the scenario recorder is on hold).

### 13.3 Decided: Hardware Scope
- **v1 targets the reference machine only** (Ryzen 5 5600X, RX 6650 XT, 32 GB RAM). Lower-end hardware is out of scope for v1 and can be revisited after playtesting.

### 13.4 Decided: Scope and Accuracy
- **Concrete and steel are in v1.** v1 materials are wood, glass, concrete, steel, dirt, rock, and fuel.
- **Sandbox first.** v1 is an open sandbox with no goals or challenges. Goal design is deferred until the sandbox is stable.
- **Scenario recorder is public.** Every player can save and replay scenarios.
- **Accuracy is the priority.** Target the most accurate model achievable. When a feature runs over budget, rebuild it with a more efficient method rather than reducing accuracy by default. Learned models are a last resort for performance, not the first one.

### 13.5 Decided: Tech Stack
- **Language:** C++20, built with CMake and gcc (MinGW-w64) on Windows.
- **Graphics:** Vulkan, written directly with no 3D engine. Voxels are drawn by compute-shader ray marching over sparse voxel storage. Shaders are compiled to SPIR-V with the Vulkan SDK.
- **Window and input:** SDL3.
- **Lab overlay UI:** Dear ImGui.
- **GPU memory:** Vulkan Memory Allocator (VMA).
- **Simulation:** Plain C++ on a worker-thread pool, separate from the render thread (Section 13.2). Exception: the load-path solve (the conjugate-gradient iterations of the voxel FEM) runs on the GPU as Vulkan compute on its own device queue, with the C++ solver as the fallback when no suitable GPU is found. The mesh and multigrid setup, stress checks, failure and falling pieces stay on the CPU. (Changed 2026-12-08 with Mat's yes, STATUS #10.)
- **Offline tools:** Python with numpy for validation analysis, and later for surrogate model training (Section 8).
- Third-party libraries are listed in CREDITS.md with their licences.

### 13.6 Open Questions
- Note for the question below (2026-12-08): the GPU load-path solve uses 32-bit float math whose last digits can differ between GPUs and drivers, so an exact replay would have to record failure events rather than re-run the solve.
- (On hold) Must shared scenarios replay identically on every machine, or is a close match enough? Exact replay requires deterministic simulation, and Section 2 currently places cross-machine determinism out of scope. This needs a decision before the scenario recorder is built.

---

## 14. Risks

- **Tech demo problem:** Physics gets impressive but the game stops being fun. Mitigation: playtest at M1 and M5.
- **Performance:** Load path updates and debris can overwhelm frame time. Mitigation: incremental updates, budgets, and sleeping regions.
- **Scope creep:** Water and vehicles are tempting early. Mitigation: keep them out of v1.
- **Surrogate model drift:** The learned model may fail on unusual setups. Mitigation: fallback to full calculation and track errors in the lab overlay.
- **Accuracy versus performance:** Accuracy is the priority, so cutting precision to hit the frame budget should be a last resort. Mitigation: when a feature is too slow, first look for a more efficient method that keeps the same accuracy, and only then consider learned approximations.
- **Scope expansion:** Every part of the world is destructible and every system interacts. Each new material pair adds cost and testing. Mitigation: phase interactions (Section 17.3), add materials as full systems, and use the interaction table in Section 17.2 as the checklist.

---

## 15. Test Map

The test map is a compact, modular set of zones. Each zone isolates one system so its behavior can be checked, and a final town block combines them for play.

**Scale:** 10 cm per voxel (decided in Section 13.1).

### 15.1 Zones

| Zone | Contents | Tests served |
|---|---|---|
| Structural bay | Wood beam rig, stacked concrete columns, concrete wall panels, glass panes | Cantilever beam, stacked columns, wall breach, glass shatter |
| Fire houses | Two wooden rooms with fuel containers. One sealed, one with breakable windows. A concrete control room. | Fire spread, coupled fire loop, concrete barrier |
| Blast corridor | Long corridor, open field, sensor rows at set distances | Channeling, scaling, heat falloff |
| Water basin (v2) | Tank with a gate, stairwell, hydrostatic depth markers, drain | Hydrostatic pressure, dam break, volume conservation (v2 tests, Section 9.5) |
| Crater yard | Soil and gravel plots of different depths | Cratering by charge size and soil type |
| Town block | Mixed buildings as an open sandbox (goals after v1, Section 13.4) | Full-system playtesting |

### 15.2 Lab Features on the Map
- The water basin is built in v2. v1 water (simple grid fill, Section 9) is tested where it meets dirt and breaches (Section 17.2).
- Each zone has a labeled plaque listing its expected values, so testers can compare results without looking anything up.
- Sensors are placed at fixed distances and heights, and they log to the scenario recorder.
- A reset button restores the zone to its saved starting state.
- Spawn points for each zone are fixed so scenarios can be replayed exactly.

---

## 16. Art Direction

**Core principle:** Readable realism. The world should look grounded and damage should be easy to read, but the overlay colors must stay distinct from the scene.

### 16.1 Look
- Chunky voxels with soft lighting, similar in spirit to the Teardown look, with each material clearly identifiable at a glance.
- Materials are distinguished by color and subtle texture noise, not by heavy detail.
- Damage is visible: cracks, scorch marks, soot on surfaces, and spalled edges on concrete.

### 16.2 Palette
- **Environment:** Neutral grays for concrete and steel, warm browns for wood, cool blue-green with partial transparency for glass.
- **Reserved colors:** Oranges and whites are reserved for fire and heat. Saturated blues (hue about 200-260°) are reserved for water. Overlay colors never reuse these in the base scene.
- **Glass (decided 2026-12-08, STATUS #4):** a pale green-teal (linear RGB 0.55, 0.75, 0.70: hue about 165°, saturation about 0.27), always see-through. It stays below the water reservation by hue and saturation, so it keeps its current colour.
- **Dirt, rock, fuel (decided 2026-12-08, STATUS #5; linear RGB, starting values to tune by eye):**
  - **Dirt:** dark warm brown, 0.34, 0.26, 0.18, darker and less saturated than wood, with strong per-voxel and fine grain noise.
  - **Rock:** warm stone gray, 0.42, 0.38, 0.33, between concrete and steel in brightness but warmer than both, with coarse noise.
  - **Fuel:** dull olive-yellow, 0.30, 0.30, 0.09, kept out of the fire (orange, white) and water (blue) ranges; shown inside steel containers.
- **Lab overlay:** Flat, unlit, and color-coded so readouts stay legible on any background.

### 16.3 Modes
- **Art mode:** Full lighting and effects for play and screenshots.
- **Lab mode:** Flat shading and overlay colors for measurement. Both modes use the same underlying geometry and physics.

### 16.4 Rules
- Keep materials visually distinct at the smallest voxel size.
- Avoid detail that does not change gameplay or readability.
- Use the same palette for the test zones and the town block so testers and players see consistent visuals.

---

## 17. World Destructibility and Interactions

**Principle:** Every voxel in the world is destructible and has material properties. No terrain or object is a fixed backdrop. New materials are added as full systems, so the same rules apply to all of them.

### 17.1 Dirt and Rock
- **Dirt (soil):** Low compressive and tensile strength. Fails by crumbling and flowing rather than shattering. Holds water, and its strength drops when saturated. Excavates easily, so it's the main crater material.
- **Rock:** High compressive strength, low tensile strength, and brittle. Fails by shattering into angular fragments. Resists heat well. Slow to excavate.
- **Load:** Dirt and rock carry load from structures above them, such as foundations and retaining walls, so they join the load path system (Section 5.2).

### 17.2 Cross-System Interactions

| Source | Target | Realistic result | Phase |
|---|---|---|---|
| Water | Dirt | Saturates and softens, lowering its strength. Saturated dirt can flow downhill. | v1 (softening) / v2 (flow) |
| Water | Rock | Runs off and pools. Does not break the rock. | v1 |
| Fire | Dirt | Does not burn. Heat conducts slowly, so dirt stays cool. | v1 |
| Fire | Rock | Heat causes thermal stress, and hot rock can crack when water hits it. | v2 |
| Explosion | Dirt | Excavates a crater. Loose dirt is thrown out as debris. | v1 |
| Explosion | Rock | Fractures into angular fragments that are launched as shrapnel. | v1 |
| Destruction | Dirt | Collapsed structures bury dirt. Dirt loss undermines foundations. | v1 (burial) / v2 (undermining) |
| Destruction | Rock | Rock fragments become rigid bodies and can rest on slopes. | v1 |
| Destruction | Water | Breached walls and floors open paths for water to flow through. | v1 |
| Water | Explosion | Water damps blast force, since it is denser than air. | v2 |
| Fire | Water | Heat boils water, and steam produces pressure. | v2 |

### 17.3 Phasing
- **v1:** Dirt and rock as destructible materials. Water softening dirt. Explosions excavating dirt and fracturing rock. Destruction burying dirt and opening water paths.
- **v2:** Slope stability and soil settling, steam, rock heat cracking, blast damping by water, and erosion over time.
- Each interaction is defined as a data rule in the material definitions, not hand-coded for each pair. That keeps the system scalable as materials are added.

### 17.4 Validation Tests
- **Crater comparison:** The same charge in dirt and in rock produces different crater volumes and fragment profiles. Reference values need to come from published blast data.
- **Saturation:** Wet dirt under the same load shows lower strength than dry dirt, measured in the lab overlay.
- **Foundation settling:** A foundation on dirt settles more than one on rock under the same load. Expected ratio comes from soil mechanics references.
