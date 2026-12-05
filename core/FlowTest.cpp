// Checks the hybrid motion path against full RIFE:
//   sixtyfps_flowtest A.png B.png [out.png]
// Estimates flow+mask with FlowNet at 480x288, warps/blends the full-resolution frames at t=0.5 on
// the CPU (same maths as the GPU shaders), and compares with RIFE's own t=0.5 frame (Interpolator).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "FlowNet.h"
#include "Interpolator.h"

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

using namespace sixtyfps;

static float sampleBilinear(const uint8_t* img, int w, int h, float x, float y, int c)
{
    x = std::fmin(std::fmax(x, 0.f), w - 1.f);
    y = std::fmin(std::fmax(y, 0.f), h - 1.f);
    const int x0 = (int)x, y0 = (int)y, x1 = std::min(x0 + 1, w - 1), y1 = std::min(y0 + 1, h - 1);
    const float fx = x - x0, fy = y - y0;
    auto p = [&](int xx, int yy) { return (float)img[((size_t)yy * w + xx) * 3 + c]; };
    return (p(x0, y0) * (1 - fx) + p(x1, y0) * fx) * (1 - fy) + (p(x0, y1) * (1 - fx) + p(x1, y1) * fx) * fy;
}

static float samplePlane(const float* p, int w, int h, float x, float y)
{
    x = std::fmin(std::fmax(x, 0.f), w - 1.f);
    y = std::fmin(std::fmax(y, 0.f), h - 1.f);
    const int x0 = (int)x, y0 = (int)y, x1 = std::min(x0 + 1, w - 1), y1 = std::min(y0 + 1, h - 1);
    const float fx = x - x0, fy = y - y0;
    auto v = [&](int xx, int yy) { return p[(size_t)yy * w + xx]; };
    return (v(x0, y0) * (1 - fx) + v(x1, y0) * fx) * (1 - fy) + (v(x0, y1) * (1 - fx) + v(x1, y1) * fx) * fy;
}

int main(int argc, char** argv)
{
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s A.png B.png [out.png]\n", argv[0]);
        return 2;
    }
    std::string exeDir = argv[0];
    exeDir = exeDir.find_last_of("/\\") == std::string::npos ? "." : exeDir.substr(0, exeDir.find_last_of("/\\"));
    configureVulkanDriver(exeDir);

    int w, h, n, w2, h2;
    uint8_t* a = stbi_load(argv[1], &w, &h, &n, 3);
    uint8_t* b = stbi_load(argv[2], &w2, &h2, &n, 3);
    if (!a || !b || w != w2 || h != h2) {
        std::fprintf(stderr, "cannot load two images of the same size\n");
        return 1;
    }
    const int fw = 480, fh = 288;
    FlowNet net;
    std::string err;
    if (!net.init(exeDir + "/models/rife-v4.6", fw, fh, &err)) {
        std::fprintf(stderr, "FlowNet: %s\n", err.c_str());
        return 1;
    }
    std::printf("GPU: %s\n", net.gpuName().c_str());

    // Downscale (bilinear, stretched to the model size like the GPU path) to planar RGB 0..1.
    std::vector<float> sa(3 * fw * fh), sb(3 * fw * fh);
    for (int y = 0; y < fh; y++)
        for (int x = 0; x < fw; x++) {
            const float sx = (x + 0.5f) * w / fw - 0.5f, sy = (y + 0.5f) * h / fh - 0.5f;
            for (int c = 0; c < 3; c++) {
                sa[(size_t)c * fw * fh + y * fw + x] = sampleBilinear(a, w, h, sx, sy, c) / 255.f;
                sb[(size_t)c * fw * fh + y * fw + x] = sampleBilinear(b, w, h, sx, sy, c) / 255.f;
            }
        }
    std::vector<float> flow(4 * fw * fh), mask(fw * fh);
    net.run(sa.data(), sb.data(), flow.data(), mask.data()); // warm-up (pipeline creation)
    const auto t0 = std::chrono::steady_clock::now();
    const int iters = 10;
    for (int i = 0; i < iters; i++)
        if (!net.run(sa.data(), sb.data(), flow.data(), mask.data())) {
            std::fprintf(stderr, "FlowNet::run failed\n");
            return 1;
        }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / iters;
    std::printf("motion %dx%d: %.1f ms\n", fw, fh, ms);

    // Full-resolution warp + blend at t = 0.5 (flow is in flow-model pixels).
    const size_t plane = (size_t)fw * fh;
    std::vector<uint8_t> hyb((size_t)w * h * 3);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const float fx = (x + 0.5f) * fw / w - 0.5f, fy = (y + 0.5f) * fh / h - 0.5f;
            const float f0x = samplePlane(&flow[0], fw, fh, fx, fy) * w / fw;
            const float f0y = samplePlane(&flow[plane], fw, fh, fx, fy) * h / fh;
            const float f1x = samplePlane(&flow[2 * plane], fw, fh, fx, fy) * w / fw;
            const float f1y = samplePlane(&flow[3 * plane], fw, fh, fx, fy) * h / fh;
            const float m = samplePlane(mask.data(), fw, fh, fx, fy);
            for (int c = 0; c < 3; c++) {
                const float v = sampleBilinear(a, w, h, x + f0x, y + f0y, c) * m
                              + sampleBilinear(b, w, h, x + f1x, y + f1y, c) * (1 - m);
                hyb[((size_t)y * w + x) * 3 + c] = (uint8_t)std::fmin(std::fmax(v + 0.5f, 0.f), 255.f);
            }
        }

    Interpolator full;
    double psnrVsFull = -1, psnrVsBlend = 0;
    std::vector<uint8_t> ref((size_t)w * h * 3);
    if (full.init(exeDir + "/models/rife-v4.6", Quality::Performance, &err) &&
        full.interpolate(a, b, w, h, 0.5f, ref.data())) {
        double se = 0;
        for (size_t i = 0; i < ref.size(); i++)
            se += (hyb[i] - ref[i]) * (double)(hyb[i] - ref[i]);
        psnrVsFull = 10 * std::log10(255.0 * 255.0 / (se / ref.size() + 1e-9));
    }
    double se = 0; // vs a plain 50/50 crossfade, to show motion is actually being used
    for (size_t i = 0; i < ref.size(); i++) {
        const double blend = (a[i] + b[i]) * 0.5;
        se += (hyb[i] - blend) * (hyb[i] - blend);
    }
    psnrVsBlend = 10 * std::log10(255.0 * 255.0 / (se / ref.size() + 1e-9));
    std::printf("hybrid vs full RIFE: %.1f dB   hybrid vs crossfade: %.1f dB\n", psnrVsFull, psnrVsBlend);
    if (argc > 3)
        stbi_write_png(argv[3], w, h, 3, hyb.data(), w * 3);
    return psnrVsFull >= 0 && psnrVsFull < 25 ? 1 : 0;
}
