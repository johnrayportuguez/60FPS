#pragma once

#include <algorithm>
#include <cmath>
#include <deque>
#include <vector>

namespace sixtyfps {

// Puts captured source frames on a smooth, regular timeline.
//
// Why: a player showing 24 fps video on a 60 Hz display presents frames in a 2-3-2-3 vsync
// cadence, so captured frames arrive 33 / 50 ms apart. Playing interpolated pairs at their
// arrival times would reproduce that judder. Instead, each frame k gets a scheduled start
//     start_k = start_{k-1} + interval
// that is nudged slowly toward (arrival_k + latency) to follow drift, and resynchronised after
// pauses or seeks. The pair (k-1, k) plays from start_k (t=0, frame k-1) to start_k + interval
// (t=1, frame k). `latency` is one source interval, which also covers motion estimation time.
class FramePacer {
public:
    // Returns the scheduled start time (seconds, same clock as `arrival`) for the pair ending
    // at this frame.
    double onSourceFrame(double arrival)
    {
        if (lastArrival_ > 0) {
            const double d = arrival - lastArrival_;
            if (d > 0.004 && d < 0.25) {
                deltas_.push_back(d);
                if (deltas_.size() > 24)
                    deltas_.pop_front();
            }
        }
        const bool gap = lastArrival_ <= 0 || arrival - lastArrival_ > 3 * interval();
        lastArrival_ = arrival;

        const double iv = interval();
        const double target = arrival + iv; // one source frame of latency
        if (gap || lastStart_ <= 0) {
            lastStart_ = target;
        } else {
            const double predicted = lastStart_ + iv;
            const double err = target - predicted;
            lastStart_ = std::fabs(err) > iv ? target : predicted + 0.08 * err;
        }
        return lastStart_;
    }

    // Average source frame interval with outliers removed. The mean (not the median) is what
    // recovers 41.7 ms from a 33/50 ms cadence.
    double interval() const
    {
        if (deltas_.size() < 3)
            return 1.0 / 30.0;
        std::vector<double> v(deltas_.begin(), deltas_.end());
        std::sort(v.begin(), v.end());
        const double med = v[v.size() / 2];
        double sum = 0;
        int n = 0;
        for (double d : v)
            if (d < med * 2.5) { // drop gaps from skipped / paused frames
                sum += d;
                n++;
            }
        return std::clamp(sum / n, 1.0 / 120.0, 1.0 / 10.0);
    }

    double sourceFps() const { return 1.0 / interval(); }

private:
    std::deque<double> deltas_;
    double lastArrival_ = 0;
    double lastStart_ = 0;
};

// Interpolation position of a pair that starts at `start` and lasts `interval`.
inline double PairPhase(double displayTime, double start, double interval)
{
    return std::clamp((displayTime - start) / interval, 0.0, 1.0);
}

} // namespace sixtyfps
