// A replay chart candle holds only what the tape has played, against the
// production CandleManager and StreamManager (only the WebSocket is stubbed).
//
// The tape is one five-minute period whose third minute makes its high three
// seconds before it closes (LABUSDT, 28 Nov 2026 10:22 UTC: open 0.02960, low
// 0.02958, high 0.03024, close 0.03000). At every clock the forming candle must
// equal the trades played so far:
//   1. while playing, whatever finished minute bars the server sends, and
//      whenever it sends them;
//   2. after a seek into the middle of a minute;
//   3. on a chart opened while the replay is paused, or while it plays;
//   4. after a timeframe switch.
// The history batches below are what the server answers to an as-of request
// (see the corresponding pack seek regression).
#include <span>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "stream_handler.h"
#include "core/candle_manager.h"

static std::vector<nlohmann::json> sent;
extern "C" EMSCRIPTEN_RESULT emscripten_websocket_send_utf8_text(
    EMSCRIPTEN_WEBSOCKET_T, const char* text) {
    sent.push_back(nlohmann::json::parse(text));
    return EMSCRIPTEN_RESULT_SUCCESS;
}
extern "C" EMSCRIPTEN_RESULT emscripten_websocket_get_ready_state(
    EMSCRIPTEN_WEBSOCKET_T, unsigned short* state) {
    *state = 1;
    return EMSCRIPTEN_RESULT_SUCCESS;
}

static int failures = 0;
static void check(bool value, const char* message) {
    if (!value) { std::fprintf(stderr, "FAIL %s\n", message); ++failures; }
}

static constexpr int64_t P = 1795861200000;  // a five-minute boundary
static constexpr int64_t MIN = 60000;

struct Print { int64_t at; double price; double qty; bool buy; };
// Offsets in ms from P. Minute 2 is the minute of the evidence.
static const std::vector<Print> tape = {
    {5000, 0.02962, 100, true},    {40000, 0.02965, 60, false},
    {65000, 0.02961, 80, false},   {110000, 0.02959, 40, true},
    {120500, 0.02960, 10, true},   {130000, 0.02958, 5, false},
    {133000, 0.02961, 7, true},    {150000, 0.02970, 20, true},
    {150400, 0.02968, 9, false},   {177000, 0.03024, 50, true},
    {179000, 0.03000, 8, false},
    {181000, 0.02999, 11, false},  {200000, 0.03090, 70, true},
    {239000, 0.03084, 13, false},
    {250000, 0.03070, 30, false},  {299000, 0.03060, 5, true},
};

static Terminal::Candle bar(int64_t ts, int64_t tf, double price, double volume) {
    return {tf, price, price, price, price, volume, volume, 0, 1, 0, ts, true};
}

// What the trades with time in [from, to] make of the period starting at
// `from`. `open` is the price the period opened at (the close before it).
static Terminal::Candle played(int64_t from, int64_t to, int64_t tf, double open) {
    Terminal::Candle c = bar(from, tf, open, 0);
    c.vbuy = 0; c.tbuy = 0; c.final = false;
    for (const auto& p : tape) {
        const int64_t t = P + p.at;
        if (t < from || t > to) continue;
        c.high = std::max(c.high, p.price);
        c.low = std::min(c.low, p.price);
        c.close = p.price;
        c.volume += p.qty;
        if (p.buy) { c.vbuy += p.qty; c.tbuy++; } else { c.vsell += p.qty; c.tsell++; }
    }
    return c;
}

static bool near(double a, double b) { return std::fabs(a - b) < 1e-9; }
static void same(const CandleManager& cm, const Terminal::Candle& want, const char* what) {
    char line[160];
    if (!cm.has_building_candle()) {
        std::snprintf(line, sizeof line, "%s: no forming candle", what);
        check(false, line);
        return;
    }
    const auto& got = cm.building_candle();
    const bool ok = got.timestamp_ms == want.timestamp_ms && near(got.high, want.high) &&
        near(got.low, want.low) && near(got.close, want.close) && near(got.volume, want.volume) &&
        near(got.vbuy, want.vbuy) && near(got.vsell, want.vsell) &&
        got.tbuy == want.tbuy && got.tsell == want.tsell;
    if (!ok) {
        std::snprintf(line, sizeof line,
            "%s: high %.5f low %.5f close %.5f volume %.0f, played high %.5f low %.5f close %.5f volume %.0f",
            what, got.high, got.low, got.close, got.volume, want.high, want.low, want.close, want.volume);
        check(false, line);
    }
}

static Terminal::Trade trade(const Print& p) { return {p.price, p.qty, P + p.at, p.buy}; }

// History before the period, as the candle tables hold it.
static std::vector<Terminal::Candle> before(int64_t tf_ms, int64_t tf) {
    return {bar(P - 2 * tf_ms, tf, 0.02950, 500), bar(P - tf_ms, tf, 0.02962, 400)};
}
// The server's answer to an as-of request: finished candles, then the period
// the clock is inside holding only what traded before as_of.
static std::vector<Terminal::Candle> as_of_batch(int64_t tf_ms, int64_t tf, int64_t period, int64_t as_of) {
    auto batch = before(tf_ms, tf);
    for (int64_t ts = P; ts < period; ts += tf_ms) batch.push_back(played(ts, ts + tf_ms - 1, tf, 0.02962));
    Terminal::Candle partial = played(period, as_of - 1, tf, 0.02962);
    if (partial.volume > 0) batch.push_back(partial);
    batch.back().as_of_ms = as_of;
    return batch;
}

static const nlohmann::json& last_history_request() {
    static const nlohmann::json none;
    for (auto it = sent.rbegin(); it != sent.rend(); ++it)
        if ((*it)["method"] == "get_historical_candles") return (*it)["data"];
    return none;
}

int main() {
    StreamManager sm(1);

    // 1. Playing on five minutes. The server's finished one-minute bars reach a
    // five-minute chart (they travel on its key); they must never move it.
    {
        const Terminal::Pair pair{"binancef", "labusdt"};
        const StreamKey trades{pair, Terminal::Stream::Trades, 0};
        const StreamKey candles{pair, Terminal::Stream::Candles, 300};
        for (const bool at_open : {true, false}) {
            CandleManager cm(pair, 300, sm);
            cm.subscribe();
            cm.mark_ready_for_replay();
            cm.set_replay_time(P);
            sm.dispatch_candles_impl(candles, before(5 * MIN, 300));
            int64_t sent_through = P - MIN;  // minute bars delivered so far
            for (const auto& p : tape) {
                const int64_t now = P + p.at;
                // The bars the server has released by `now`: at a minute's open
                // (before 2026-11-30) or once it has closed.
                for (int64_t m = sent_through + MIN; (at_open ? m : m + MIN) <= now; m += MIN) {
                    Terminal::Candle full = played(m, m + MIN - 1, 60, 0.02960);
                    full.final = true;
                    if (full.volume > 0) sm.dispatch_candle_impl(candles, full);
                    sent_through = m;
                }
                sm.dispatch_trade_impl(trades, trade(p));
                same(cm, played(P, now, 300, 0.02962),
                     at_open ? "playing, minute bars sent at their open" : "playing, minute bars sent at their close");
            }
        }
    }

    // 2. A seek into the middle of the minute, 30 s in (10:22:30).
    {
        const Terminal::Pair pair{"binancef", "seekusdt"};
        const StreamKey trades{pair, Terminal::Stream::Trades, 0};
        const int64_t T = P + 150000;
        for (const int64_t tf : {int64_t{300}, int64_t{60}}) {
            const StreamKey candles{pair, Terminal::Stream::Candles, tf};
            const int64_t period = T / (tf * 1000) * (tf * 1000);
            CandleManager cm(pair, tf, sm);
            cm.subscribe();
            cm.mark_ready_for_replay();
            cm.reset_for_seek(T);
            check(last_history_request()["end_time"] == T && last_history_request().value("as_of", false),
                  "a seek asks for history as of its target");
            // The server restarts the tape after it answers this request: a
            // print that arrives first is from the position being left (here
            // a seek back from 10:24:10) and must not be kept for the fold.
            sm.dispatch_trade_impl(trades, {0.09000, 1, P + 250000, true});
            sm.dispatch_candles_impl(candles, as_of_batch(tf * 1000, tf, period, T));
            same(cm, played(period, T - 1, tf, 0.02962), "after a seek into the middle of a minute");
            // A print from before the target that was still on the wire.
            sm.dispatch_trade_impl(trades, {0.02000, 999, T - 20000, false});
            same(cm, played(period, T - 1, tf, 0.02962), "a print from before the seek target");
            for (const auto& p : tape) {
                if (P + p.at < T) continue;
                if (P + p.at >= period + tf * 1000) break;
                sm.dispatch_trade_impl(trades, trade(p));
                same(cm, played(period, P + p.at, tf, 0.02962), "playing on from the seek target");
            }
        }
        // A server that does not answer as of the clock sends the whole period.
        // Nothing of it past the target may show.
        const StreamKey candles{pair, Terminal::Stream::Candles, 300};
        CandleManager old_server(pair, 300, sm);
        old_server.subscribe();
        old_server.mark_ready_for_replay();
        old_server.reset_for_seek(T);
        auto batch = before(5 * MIN, 300);
        batch.push_back(played(P, P + 5 * MIN - 1, 300, 0.02962));
        batch.back().final = true;
        sm.dispatch_candles_impl(candles, batch);
        const Terminal::Candle so_far = played(P, T - 1, 300, 0.02962);
        check(old_server.has_building_candle() && old_server.building_candle().high <= so_far.high &&
              old_server.building_candle().low >= so_far.low &&
              old_server.building_candle().volume <= so_far.volume,
              "a whole-period candle from an older server shows nothing past the target");
    }

    // 2b. Two seeks in a row, the second before the first is answered. The
    // first answer arrives late, marked for its own clock. Rebuilding from it
    // would show what has not played (a later clock) or cut a finished minute
    // short (an earlier one): it is dropped, and the answer asked for follows.
    {
        const Terminal::Pair pair{"binancef", "raceusdt"};
        const StreamKey trades{pair, Terminal::Stream::Trades, 0};
        {
            const StreamKey candles{pair, Terminal::Stream::Candles, 300};
            CandleManager cm(pair, 300, sm);
            cm.subscribe();
            cm.mark_ready_for_replay();
            cm.reset_for_seek(P + 250000);  // 10:24:10
            cm.reset_for_seek(P + 150000);  // back to 10:22:30
            sm.dispatch_candles_impl(candles, as_of_batch(5 * MIN, 300, P, P + 250000));
            check(cm.is_loading() && !cm.has_building_candle() && cm.count() == 0,
                  "the answer to an overtaken seek to a later clock is dropped");
            sm.dispatch_candles_impl(candles, as_of_batch(5 * MIN, 300, P, P + 150000));
            same(cm, played(P, P + 149999, 300, 0.02962), "then the answer asked for is taken");
        }
        {
            const StreamKey candles{pair, Terminal::Stream::Candles, 60};
            CandleManager cm(pair, 60, sm);
            cm.subscribe();
            cm.mark_ready_for_replay();
            cm.reset_for_seek(P + 170000);  // 10:22:50
            cm.reset_for_seek(P + 200001);  // on to 10:23:20
            sm.dispatch_candles_impl(candles, as_of_batch(MIN, 60, P + 2 * MIN, P + 170000));
            check(cm.is_loading() && cm.count() == 0,
                  "the answer to an overtaken seek to an earlier clock is dropped");
            sm.dispatch_candles_impl(candles, as_of_batch(MIN, 60, P + 3 * MIN, P + 200001));
            same(cm, played(P + 3 * MIN, P + 200000, 60, 0.02962), "the later seek's minute");
            const Terminal::Candle whole = played(P + 2 * MIN, P + 3 * MIN - 1, 60, 0.02962);
            check(cm.candles().back().timestamp_ms == P + 2 * MIN && near(cm.candles().back().high, whole.high) &&
                  near(cm.candles().back().volume, whole.volume),
                  "the minute before it is whole, not cut at the first seek");
        }
        // A timeframe switch while a seek back is still loading: prints from
        // the position being left are not kept for the fold.
        {
            CandleManager cm(pair, 300, sm);
            cm.subscribe();
            cm.mark_ready_for_replay();
            cm.reset_for_seek(P + 150000);
            cm.change_timeframe(60);
            sm.dispatch_trade_impl(trades, {0.09000, 1, P + 250000, true});
            sm.dispatch_candles_impl(StreamKey{pair, Terminal::Stream::Candles, 60},
                                     as_of_batch(MIN, 60, P + 2 * MIN, P + 150001));
            same(cm, played(P + 2 * MIN, P + 150000, 60, 0.02962), "a switch during a seek back");
        }
    }

    // 3. A chart opened while the replay is paused just after the spike traded
    // (10:22:57), then one opened while it plays.
    {
        const Terminal::Pair pair{"binancef", "openusdt"};
        const StreamKey trades{pair, Terminal::Stream::Trades, 0};
        const StreamKey candles{pair, Terminal::Stream::Candles, 300};
        CandleManager primary(pair, 300, sm);
        primary.subscribe();
        primary.mark_ready_for_replay();
        primary.set_replay_time(P);
        sm.dispatch_candles_impl(candles, before(5 * MIN, 300));
        size_t next = 0;
        for (; next < tape.size() && tape[next].at <= 177000; ++next)
            sm.dispatch_trade_impl(trades, trade(tape[next]));
        const int64_t tape_ms = primary.replay_tape_ms();
        check(tape_ms == P + 177000, "the tape position is the newest print played");

        CandleManager reopened(pair, 300, sm);
        reopened.subscribe();
        reopened.mark_ready_for_replay();
        reopened.join_replay(primary);
        check(last_history_request()["end_time"] == tape_ms + 1 && last_history_request().value("as_of", false),
              "a chart opened mid-replay asks for history as of the tape");
        sm.dispatch_candles_impl(candles, as_of_batch(5 * MIN, 300, P, tape_ms + 1));
        same(reopened, played(P, tape_ms, 300, 0.02962), "a chart reopened while paused");
        same(primary, played(P, tape_ms, 300, 0.02962), "the chart beside it is untouched by that history");

        // Playing: a third chart opens, and prints arrive before its history.
        CandleManager late(pair, 300, sm);
        late.subscribe();
        late.mark_ready_for_replay();
        late.join_replay(primary);
        sm.dispatch_trade_impl(trades, trade(tape[next]));      // 10:22:59
        sm.dispatch_trade_impl(trades, trade(tape[next + 1]));  // 10:23:01
        // The history was read at the join; a print stamped at the tape's own
        // millisecond is in it and must not count twice.
        sm.dispatch_candles_impl(candles, as_of_batch(5 * MIN, 300, P, tape_ms + 1));
        sm.dispatch_trade_impl(trades, {0.03024, 50, tape_ms, true});
        const int64_t now = P + tape[next + 1].at;
        same(late, played(P, now, 300, 0.02962), "a chart opened while playing keeps the prints of its load");
        same(reopened, played(P, now, 300, 0.02962), "the reopened chart plays on");
    }

    // 4. A timeframe switch while playing: one minute to five, and back.
    {
        const Terminal::Pair pair{"binancef", "switchusdt"};
        const StreamKey trades{pair, Terminal::Stream::Trades, 0};
        CandleManager cm(pair, 60, sm);
        cm.subscribe();
        cm.mark_ready_for_replay();
        cm.set_replay_time(P);
        sm.dispatch_candles_impl(StreamKey{pair, Terminal::Stream::Candles, 60}, before(MIN, 60));
        size_t next = 0;
        for (; next < tape.size() && tape[next].at <= 150400; ++next)
            sm.dispatch_trade_impl(trades, trade(tape[next]));
        int64_t tape_ms = cm.replay_tape_ms();
        cm.change_timeframe(300);
        check(last_history_request()["end_time"] == tape_ms + 1 && last_history_request().value("as_of", false),
              "a timeframe switch asks for history as of the tape");
        sm.dispatch_trade_impl(trades, trade(tape[next++]));  // 10:22:57, before the batch
        sm.dispatch_candles_impl(StreamKey{pair, Terminal::Stream::Candles, 300},
                                 as_of_batch(5 * MIN, 300, P, tape_ms + 1));
        same(cm, played(P, P + 177000, 300, 0.02962), "one minute to five");

        tape_ms = cm.replay_tape_ms();
        cm.change_timeframe(60);
        sm.dispatch_trade_impl(trades, trade(tape[next++]));  // 10:22:59, before the batch
        sm.dispatch_candles_impl(StreamKey{pair, Terminal::Stream::Candles, 60},
                                 as_of_batch(MIN, 60, P + 2 * MIN, tape_ms + 1));
        same(cm, played(P + 2 * MIN, P + 179000, 60, 0.02962), "five minutes to one");
    }

    // 4b. An answer that stops at the start of the clock's minute (a pack's
    // one-minute seed, a server holding the range only as parquet). After a
    // seek the tape plays the rest; on a switch or a joining chart nothing
    // does, so the prints already played from there are folded in.
    {
        const Terminal::Pair pair{"binancef", "shortusdt"};
        const StreamKey trades{pair, Terminal::Stream::Trades, 0};
        CandleManager cm(pair, 60, sm);
        cm.subscribe();
        cm.mark_ready_for_replay();
        cm.set_replay_time(P);
        sm.dispatch_candles_impl(StreamKey{pair, Terminal::Stream::Candles, 60}, before(MIN, 60));
        size_t next = 0;
        for (; next < tape.size() && tape[next].at <= 150400; ++next)
            sm.dispatch_trade_impl(trades, trade(tape[next]));

        CandleManager joined(pair, 300, sm);
        joined.subscribe();
        joined.mark_ready_for_replay();
        joined.join_replay(cm);
        cm.change_timeframe(300);
        sm.dispatch_trade_impl(trades, trade(tape[next++]));  // 10:22:57, before the batch
        sm.dispatch_candles_impl(StreamKey{pair, Terminal::Stream::Candles, 300},
                                 as_of_batch(5 * MIN, 300, P, P + 2 * MIN));
        same(cm, played(P, P + 177000, 300, 0.02962), "a switch answered only to the minute");
        same(joined, played(P, P + 177000, 300, 0.02962), "a joining chart answered only to the minute");
        sm.dispatch_trade_impl(trades, {0.02961, 7, P + 133000, true});  // already counted
        sm.dispatch_trade_impl(trades, trade(tape[next++]));
        same(cm, played(P, P + 179000, 300, 0.02962), "and it plays on, counting no print twice");
        same(joined, played(P, P + 179000, 300, 0.02962), "the joining chart too");
    }

    // 4c. A replay with no anchor whose start is not on a minute (10:22:30):
    // the server opens its tape before the start (10:22:01). The first page is
    // whole periods, asked the old way. A switch asks as of the tape, never
    // the start, and before the first print there is no clock to ask as of.
    {
        const Terminal::Pair pair{"binancef", "earlyusdt"};
        const StreamKey trades{pair, Terminal::Stream::Trades, 0};
        const int64_t start = P + 150000;
        CandleManager cm(pair, 300, sm);
        cm.subscribe();
        cm.mark_ready_for_replay();
        cm.set_replay_time(start, false);
        check(!cm.replay_tape_known(), "nothing knows where the tape is before its first print");
        auto page = before(5 * MIN, 300);
        page.push_back(played(P, P + 5 * MIN - 1, 300, 0.02962));
        page.back().final = true;
        sm.dispatch_candles_impl(StreamKey{pair, Terminal::Stream::Candles, 300}, page);
        cm.change_timeframe(900);
        check(last_history_request()["end_time"] == start + 1 && !last_history_request().contains("as_of"),
              "a switch before the first print asks the old way");
        cm.change_timeframe(300);
        sm.dispatch_candles_impl(StreamKey{pair, Terminal::Stream::Candles, 300}, page);
        sm.dispatch_trade_impl(trades, {0.02958, 5, P + 130000, false});
        sm.dispatch_trade_impl(trades, {0.02961, 7, P + 133000, true});
        check(cm.replay_tape_known() && cm.replay_tape_ms() == P + 133000, "the tape is where its last print is");
        cm.change_timeframe(60);
        check(last_history_request()["end_time"] == P + 133001 && last_history_request().value("as_of", false),
              "a switch asks as of the tape, which is before the start");
        sm.dispatch_candles_impl(StreamKey{pair, Terminal::Stream::Candles, 60},
                                 as_of_batch(MIN, 60, P + 2 * MIN, P + 133001));
        same(cm, played(P + 2 * MIN, P + 133000, 60, 0.02962), "and shows nothing the tape has not reached");
    }

    // 5. A replay that opens mid-minute (an anchor at 10:22:30). Its first
    // page is not waited for: when the tape reaches the chart first, the page
    // joins what has played, and a later page of older history changes nothing.
    {
        const Terminal::Pair pair{"binancef", "anchorusdt"};
        const StreamKey trades{pair, Terminal::Stream::Trades, 0};
        const StreamKey candles{pair, Terminal::Stream::Candles, 300};
        const int64_t T = P + 150000;
        CandleManager cm(pair, 300, sm);
        cm.subscribe();
        cm.mark_ready_for_replay();
        cm.set_replay_time(T);
        size_t next = 0;
        while (tape[next].at < 150000) ++next;
        sm.dispatch_trade_impl(trades, trade(tape[next++]));  // 10:22:30.0
        sm.dispatch_trade_impl(trades, trade(tape[next++]));  // 10:22:30.4
        sm.dispatch_candles_impl(candles, as_of_batch(5 * MIN, 300, P, T));
        same(cm, played(P, P + 150400, 300, 0.02962), "the first page arriving after the tape opened");
        sm.dispatch_trade_impl(trades, trade(tape[next++]));  // 10:22:57
        // Scroll-back: older candles, no clock.
        sm.dispatch_candles_impl(candles, std::vector<Terminal::Candle>{
            bar(P - 4 * 5 * MIN, 300, 0.02940, 300), bar(P - 3 * 5 * MIN, 300, 0.02945, 300)});
        sm.dispatch_trade_impl(trades, {0.02000, 999, T - 20000, false});  // still before the first page's clock
        same(cm, played(P, P + 177000, 300, 0.02962), "a page of older history leaves the clock's candle alone");
        check(cm.count() == 4, "the older page is prepended");
    }

    // 6. A skip back inside a pack. The engine re-delivers the recording from
    // its opening: the cutoff's period is rebuilt from its start, and prints
    // of the periods before it do not count a second time.
    {
        const Terminal::Pair pair{"binancef", "rewindusdt"};
        const StreamKey trades{pair, Terminal::Stream::Trades, 0};
        const StreamKey candles{pair, Terminal::Stream::Candles, 300};
        const int64_t T = P + 150000, cutoff = P + 140000;
        CandleManager cm(pair, 300, sm);
        cm.subscribe();
        cm.mark_ready_for_replay();
        cm.reset_for_seek(T);
        sm.dispatch_candles_impl(candles, as_of_batch(5 * MIN, 300, P, T));
        for (const auto& p : tape)
            if (p.at >= 150000 && p.at <= 181000) sm.dispatch_trade_impl(trades, trade(p));
        cm.trim_candles_after(cutoff);
        const double before_volume = cm.candles().back().volume;
        sm.dispatch_trade_impl(trades, {0.02955, 77, P - 10000, true});  // the period before
        for (const auto& p : tape)
            if (P + p.at <= cutoff) sm.dispatch_trade_impl(trades, trade(p));
        same(cm, played(P, cutoff, 300, 0.02962), "after a skip back, the recording played again from its opening");
        check(cm.candles().back().timestamp_ms == P - 5 * MIN && cm.candles().back().volume == before_volume,
              "prints of a finished period are not counted a second time");
    }

    if (failures) {
        std::fprintf(stderr, "%d replay candle clock checks failed\n", failures);
        return 1;
    }
    std::puts("replay candle clock passed");
    return 0;
}
