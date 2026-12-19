#pragma once
// ═══════════════════════════════════════════════════════════════════════════════
// candle_refetch.h - repairing a stretch the live candle feed missed.
//
// Four things leave a hole in live candles: a hidden window's dispatch queue
// dropping its oldest trades and candle updates, the socket going down, a
// planned hub restart, and a replay (LivePause, below). The repair asks every
// open chart for its newest
// candles and merges them in place (CandleManager::request_recent), so the
// count must reach back to where the hole began.
//
// That count is decided when the request goes out, never when the loss was
// noticed. A hidden window notices a drop within a minute but only asks once
// it is shown again, perhaps half an hour later: a count sized at detection
// ("gap start to now", plus 3) then fetched the newest candles and missed the
// hole entirely. The same mistake made a restart's second pass, 4 minutes
// after reconnecting, miss a 1 minute outage on a 1m chart.
//
// Times are milliseconds on one monotonic clock (emscripten_get_now in the
// app). Pure, so tests/native/candle_refetch_test.cpp can drive it.
// ═══════════════════════════════════════════════════════════════════════════════

#include <algorithm>
#include <cstddef>

namespace candle_refetch {

class Plan {
public:
    // Candles may be missing from from_ms on. Ask once after first_delay_ms
    // (what the server already holds) and again after second_delay_ms (what
    // it has yet to store: the newest sub-minute seconds, or a restart's
    // kline rebuild). While a pass is pending the earliest start wins, the
    // first pass moves to the newest loss and the second never comes sooner.
    void schedule(double from_ms, double now_ms, double first_delay_ms, double second_delay_ms) {
        from_ms_ = pending() ? std::min(from_ms_, from_ms) : from_ms;
        at_ms_[0] = now_ms + first_delay_ms;
        at_ms_[1] = std::max(at_ms_[1], now_ms + second_delay_ms);
    }

    bool pending() const { return at_ms_[0] > 0 || at_ms_[1] > 0; }

    // True when a pass is due, with where the hole began. Passes due together
    // (both, after a long hidden spell) are one request: two would ask for
    // the same candles twice. The start is kept until no pass is left.
    bool take_due(double now_ms, double& from_ms) {
        bool due = false;
        for (double& at : at_ms_) {
            if (at > 0 && now_ms >= at) {
                at = 0;
                due = true;
            }
        }
        if (!due) return false;
        from_ms = from_ms_;
        if (!pending()) from_ms_ = 0;
        return true;
    }

    // Candles that reach from from_ms to now on a timeframe, plus 3 for the
    // partial periods at each edge, at most cap.
    static std::size_t count(double from_ms, double now_ms, double tf_ms, std::size_t cap) {
        const double span_ms = std::max(0.0, now_ms - from_ms);
        const auto periods = static_cast<std::size_t>(span_ms / std::max(tf_ms, 1.0));
        return std::min(periods + 3, cap);
    }

private:
    double from_ms_ = 0;
    double at_ms_[2] = {0, 0};
};

// A replay suspends live subscriptions. Refetch the missing span on
// return even if the underlying connection stayed open.
class LivePause {
public:
    // Live stopped at now_ms. A second stop before a return keeps the first:
    // live has been off since then.
    void begin(double now_ms) {
        if (since_ms_ <= 0) since_ms_ = now_ms;
    }

    bool paused() const { return since_ms_ > 0; }

    // Live is back: hand the stretch since the stop to the plan. False when
    // live was not paused, so nothing was missed.
    bool end(Plan& plan, double now_ms, double first_delay_ms, double second_delay_ms) {
        if (since_ms_ <= 0) return false;
        plan.schedule(since_ms_, now_ms, first_delay_ms, second_delay_ms);
        since_ms_ = 0;
        return true;
    }

private:
    double since_ms_ = 0;
};

}  // namespace candle_refetch
