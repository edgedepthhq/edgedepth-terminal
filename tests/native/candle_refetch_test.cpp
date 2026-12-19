// Compute the requested history span when the tab becomes visible, since
// the missing interval may have grown since the first dropped message.
#include "core/candle_refetch.h"

#include <cstdio>
#include <cstdlib>

static void check(bool ok, const char* what) {
    if (!ok) { std::fprintf(stderr, "FAIL %s\n", what); std::exit(1); }
}

static constexpr double kMinute = 60000.0;
static constexpr std::size_t kCap = 2880;  // CandleManager::INITIAL_PRELOAD_CANDLES

// The candles a request of `count` covers, back from now, reach `from_ms`.
static bool reaches(double from_ms, double now_ms, double tf_ms) {
    const auto n = candle_refetch::Plan::count(from_ms, now_ms, tf_ms, kCap);
    return static_cast<double>(n) * tf_ms >= now_ms - from_ms;
}

int main() {
    using candle_refetch::Plan;
    const double t0 = 100000.0;  // page clock when the window stopped draining
    double from = 0;

    {
        // Hidden: the drop is noticed 11 minutes in, the window is shown at 30.
        Plan plan;
        const double noticed = t0 + 11 * kMinute;
        plan.schedule(t0, noticed, 2000, 30000);
        check(plan.pending(), "a drop leaves a pass pending");
        check(!plan.take_due(noticed + 1000, from), "nothing is due before the first delay");
        const double shown = t0 + 30 * kMinute;
        check(plan.take_due(shown, from), "the window asks once it is shown");
        check(from == t0, "the request starts where the window stopped draining");
        check(reaches(from, shown, kMinute), "1m: the request reaches the hole");
        check(Plan::count(from, shown, kMinute, kCap) == 33, "1m: 30 minutes plus 3 edge candles");
        // The old count, the span at detection plus 3, fetched 14 candles back
        // from the moment the window was shown: 10:38 onwards, past the hole.
        check(14 * kMinute < shown - t0, "the detection-time count could not reach");
        check(reaches(from, shown, 1000.0), "1s: the request reaches the hole");
        check(!plan.pending(), "both passes were one request");
        check(!plan.take_due(shown + 60 * kMinute, from), "nothing is asked twice");
    }

    {
        // More drops while a pass is pending: the earliest start wins.
        Plan plan;
        plan.schedule(t0, t0 + 6 * kMinute, 2000, 30000);
        plan.schedule(t0 + 20 * kMinute, t0 + 21 * kMinute, 2000, 30000);
        check(plan.take_due(t0 + 40 * kMinute, from), "the later drop's pass is due");
        check(from == t0, "a later drop never moves the start forward");
    }

    {
        // The first pass keeps the start for the second, then lets it go.
        Plan plan;
        plan.schedule(t0, t0 + 1000, 2000, 30000);
        check(plan.take_due(t0 + 3000, from) && from == t0, "first pass");
        check(plan.pending(), "the second pass is still to come");
        check(!plan.take_due(t0 + 20000, from), "the second pass waits for its delay");
        check(plan.take_due(t0 + 31000, from) && from == t0, "second pass, same start");
        check(!plan.pending(), "nothing left");
        // A new loss after that starts afresh, not at the old hole.
        plan.schedule(t0 + 50 * kMinute, t0 + 51 * kMinute, 2000, 30000);
        check(plan.take_due(t0 + 52 * kMinute, from) && from == t0 + 50 * kMinute,
              "a new loss is dated by itself");
    }

    {
        // Planned restart, 1 minute down. The second pass 4 minutes after the
        // reconnect waits for the kline rebuild; it must still reach the outage.
        Plan plan;
        const double back = t0 + kMinute;
        plan.schedule(t0, back, 2000, 240000);
        check(plan.take_due(back + 2000, from) && reaches(from, back + 2000, kMinute), "restart first pass");
        const double second = back + 240000;
        check(plan.take_due(second, from) && reaches(from, second, kMinute), "restart second pass reaches the outage");
        // Sized from the outage alone (1 + 3 candles) it covered only the last 4 minutes.
        check(4 * kMinute < second - t0, "the outage-sized count could not reach");
    }

    {
        // A drop during a restart's wait never brings the kline pass forward.
        Plan plan;
        plan.schedule(t0, t0, 2000, 240000);
        plan.schedule(t0 + 500, t0 + 1000, 2000, 30000);
        check(plan.take_due(t0 + 5000, from), "the first pass");
        check(!plan.take_due(t0 + 35000, from), "the drop's 30 s pass does not replace the kline pass");
        check(plan.take_due(t0 + 240000, from) && from == t0, "the kline pass, from the earliest start");
    }

    {
        // Live was paused for 28 minutes. The return schedules a pass
        // at once that reaches back to the pause.
        using candle_refetch::LivePause;
        Plan plan;
        LivePause pause;
        check(!pause.end(plan, t0, 0, 30000) && !plan.pending(), "a return with no pause asks nothing");
        pause.begin(t0);
        check(pause.paused(), "entering a replay pauses live");
        // A second replay before any return keeps the first stop.
        pause.begin(t0 + 5 * kMinute);
        const double back = t0 + 28 * kMinute;
        check(pause.end(plan, back, 0, 30000), "the return schedules the repair");
        check(!pause.paused(), "the return ends the pause");
        check(plan.take_due(back, from), "the first pass is due at once");
        check(from == t0, "it reaches back to the first stop, not the second");
        check(reaches(from, back, kMinute), "1m: the request covers the replay's span");
        check(Plan::count(from, back, kMinute, kCap) == 31, "1m: 28 minutes plus 3 edge candles");
        check(plan.take_due(back + 30000, from) && from == t0, "the second pass, same start");
        // The next replay is dated by itself.
        pause.begin(t0 + 60 * kMinute);
        check(pause.end(plan, t0 + 70 * kMinute, 0, 30000) && plan.take_due(t0 + 70 * kMinute, from) &&
              from == t0 + 60 * kMinute, "a later replay starts its own repair");
    }

    {
        check(Plan::count(t0, t0, kMinute, kCap) == 3, "no span: the 3 edge candles");
        check(Plan::count(t0, t0 - 5000, kMinute, kCap) == 3, "a start after now reads as no span");
        check(Plan::count(0, 1e12, kMinute, kCap) == kCap, "capped at the preload size");
        check(Plan::count(t0, t0 + 10000, 0.0, kCap) == kCap, "a zero timeframe cannot divide by zero");
    }

    std::printf("candle_refetch_test: ok\n");
    return 0;
}
