#pragma once
#include <vector>

#include "shaderpatch.h"

// Smooth Fields: the game's copies of the frame at a small size (the blurred distance in fields) read the frame
// averaged over each copy texel instead of at one spot, so they stop shimmering and blocking around near objects.
// Replaces the GS fragment shader on Vulkan. Turned on by overlay.ini [smoothfields] enabled=1, read once at start.
namespace cg::smoothfields {

bool Enabled();

// After Fragment Ultrawide's patches: the replacement carries its scene remap itself.
void AddVkPatches(std::vector<shaderpatch::VkPatch>& list);

} // namespace cg::smoothfields
