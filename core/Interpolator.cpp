#include "Interpolator.h"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>

#include "gpu.h"
#include "mat.h"
#include "rife.h"

namespace sixtyfps {

namespace {
std::once_flag g_gpuOnce;
int g_gpuCount = 0;

void ensureGpuInstance()
{
    std::call_once(g_gpuOnce, [] {
        ncnn::create_gpu_instance();
        g_gpuCount = ncnn::get_gpu_count();
        std::atexit([] { ncnn::destroy_gpu_instance(); });
    });
}
} // namespace

void configureVulkanDriver(const std::string& executableDir)
{
#ifdef __APPLE__
    // Respect an explicit user override; otherwise use the bundled MoltenVK.
    if (!std::getenv("VK_ICD_FILENAMES") && !std::getenv("VK_DRIVER_FILES")) {
        const std::string icd = executableDir + "/MoltenVK_icd.json";
        setenv("VK_ICD_FILENAMES", icd.c_str(), 1);
    }
#else
    (void)executableDir;
#endif
}

Interpolator::Interpolator() = default;

Interpolator::~Interpolator()
{
    rife_.reset(); // must be destroyed before the GPU instance
}

bool Interpolator::init(const std::string& modelDir, Quality quality, std::string* error)
{
    ensureGpuInstance();
    if (g_gpuCount <= 0) {
        if (error)
            *error = "No Vulkan-capable GPU found. On Windows, update your graphics driver; "
                     "on macOS, make sure libMoltenVK.dylib is next to the app.";
        return false;
    }
    gpuIndex_ = ncnn::get_default_gpu_index();

    const bool uhd = quality == Quality::Performance;
    rife_ = std::make_unique<RIFE>(gpuIndex_, /*tta*/ false, /*tta_temporal*/ false, uhd,
                                   /*threads*/ 1, /*rife_v2*/ false, /*rife_v4*/ true);
#ifdef _WIN32
    const int loaded = rife_->load(std::filesystem::u8path(modelDir).wstring()); // non-ASCII install paths
#else
    const int loaded = rife_->load(modelDir);
#endif
    if (loaded != 0) {
        if (error)
            *error = "Failed to load RIFE model from " + modelDir;
        rife_.reset();
        return false;
    }
    return true;
}

bool Interpolator::interpolate(const uint8_t* a, const uint8_t* b, int width, int height, float t, uint8_t* out)
{
    if (!rife_)
        return false;
    // RIFE reassigns (rather than fills) the output Mat at t==0/1, so copy here.
    if (t <= 0.f || t >= 1.f) {
        std::memcpy(out, t <= 0.f ? a : b, (size_t)width * height * 3);
        return true;
    }
    ncnn::Mat in0(width, height, (void*)a, (size_t)3, 3);
    ncnn::Mat in1(width, height, (void*)b, (size_t)3, 3);
    ncnn::Mat outMat(width, height, (void*)out, (size_t)3, 3);
    return rife_->process(in0, in1, t, outMat) == 0;
}

std::string Interpolator::gpuName() const
{
    if (gpuIndex_ < 0)
        return "none";
    return ncnn::get_gpu_info(gpuIndex_).device_name();
}

} // namespace sixtyfps
