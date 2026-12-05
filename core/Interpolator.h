#pragma once

#include <cstdint>
#include <memory>
#include <string>

class RIFE;

namespace sixtyfps {

enum class Quality {
    Performance, // RIFE v4.6, optical flow at half resolution ("UHD" mode)
    Quality      // RIFE v4.6, full-resolution flow
};

// Generates in-between frames with RIFE v4 on the GPU (ncnn + Vulkan;
// MoltenVK on macOS).
//
// Frames are packed 3-channel 8-bit images in the platform's native order:
// RGB on macOS, BGR on Windows (that is how the vendored RIFE pre/post shaders
// are specialised).
class Interpolator {
public:
    Interpolator();
    ~Interpolator();
    Interpolator(const Interpolator&) = delete;
    Interpolator& operator=(const Interpolator&) = delete;

    // modelDir: folder that contains flownet.param / flownet.bin.
    // Returns false with an error message if no Vulkan GPU is available.
    bool init(const std::string& modelDir, Quality quality, std::string* error = nullptr);

    // t in (0, 1): position of the generated frame between a (t=0) and b (t=1).
    // out must hold width*height*3 bytes.
    bool interpolate(const uint8_t* a, const uint8_t* b, int width, int height, float t, uint8_t* out);

    std::string gpuName() const;

private:
    std::unique_ptr<RIFE> rife_;
    int gpuIndex_ = -1;
};

// Points the Vulkan loader at the MoltenVK driver shipped next to the executable
// (macOS). No-op elsewhere. Must be called before the first GPU use.
void configureVulkanDriver(const std::string& executableDir);

} // namespace sixtyfps
