#pragma once

#include <memory>
#include <string>

namespace ncnn { class Net; }

namespace sixtyfps {

// Motion estimation with RIFE v4.6 on the GPU through ncnn + Vulkan, for the hybrid pipeline:
// the flow field and blend mask are estimated once per source-frame pair at t = 0.5 and low
// resolution; the platform layer then warps/blends the full-resolution frames for each display
// frame (see platform/mac/Shaders.h and platform/win/ShadersWin.h for the shared maths).
//
// Same outputs as the Core ML flow model used on macOS 12+ (models/coreml), taken from the full
// ncnn graph's intermediate blobs: "327" = flow (4 planes: ch 0-1 move img0, ch 2-3 move img1,
// in flow-model pixels), "332" = sigmoid mask (weight of img0).
class FlowNet {
public:
    FlowNet();
    ~FlowNet();
    FlowNet(const FlowNet&) = delete;
    FlowNet& operator=(const FlowNet&) = delete;

    // modelDir holds flownet.param/.bin; width/height must be multiples of 32.
    // Returns false (with a message) if there is no Vulkan GPU or the model can't be loaded.
    bool init(const std::string& modelDir, int width, int height, std::string* error = nullptr);

    // a, b: planar RGB float (3 x height x width) in 0..1.
    // flow: 4 x height x width floats; mask: height x width floats.
    bool run(const float* a, const float* b, float* flow, float* mask);

    int width() const { return w_; }
    int height() const { return h_; }
    std::string gpuName() const { return gpuName_; }

private:
    std::unique_ptr<ncnn::Net> net_;
    int w_ = 0, h_ = 0;
    std::string gpuName_;
};

} // namespace sixtyfps
