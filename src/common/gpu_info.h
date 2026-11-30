#pragma once

// The chosen GPU's name, published by the renderer when it picks its device
// (native/vulkan.cpp) and read by the overlay (common/menu.cpp), whose storage
// lives there.
namespace game {

void SetGpuName(const char* name);
const char* GpuName();

}  // namespace game

namespace host {

// The GPU's busy share measured by the renderer itself, from the
// queue's own timestamps (native/vulkan.cpp): the share of the
// last window the GPU spent running this game's commands, or -1
// when the device reports no valid timestamp bits. The overlay
// falls back to it on phones that keep their vendor busy counter
// from apps (section 197).
float VulkanGpuLoad();

}  // namespace host
