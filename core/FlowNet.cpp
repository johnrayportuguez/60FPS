#include "FlowNet.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>

#include "gpu.h"
#include "mat.h"
#include "net.h"
#include "rife_ops.h" // RIFE's custom "rife.Warp" layer (vendored in core/rife)

namespace sixtyfps {

namespace {
std::once_flag g_gpuOnce;

int gpuCount()
{
    static int count = 0;
    std::call_once(g_gpuOnce, [] {
        ncnn::create_gpu_instance();
        count = ncnn::get_gpu_count();
        std::atexit([] { ncnn::destroy_gpu_instance(); });
    });
    return count;
}

ncnn::Layer* CreateWarpLayer(void*) { return new Warp; }

void copyPlanes(const ncnn::Mat& m, float* dst, int channels, int w, int h)
{
    for (int c = 0; c < channels; c++) {
        const float* src = m.channel(c);
        for (int y = 0; y < h; y++) // ncnn rows may be padded only between channels, not rows
            std::memcpy(dst + ((size_t)c * h + y) * w, src + (size_t)y * m.w, sizeof(float) * w);
    }
}
} // namespace

FlowNet::FlowNet() = default;

FlowNet::~FlowNet()
{
    net_.reset(); // before the GPU instance goes away at exit
}

bool FlowNet::init(const std::string& modelDir, int width, int height, std::string* error)
{
    auto fail = [&](const std::string& msg) {
        if (error)
            *error = msg;
        net_.reset();
        return false;
    };
    if (width % 32 || height % 32)
        return fail("motion resolution must be a multiple of 32");
    if (gpuCount() == 0)
        return fail("no Vulkan-capable GPU found (update the graphics driver)");

    const int gpu = ncnn::get_default_gpu_index();
    gpuName_ = ncnn::get_gpu_info(gpu).device_name();

    net_ = std::make_unique<ncnn::Net>();
    ncnn::Option& opt = net_->opt;
    opt.use_vulkan_compute = true;
    opt.use_fp16_packed = true;
    opt.use_fp16_storage = true;
    opt.use_fp16_arithmetic = true;
    opt.use_int8_storage = false;
    opt.num_threads = 1;
    net_->set_vulkan_device(gpu);
    net_->register_custom_layer("rife.Warp", CreateWarpLayer);

    const std::string param = modelDir + "/flownet.param", bin = modelDir + "/flownet.bin";
    // Open the files ourselves: ncnn's path overloads use fopen, which on Windows can't open
    // non-ASCII paths (e.g. a user name with accents).
    auto open = [](const std::string& path) {
#ifdef _WIN32
        return _wfopen(std::filesystem::u8path(path).wstring().c_str(), L"rb");
#else
        return std::fopen(path.c_str(), "rb");
#endif
    };
    FILE* fp = open(param);
    const bool paramOk = fp && net_->load_param(fp) == 0;
    if (fp)
        std::fclose(fp);
    if (!paramOk)
        return fail("cannot load " + param);
    fp = open(bin);
    const bool binOk = fp && net_->load_model(fp) == 0;
    if (fp)
        std::fclose(fp);
    if (!binOk)
        return fail("cannot load " + bin);
    w_ = width;
    h_ = height;
    return true;
}

bool FlowNet::run(const float* a, const float* b, float* flow, float* mask)
{
    if (!net_)
        return false;
    // ncnn aligns each channel plane (cstep), so copy plane by plane.
    ncnn::Mat i0(w_, h_, 3), i1(w_, h_, 3);
    for (int c = 0; c < 3; c++) {
        std::memcpy(i0.channel(c), a + (size_t)c * w_ * h_, sizeof(float) * w_ * h_);
        std::memcpy(i1.channel(c), b + (size_t)c * w_ * h_, sizeof(float) * w_ * h_);
    }
    ncnn::Mat ts(w_, h_, 1);
    ts.fill(0.5f);

    ncnn::Extractor ex = net_->create_extractor();
    ex.input("in0", i0);
    ex.input("in1", i1);
    ex.input("in2", ts);
    ncnn::Mat f, m;
    if (ex.extract("327", f) != 0 || ex.extract("332", m) != 0)
        return false;
    if (f.w != w_ || f.h != h_ || f.c != 4 || m.w != w_ || m.h != h_)
        return false;
    copyPlanes(f, flow, 4, w_, h_);
    copyPlanes(m, mask, 1, w_, h_);
    return true;
}

} // namespace sixtyfps
