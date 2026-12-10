# Credits

Design and direction: Mat.

All art is made in code from voxels and simple shapes with procedural textures; no downloaded art or 3D software (see CLAUDE.md). Any new asset, tool or library is listed here with its source and licence.

## Assets
None yet.

## Libraries
Fetched at build time by CMake (FetchContent); nothing is vendored in the repo:

| Library | Use | Licence | Source |
|---|---|---|---|
| SDL3 3.4.22 | Window and input | zlib | libsdl.org |
| Dear ImGui 1.93.1 | Lab overlay UI | MIT | github.com/ocornut/imgui |
| Vulkan Memory Allocator 3.5.0 | GPU memory | MIT | github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator |
| Vulkan SDK | Headers, shader compiler, validation layers (build tool, not shipped) | Apache 2.0 / various | vulkan.lunarg.com |
