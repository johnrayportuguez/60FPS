// Command-line front end for the engine (testing / debugging).
//
//   sixtyfps_mac --list                     list windows
//   sixtyfps_mac --app "QuickTime Player"   interpolate the largest window of that app
//   sixtyfps_mac --window 1234              interpolate a window by id
// Options: --legacy-capture, --no-interp, --flow 640x384|480x288, --capturable, --dump DIR.
// While running, type i+Enter to toggle interpolation, q+Enter to quit.

#import <AppKit/AppKit.h>
#include <cstdio>
#include <strings.h>

#include "Engine.h"

using namespace sixtyfps;

int main(int argc, const char* argv[])
{
    @autoreleasepool {
        const char* app = nullptr;
        const char* dumpDir = nullptr;
        uint64_t wid = 0;
        bool list = false;
        EngineOptions opts;
        for (int i = 1; i < argc; i++) {
            std::string a = argv[i];
            if (a == "--list") list = true;
            else if (a == "--app" && i + 1 < argc) app = argv[++i];
            else if (a == "--window" && i + 1 < argc) wid = strtoull(argv[++i], nullptr, 10);
            else if (a == "--flow" && i + 1 < argc) {
                std::string f = argv[++i];
                opts.quality = f == "640x384" ? MotionQuality::Balanced : f == "480x288" ? MotionQuality::Performance : MotionQuality::Auto;
            }
            else if (a == "--legacy-capture") opts.legacyCapture = true;
            else if (a == "--no-interp") opts.interpolate = false;
            else if (a == "--capturable") opts.capturable = true;
            else if (a == "--dump" && i + 1 < argc) dumpDir = argv[++i];
            else {
                fprintf(stderr, "usage: %s --list | --app NAME | --window ID [--legacy-capture] [--no-interp] "
                                "[--flow 640x384|480x288] [--capturable] [--dump DIR]\n", argv[0]);
                return 2;
            }
        }
        if (!HasCapturePermission()) {
            RequestCapturePermission();
            fprintf(stderr, "Screen Recording permission is needed. Allow it in System Settings > Privacy & Security > "
                            "Screen Recording for the app running this program, then run it again.\n");
            return 1;
        }
        auto windows = ListWindows();
        if (list) {
            printf("%-8s %-28s %-11s %s\n", "id", "app", "size", "title");
            for (auto& w : windows)
                printf("%-8llu %-28.28s %4dx%-6d %s\n", (unsigned long long)w.id, w.app.c_str(), w.width, w.height, w.title.c_str());
            return 0;
        }
        if (!wid && app) { // largest window of that app
            int best = 0;
            for (auto& w : windows)
                if (strcasestr(w.app.c_str(), app) && w.width * w.height > best) {
                    best = w.width * w.height;
                    wid = w.id;
                }
        }
        if (!wid) {
            fprintf(stderr, "No matching window. Use --list to see windows.\n");
            return 1;
        }

        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        static auto engine = Engine::Create();
        engine->setOnTargetClosed([] {
            printf("Target window closed — exiting.\n");
            exit(0);
        });
        std::string err;
        if (!engine->start(wid, opts, &err)) {
            fprintf(stderr, "%s\n", err.c_str());
            return 1;
        }
        auto t = engine->target();
        printf("Interpolating \"%s\" (%s): %s\n", t.app.c_str(), t.title.c_str(), engine->description().c_str());
        printf("Interpolation %s. Type i+Enter to toggle, q+Enter to quit.\n", opts.interpolate ? "ON" : "OFF");

        [NSTimer scheduledTimerWithTimeInterval:1.0 repeats:YES block:^(NSTimer*) {
            EngineStats s = engine->takeStats();
            printf("source %2d fps (detected %4.1f) | output %2d fps, %2d distinct | motion %4.1f ms, %d late, %d skipped | %s\n",
                   s.sourceFrames, s.detectedFps, s.outputFrames, s.distinctFrames, s.motionMs, s.late, s.skipped,
                   !s.overlayVisible ? "overlay hidden" : (s.interpolating ? "interpolating" : "passthrough"));
            fflush(stdout);
        }];
        if (dumpDir) {
            std::string dir = dumpDir;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(),
                           ^{ engine->dumpFrames(dir); });
        }
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            char line[64];
            while (fgets(line, sizeof line, stdin)) {
                if (line[0] == 'q')
                    exit(0);
                if (line[0] == 'i')
                    dispatch_async(dispatch_get_main_queue(), ^{
                        engine->setInterpolation(!engine->interpolation());
                        printf("Interpolation %s\n", engine->interpolation() ? "ON" : "OFF");
                    });
            }
        });
        [NSApp run];
    }
    return 0;
}
