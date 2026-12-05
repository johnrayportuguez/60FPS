// Milestone 1 go/no-go benchmark: how fast can RIFE generate in-between frames
// on this machine at typical video resolutions?
//
//   sixtyfps_bench                      synthetic frames, all resolutions/presets
//   sixtyfps_bench a.png b.png out.png  interpolate a real pair (t=0.5), save result, time it

#include "Interpolator.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

using namespace sixtyfps;
using Clock = std::chrono::steady_clock;

static std::string exeDir(const char* argv0)
{
    std::string p = argv0;
    size_t slash = p.find_last_of("/\\");
    return slash == std::string::npos ? std::string(".") : p.substr(0, slash);
}

// A frame with a few shapes moving horizontally, so the flow network has real work to do.
static std::vector<uint8_t> synthFrame(int w, int h, float shift)
{
    std::vector<uint8_t> img((size_t)w * h * 3);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint8_t* p = &img[((size_t)y * w + x) * 3];
            float fx = (x + shift) / w, fy = (float)y / h;
            p[0] = (uint8_t)(127 + 127 * std::sin(fx * 25.f));
            p[1] = (uint8_t)(127 + 127 * std::sin(fy * 17.f + fx * 5.f));
            p[2] = (uint8_t)(255 * fy);
            float cx = w * 0.3f + shift * 3.f, cy = h * 0.5f, r = h * 0.15f;
            if ((x - cx) * (x - cx) + (y - cy) * (y - cy) < r * r)
                p[0] = p[1] = p[2] = 250;
        }
    }
    return img;
}

struct Stats { double avg, min, p95; };

static Stats timeIt(Interpolator& interp, const uint8_t* a, const uint8_t* b, uint8_t* out, int w, int h, int iters)
{
    for (int i = 0; i < 3; i++) // warm-up: pipeline creation, allocator growth
        interp.interpolate(a, b, w, h, 0.5f, out);
    std::vector<double> ms;
    for (int i = 0; i < iters; i++) {
        float t = 0.2f + 0.6f * (float)i / iters; // vary t like the real pacer would
        auto t0 = Clock::now();
        interp.interpolate(a, b, w, h, t, out);
        ms.push_back(std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
    }
    std::sort(ms.begin(), ms.end());
    double sum = 0;
    for (double v : ms) sum += v;
    return {sum / ms.size(), ms.front(), ms[(size_t)(ms.size() * 0.95)]};
}

int main(int argc, char** argv)
{
    const std::string dir = exeDir(argv[0]);
    configureVulkanDriver(dir);
    const std::string modelDir = dir + "/models/rife-v4.6";

    if (argc == 4) {
        int w, h, c, w2, h2;
        uint8_t* a = stbi_load(argv[1], &w, &h, &c, 3);
        uint8_t* b = stbi_load(argv[2], &w2, &h2, &c, 3);
        if (!a || !b || w != w2 || h != h2) {
            fprintf(stderr, "Could not load two images of the same size\n");
            return 1;
        }
        Interpolator interp;
        std::string err;
        if (!interp.init(modelDir, Quality::Quality, &err)) {
            fprintf(stderr, "%s\n", err.c_str());
            return 1;
        }
        std::vector<uint8_t> out((size_t)w * h * 3);
        Stats s = timeIt(interp, a, b, out.data(), w, h, 10);
        interp.interpolate(a, b, w, h, 0.5f, out.data());
        stbi_write_png(argv[3], w, h, 3, out.data(), w * 3);
        printf("%dx%d on %s: avg %.1f ms, wrote %s\n", w, h, interp.gpuName().c_str(), s.avg, argv[3]);
        stbi_image_free(a);
        stbi_image_free(b);
        return 0;
    }

    struct Res { int w, h; const char* name; };
    const Res resolutions[] = {{256, 144, "144p"}, {854, 480, "480p"}, {1280, 720, "720p"}, {1920, 1080, "1080p"}};
    const struct { Quality q; const char* name; } presets[] = {
        {Quality::Performance, "Performance (half-res flow)"},
        {Quality::Quality, "Quality (full-res flow)"}};

    // Per-second interpolation load at a 60 Hz display:
    //   24 fps source -> 4 of every 5 output frames are generated = 48/s (20.8 ms budget)
    //   30 fps source -> every other output frame is generated   = 30/s (33.3 ms budget)
    printf("%-30s %-6s %8s %8s %8s   %-9s %-9s\n", "preset", "res", "avg ms", "min ms", "p95 ms", "24->60", "30->60");
    for (auto& p : presets) {
        Interpolator interp;
        std::string err;
        if (!interp.init(modelDir, p.q, &err)) {
            fprintf(stderr, "%s\n", err.c_str());
            return 1;
        }
        static bool printedGpu = false;
        if (!printedGpu) {
            printf("GPU: %s\n", interp.gpuName().c_str());
            printedGpu = true;
        }
        for (auto& r : resolutions) {
            auto a = synthFrame(r.w, r.h, 0.f);
            auto b = synthFrame(r.w, r.h, 24.f);
            std::vector<uint8_t> out((size_t)r.w * r.h * 3);
            Stats s = timeIt(interp, a.data(), b.data(), out.data(), r.w, r.h, 20);
            auto verdict = [&](double budgetMs) { return s.p95 <= budgetMs ? "OK" : "too slow"; };
            printf("%-30s %-6s %8.1f %8.1f %8.1f   %-9s %-9s\n", p.name, r.name, s.avg, s.min, s.p95,
                   verdict(1000.0 / 48), verdict(1000.0 / 30));
            fflush(stdout);
        }
    }
    return 0;
}
