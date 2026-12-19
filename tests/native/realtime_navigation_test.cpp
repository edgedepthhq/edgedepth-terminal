#include "ui/realtime_navigation.h"
#include "core/realtime_quotes.h"
#include <cstdio>
#include <cmath>
int main() {
    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        if (!ok) { std::fprintf(stderr, "FAIL: %s\n", what); ++failures; }
    };
    // The current-book projection and a following view share one margin.
    check(std::abs(realtime_projection_until(1000000, 600000.0) - 1072000.0) < 1e-6, "projection ends at the 12 percent live margin");
    check(realtime_projection_until(1000000, 1800000.0 / 0.88) - 1000000 < 250000.0,
          "a 30-minute zoom projects about four minutes, never the whole future");
    check(std::abs(realtime_default_span_ms * (1.0 - realtime_margin_share) - 30000.0) < 1e-6,
          "default span keeps thirty seconds of history beside the margin");
    check(!realtime_price_pan_detaches(0, 4), "click jitter preserves price follow");
    check(!realtime_price_pan_detaches(100, 13), "horizontal pan with vertical jitter preserves price follow");
    check(!realtime_price_pan_detaches(20, 20), "diagonal gesture preserves price follow");
    check(realtime_price_pan_detaches(4, 20), "deliberate upward price pan detaches");
    check(realtime_price_pan_detaches(-4, -20), "deliberate downward price pan detaches");
    for (double tick : {0.00001, 0.01, 0.1}) for (int fidelity : {1, 2, 5, 10, 20}) {
        const double step = tick * fidelity;
        RealtimePriceWindow window;
        auto r = window.update(78140, 78165, step, 800, 16, 78148, true);
        const double span = r.high - r.low;
        for (double price : {78183.0, 77900.0, 78500.0, 78160.5}) {
            r = window.update(r.low, r.high, step, 800, 16, price, true);
            check(price > r.low && price < r.high, "BTC jump stays inside followed price range");
            check(std::abs(r.high-r.low-span) < 1e-8, "following preserves zoom and fidelity");
        }
        const auto centered = r;
        const double inside = (r.low + r.high) * 0.5 + span * 0.2;
        r = window.update(r.low, r.high, step, 800, 16, inside, true);
        check(r.low == centered.low && r.high == centered.high, "safe-zone movement does not jitter the ladder");
        const auto manual = window.update(r.low, r.high, step, 800, 16, 80000, false);
        check(manual.low == r.low && manual.high == r.high, "manual inspection is not recentered");
        const auto resumed = window.update(r.low, r.high, step, 800, 16, 80000, true);
        check(resumed.low < 80000 && resumed.high > 80000, "resume catches up immediately");
    }
    for (double tick : {0.00001, 0.01, 0.1}) for (int minimum : {1, 2, 5, 10, 20}) {
        RealtimeAutoFit fit;
        const double base = tick < 0.001 ? 0.18 : 78106;
        fit.update(base, base + tick * 20, tick, minimum, 800, 16, 1000);
        const auto first = fit.range;
        const int first_group = fit.grouping;
        fit.update(base, base + tick * 1000, tick, minimum, 800, 16, 2000);
        check(fit.range.low <= base && fit.range.high >= base + tick * 1000,
              "expanding range preserves earlier prices and newest market");
        check(fit.grouping > first_group && fit.grouping % minimum == 0,
              "coarser grouping aligns with retained minimum buckets");
        check(tick * fit.grouping * 800 / (fit.range.high-fit.range.low) >= 16 - 1e-6,
              "automatic grouping keeps every displayed row readable");
        const auto wide = fit.range;
        fit.update(base, base + tick * 20, tick, minimum, 800, 16, 3000);
        fit.update(base, base + tick * 20, tick, minimum, 800, 16, 7999);
        check(fit.range.low == wide.low && fit.range.high == wide.high,
              "transient contraction does not pulse range or grouping");
        fit.update(base, base + tick * 20, tick, minimum, 800, 16, 8000);
        check(fit.grouping == first_group && fit.range.high-fit.range.low <= first.high-first.low+tick,
              "sustained spare room restores finer detail");
        fit.update(base, base + tick * 1000, tick, minimum, 400, 16, 9000);
        check(fit.range.low <= base && fit.range.high >= base+tick*1000,
              "resize keeps full observed range");
        fit.update(base, base + tick * 20, tick, minimum, 800, 16, 500);
        check(fit.grouping == first_group, "rewind clears future grouping and shrink timer");
        // A deliberate zoom or pan contracts at once; the wait is for quiet markets.
        fit.update(base, base + tick * 1000, tick, minimum, 800, 16, 10000);
        const int wide_group = fit.grouping;
        fit.navigate();
        fit.update(base, base + tick * 20, tick, minimum, 800, 16, 10016);
        check(fit.grouping == first_group && fit.grouping < wide_group,
              "navigation refits the observed history without the five-second wait");
        // The allowance covers the frames a zoom takes to land, then expires.
        for (int frame = 0; frame < 12; ++frame)
            fit.update(base, base + tick * 1000, tick, minimum, 800, 16, 10032 + frame);
        fit.update(base, base + tick * 20, tick, minimum, 800, 16, 11000);
        check(fit.grouping == wide_group, "the market going quiet still waits");
        const auto valid = fit.range;
        fit.update(NAN, base, tick, minimum, 800, 16, 600);
        check(fit.range.low == valid.low && fit.range.high == valid.high, "invalid observations leave range intact");
    }
    // A 20-minute overview survives returning from a five-minute working ring.
    std::deque<RealtimeDepthHistory::SamplePtr> cached, recent;
    for (int64_t t = 1000; t < 1201000; t += 1000) {
        auto s = std::make_shared<RealtimeDepthHistory::Sample>();
        s->timestamp_ms = t; cached.push_back(s);
    }
    for (int64_t t = 1201000; t < 1501000; t += 100) {
        auto s = std::make_shared<RealtimeDepthHistory::Sample>();
        s->timestamp_ms = t; s->serial = uint64_t(t / 100);
        recent.push_back(s);
    }
    append_realtime_depth_tail(cached, recent, 1201000, 1501000, 1000);
    check(cached.front()->timestamp_ms == 1000 && cached.size() == 1500,
          "resuming a cached overview keeps its prefix and bins the raw tail");
    check(!cached[1200]->segment_start, "overlapping source proves a continuous tail");
    const auto count = cached.size();
    append_realtime_depth_tail(cached, recent, 1201000, 1501000, 1000);
    check(cached.size() == count, "repeated resume does not duplicate depth bins");
    for (int64_t t = 1501000; t < 2101000; t += 100) {
        auto s = std::make_shared<RealtimeDepthHistory::Sample>();
        s->timestamp_ms = t;
        append_realtime_depth_sample(cached, s, 1000);
    }
    check(cached.front()->timestamp_ms == 1000 && cached.size() == 2100,
          "ten minutes of ongoing raw arrivals cannot evict the cached overview");
    auto reseed = std::make_shared<RealtimeDepthHistory::Sample>();
    reseed->timestamp_ms = 2100999; reseed->segment_start = true;
    append_realtime_depth_sample(cached, reseed, 1000);
    check(cached.size() == 2100 && cached.back()->segment_start,
          "a same-bin reseed preserves the boundary within the bounded tail");
    cached.resize(1200);
    append_realtime_depth_tail(cached, recent, 1100000, 1501000, 1000);
    check(cached[1200]->segment_start && !recent.front()->segment_start,
          "retired source interval becomes a gap without mutating shared samples");
    cached.resize(1200);
    append_realtime_depth_tail(cached, recent, 1201000, 1300000, 1000);
    check(cached.back()->timestamp_ms <= 1300000, "paused tail excludes future depth");
    // Source timestamps can lag the archive request's wall clock. The query
    // response must retain already-delivered depth even without another event.
    {
        std::deque<RealtimeDepthHistory::SamplePtr> snapshot, arrived;
        for (int64_t t : {10017, 10517, 11017, 12517}) {
            auto s = std::make_shared<RealtimeDepthHistory::Sample>();
            s->timestamp_ms = t; s->serial = arrived.size() + 1;
            arrived.push_back(s);
        }
        snapshot.push_back(arrived.front());
        append_realtime_depth_tail(snapshot, arrived, 12000, 12300, 500);
        check(snapshot.back() == arrived[2] && snapshot.size() == 3,
              "archive replacement keeps delayed arrivals before its query cutoff");
        check(!snapshot.back()->segment_start && snapshot.front() == arrived.front(),
              "delayed arrivals neither replace the archived prefix nor invent a gap");
        snapshot.clear();
        append_realtime_depth_tail(snapshot, arrived, 12000, 12300, 500);
        check(snapshot.size() == 3 && snapshot.back() == arrived[2],
              "an empty archive snapshot still joins the observed as-of live tail");
    }
    // The live BBO step is drawn where the price changed, not at the newest
    // ticker: tickers at an unchanged price must not move it.
    {
        RealtimeQuotes quotes;
        auto tick = [&](int64_t ts, double bid, double ask) {
            Terminal::BookTicker q{}; q.timestamp_ms = ts; q.best_bid = bid; q.best_ask = ask;
            q.best_bid_qty = 1; q.best_ask_qty = 1; quotes.append(q);
        };
        tick(1000, 100.0, 100.1);
        tick(1040, 100.1, 100.2);   // both sides move
        tick(1080, 100.1, 100.2);   // quantity-only tickers
        tick(1120, 100.1, 100.2);
        tick(1150, 100.1, 100.3);   // ask moves again
        auto live = quotes.as_of(1200);
        check(live.quote.timestamp_ms == 1150 && live.bid_since_ms == 1040 && live.ask_since_ms == 1150,
              "live step time is the price change, not the newest ticker");
        auto lagging = quotes.as_of(1130);
        check(lagging.quote.timestamp_ms == 1120 && lagging.bid_since_ms == 1040 && lagging.ask_since_ms == 1040,
              "a lagging clock walks the run inside the deque");
        check(quotes.as_of(999).quote.timestamp_ms == 0 && quotes.as_of(1200 + 16000).quote.timestamp_ms == 0,
              "no quote before the first or after fifteen stale seconds");
        check(quotes.at(1200).best_ask == 100.3, "at() still answers the as-of quote");
    }
    // A native quote beside the sampled book. EULUSDT, 30 Nov 2026: the book
    // and the tape were at 0.7868 / 0.7872 while the quote lines stayed at
    // 0.7852 / 0.7857, a quote the book had overtaken.
    {
        const double tick = 0.0001;
        Terminal::BookTicker q{};
        check(!realtime_quote_stands(q, 5000, 0.7868, 0.7872, tick), "no quote, nothing to stand");
        q.timestamp_ms = 4000; q.best_bid = 0.7852; q.best_ask = 0.7857;
        check(!realtime_quote_stands(q, 5000, 0.7868, 0.7872, tick),
              "a quote older than the book that names another top of book is overtaken");
        check(realtime_quote_stands(q, 5000, 0.7852, 0.7857, tick),
              "an older quote the book agrees with stands (a quiet top of book)");
        check(!realtime_quote_stands(q, 5000, 0.7852, 0.7858, tick) &&
              !realtime_quote_stands(q, 5000, 0.7851, 0.7857, tick),
              "one side a tick away is another top of book");
        check(realtime_quote_stands(q, 5000, 0.7852 + tick * 0.4, 0.7857 - tick * 0.4, tick),
              "less than half a tick is the same price");
        q.timestamp_ms = 5001;
        check(realtime_quote_stands(q, 5000, 0.7868, 0.7872, tick),
              "a quote newer than the book leads it");
        q.timestamp_ms = 5000;
        check(realtime_quote_stands(q, 5000, 0.7868, 0.7872, tick),
              "a quote of the book's own transaction time stands");
        q.timestamp_ms = 4000;
        check(realtime_quote_stands(q, 0, 0, 0, tick), "with no book sample the quote is all there is");
        check(!realtime_quote_stands(q, 5000, 0.7852 + 1e-9, 0.7857, 0), "no tick: prices compare exactly");
    }
    return failures ? 1 : 0;
}
