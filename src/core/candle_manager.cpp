#include "core/candle_manager.h"
#include "types/frame_profiler.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <limits>
#include <ranges>

// Construction / Destruction

CandleManager::CandleManager(
    const Terminal::Pair& pair,
    int64_t timeframe_seconds,
    StreamManager& stream_mgr)
    : pair_(pair)
    , timeframe_seconds_(timeframe_seconds)
    , stream_mgr_(stream_mgr)
    , candle_stream_key_{pair, Terminal::Stream::Candles, timeframe_seconds}
    , trade_stream_key_{pair, Terminal::Stream::Trades, 0}
{

}

CandleManager::~CandleManager() {
    unsubscribe();
}

void CandleManager::subscribe() {
    StreamHandler<Terminal::Candle> live_handler{
        .widget_ptr = this,
        .callback = [](void* ptr, const Terminal::Candle& c) {
            static_cast<CandleManager*>(ptr)->handle_candle(c);
        }
    };
    StreamBatchHandler<Terminal::Candle> batch_handler{
        .widget_ptr = this,
        .callback = [](void* ptr, std::span<const Terminal::Candle> batch) {
            static_cast<CandleManager*>(ptr)->handle_candle_batch(batch);
        }
    };
    StreamHandler<Terminal::Trade> trade_handler{
        .widget_ptr = this,
        .callback = [](void* ptr, const Terminal::Trade& t) {
            static_cast<CandleManager*>(ptr)->handle_trade(t);
        }
    };
    stream_mgr_.subscribe_trades(trade_stream_key_, trade_handler);
    stream_mgr_.subscribe_candles_batch(candle_stream_key_, batch_handler);
    stream_mgr_.subscribe_candles(candle_stream_key_, live_handler);
}

void CandleManager::unsubscribe() {
    stream_mgr_.unsubscribe_candles(candle_stream_key_, this);
    stream_mgr_.unsubscribe_trades(trade_stream_key_, this);
}


void CandleManager::initial_load() {
    if (initial_load_complete_ || is_loading_) return;
    // Subscribe to streams now that WebSocket is connected
    subscribe();
    is_loading_ = true;
    preload_count_ = INITIAL_PRELOAD_CANDLES;
    stream_mgr_.request_historical_candles(pair_, timeframe_seconds_, preload_count_);
}

void CandleManager::request_historical(size_t count, int64_t end_time_ms) {
    older_pending_ = true;
    if (end_time_ms > 0) {
        stream_mgr_.request_historical_candles(pair_, timeframe_seconds_, count, end_time_ms);
    } else {
        stream_mgr_.request_historical_candles(pair_, timeframe_seconds_, count);
    }
}

void CandleManager::request_recent(size_t count) {
    // Not is_loading_: live trades keep building the newest candles while this
    // is in flight; the batch merges in behind them.
    recent_pending_ = true;
    stream_mgr_.request_historical_candles(pair_, timeframe_seconds_, count);
}

void CandleManager::open_seam(int64_t history_end_ms, int64_t live_from_ms) {
    seam_from_ms_ = history_end_ms;
    live_from_ms_ = live_from_ms;
    seam_attempts_ = 0;
    seam_retry_at_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(kSeamFirstRetryMs);
}

// A merged batch closes the seam once the server's captured history reaches
// the first candle built from live trades. Its live candle (final = false) is
// appended to every batch and always reaches the present, so it cannot.
void CandleManager::note_seam_batch(std::span<const Terminal::Candle> batch) {
    if (seam_from_ms_ == 0 || live_from_ms_ == 0) return;
    int64_t captured = 0;
    for (const auto& c : batch) if (c.final) captured = std::max(captured, c.timestamp_ms);
    if (captured >= live_from_ms_) seam_from_ms_ = 0;
}

// merge_recent upserts a batch by timestamp. handle_candle_batch is the
// scroll-back loader and only prepends older-than-front candles; a batch that
// overlaps the tail would be dropped by it. The building period stays with
// the live feed: the server's copy of it is at best as fresh as ours.
void CandleManager::merge_recent(std::span<const Terminal::Candle> batch) {
    const int64_t period_ms = timeframe_seconds_ * 1000;
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    // A batch holding a FINAL candle of a later period proves the building one
    // over: finalize it first. A feed that was away (a replay paused it, and
    // no trade or update() rolled this manager meanwhile) leaves the candle
    // from before the hole "building", and every candle of the hole, all newer
    // than it, would be skipped below as the building period's. The server's
    // live candle (final = false) never counts, so a current building candle
    // stays with the live feed.
    if (has_current_candle_) {
        for (const auto& c : batch) {
            if (c.final && c.timestamp_ms > current_candle_.timestamp_ms) {
                finalize_current_candle();
                break;
            }
        }
    }
    const int64_t open_period = has_current_candle_ ? current_candle_.timestamp_ms
                                                    : now_ms - (now_ms % period_ms);
    size_t changed = 0;
    for (const auto& c : batch) {
        if (c.timestamp_ms >= open_period) continue;
        auto it = std::lower_bound(candles_.begin(), candles_.end(), c.timestamp_ms,
            [](const Terminal::Candle& have, int64_t ts) { return have.timestamp_ms < ts; });
        if (it != candles_.end() && it->timestamp_ms == c.timestamp_ms) {
            // Sub-minute candles are rebuilt from captured trades, whose newest
            // seconds can still be partial: never trade a local candle for one
            // holding fewer trades.
            if (timeframe_seconds_ < 60 && c.tbuy + c.tsell < it->tbuy + it->tsell) continue;
            *it = c;
        } else {
            candles_.insert(it, c);
        }
        ++changed;
    }
    while (candles_.size() > MAX_CANDLES) candles_.pop_front();
    if (!candles_.empty()) oldest_candle_timestamp_ = candles_.front().timestamp_ms;
    if (changed) mark_dirty();
    note_seam_batch(batch);
}

void CandleManager::update(double visible_x_min, double visible_x_max) {
    // Time-based candle finalization - live mode only.
    // During replay, candle period transitions are driven by trade/candle
    // handlers detecting timestamp changes. Wall clock is meaningless for
    // replay candles (always in the past → instant finalization every frame).
    if (has_current_candle_ && replay_start_time_ms_ == 0) {
        const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()
        ).count();
        const int64_t candle_end_ms = current_candle_.timestamp_ms + (timeframe_seconds_ * 1000);
        if (now_ms >= candle_end_ms) {
            finalize_current_candle();
        }
    }
    if (seam_from_ms_ > 0 && std::chrono::steady_clock::now() >= seam_retry_at_) {
        if (seam_attempts_ >= kSeamRetries) {
            seam_from_ms_ = 0;  // Give up: the gap stays visible, never invented.
        } else {
            ++seam_attempts_;
            seam_retry_at_ = std::chrono::steady_clock::now() +
                             std::chrono::milliseconds(kSeamFirstRetryMs << seam_attempts_);
            const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            request_recent(static_cast<size_t>((now_ms - seam_from_ms_) / (timeframe_seconds_ * 1000)) + 3);
        }
    }
    // Auto-load more candles when scrolled near the left edge
    if (initial_load_complete_ && !candles_.empty() && visible_x_max > 0) {
        check_and_load_more(visible_x_min);
    }
}

void CandleManager::change_timeframe(const int64_t new_timeframe_seconds) {
    if (new_timeframe_seconds == timeframe_seconds_) return;
    // Unsubscribe old
    stream_mgr_.unsubscribe_candles(candle_stream_key_, this);
    stream_mgr_.unsubscribe_trades(trade_stream_key_, this);
    // Replay, coarsening the timeframe (e.g. 1s -> 15m): the playhead's new-TF
    // period has PARTLY played, and the server batch can only deliver that
    // period's FULL candle (future included), which adopt_replay_building_candle
    // resets to its open. Re-aggregate the played slice from the finer candles
    // we are about to clear so the building candle keeps its real H/L/close/
    // volume across the switch. Refining (5m -> 1m) cannot be reconstructed
    // from coarser candles; there the flat-from-open reset loses at most one
    // new-TF period and self-heals at the period roll.
    carried_candle_valid_ = false;
    // A seek whose history is still loading: the prints on the wire are from
    // the position it left, whatever timeframe they are asked in.
    const bool seek_loading = replay_start_time_ms_ > 0 && is_loading_ && !tape_continues_;
    if (replay_start_time_ms_ > 0 && new_timeframe_seconds > timeframe_seconds_ &&
        new_timeframe_seconds >= 60) {
        const int64_t new_tf_ms = new_timeframe_seconds * 1000;
        const int64_t period_start = (replay_playhead_ms() / new_tf_ms) * new_tf_ms;
        Terminal::Candle agg{};
        bool have = false;
        auto fold = [&](const Terminal::Candle& c) {
            if (c.timestamp_ms < period_start) return;
            if (!have) {
                agg = c;
                agg.timestamp_ms = period_start;
                agg.timeframe = new_timeframe_seconds;
                have = true;
                return;
            }
            agg.high = std::max(agg.high, c.high);
            agg.low = std::min(agg.low, c.low);
            agg.close = c.close;
            agg.volume += c.volume;
            agg.trade_stats_unavailable |= c.trade_stats_unavailable;
            agg.vbuy += c.vbuy;
            agg.vsell += c.vsell;
            agg.tbuy += c.tbuy;
            agg.tsell += c.tsell;
        };
        for (const auto& c : candles_) fold(c);
        if (has_current_candle_) fold(current_candle_);
        if (have) {
            carried_candle_ = agg;
            carried_candle_valid_ = true;
        }
    }
    // Clear all state
    candles_.clear();
    has_current_candle_ = false;
    mark_dirty();
    cached_timestamps_.clear();
    cached_opens_.clear();
    cached_closes_.clear();
    cached_lows_.clear();
    cached_highs_.clear();
    cached_volumes_.clear();
    cached_vbuys_.clear();
    cached_vsells_.clear();
    oldest_candle_timestamp_ = 0;
    last_close_price_ = 0.0;
    follow_live_ = true;
    initial_load_complete_ = false;
    is_loading_ = false;
    older_pending_ = false;
    seam_from_ms_ = 0;  // The new timeframe's batch opens its own.
    // Update keys
    timeframe_seconds_ = new_timeframe_seconds;
    candle_stream_key_ = StreamKey{pair_, Terminal::Stream::Candles, timeframe_seconds_};
    // Re-subscribe
    StreamHandler<Terminal::Candle> live_handler{
        .widget_ptr = this,
        .callback = [](void* ptr, const Terminal::Candle& c) {
            static_cast<CandleManager*>(ptr)->handle_candle(c);
        }
    };
    StreamBatchHandler<Terminal::Candle> batch_handler{
        .widget_ptr = this,
        .callback = [](void* ptr, std::span<const Terminal::Candle> batch) {
            static_cast<CandleManager*>(ptr)->handle_candle_batch(batch);
        }
    };
    StreamHandler<Terminal::Trade> trade_handler{
        .widget_ptr = this,
        .callback = [](void* ptr, const Terminal::Trade& t) {
            static_cast<CandleManager*>(ptr)->handle_trade(t);
        }
    };
    stream_mgr_.subscribe_trades(trade_stream_key_, trade_handler);
    stream_mgr_.subscribe_candles_batch(candle_stream_key_, batch_handler);
    stream_mgr_.subscribe_candles(candle_stream_key_, live_handler);
    // Trigger reload - replay mode requests candles ending at the playhead
    is_loading_ = true;
    // A switch is not a seek: the tape plays on, so the prints of the load are
    // kept (and any still held from a load this one replaces: the as-of time
    // asked below is the last print applied, and they all follow it).
    tape_continues_ = !seek_loading;
    replay_floor_ms_ = 0;
    joined_prints_.clear();
    if (replay_start_time_ms_ > 0 && !replay_tape_known()) {
        // Nothing has printed since an opening the server may have put before
        // the start: there is no clock to ask as of. Whole periods, as before.
        history_clock_ms_ = replay_playhead_ms() + 1;
        stream_mgr_.request_candles_before(
            pair_, timeframe_seconds_, history_clock_ms_, preload_count_, false);
    } else if (replay_start_time_ms_ > 0) {
        // End the batch AT the playhead. The server (and the pack engine)
        // answer with `bucket < end`, so end = playhead + 1 includes the
        // period the playhead is inside and nothing after it. The previous
        // `latest + one new-TF period` buffer overshot into the future: the
        // NEXT period's full candle came back, was popped as the building
        // candle, and rendered as a flat ghost candle one period AHEAD of the
        // playhead with the live-price tag pinned to its open until playback
        // reached it (the TF-switch artifact).
        history_clock_ms_ = replay_tape_ms() + 1;
        stream_mgr_.request_candles_before(
            pair_, timeframe_seconds_, history_clock_ms_, preload_count_);
    } else {
        stream_mgr_.request_historical_candles(pair_, timeframe_seconds_, preload_count_);
    }
}

void CandleManager::reset_for_seek(int64_t seek_time_ms) {
    // A seek restarts the tape at the target, after this request is answered:
    // prints that arrive before the history are from the old position.
    tape_continues_ = false;
    restart_at(seek_time_ms);
}

void CandleManager::join_replay(const CandleManager& running) {
    const int64_t tape_ms = running.replay_tape_ms();
    tape_continues_ = true;
    restart_at(tape_ms + 1);
    // An answer may stop at the start of the clock's minute (fold_played).
    const auto& played = running.realtime_trades_.trades();
    auto from = std::lower_bound(played.begin(), played.end(), tape_ms - 60000,
        [](const Terminal::Trade& t, int64_t ts) { return t.timestamp_ms < ts; });
    joined_prints_.assign(from, played.end());
}

void CandleManager::restart_at(int64_t seek_time_ms) {
    // Clear all candle data
    candles_.clear();
    has_current_candle_ = false;
    replay_floor_ms_ = 0;
    joined_prints_.clear();
    tape_start_known_ = true;
    // A seek discards any TF-switch continuation that was still in flight.
    carried_candle_valid_ = false;
    // Drop the recent-tick ring buffer: a seek jumps to a new time, so the old
    // ticks are stale for the Line chart (candle-close fallback covers the gap
    // until fresh replay trades refill it).
    clear_ticks();
    pending_trades_.clear();
    seam_from_ms_ = 0;
    mark_dirty();
    cached_timestamps_.clear();
    cached_opens_.clear();
    cached_closes_.clear();
    cached_lows_.clear();
    cached_highs_.clear();
    cached_volumes_.clear();
    cached_vbuys_.clear();
    cached_vsells_.clear();
    oldest_candle_timestamp_ = 0;
    last_close_price_ = 0.0;
    follow_live_ = true;
    replay_latest_time_ms_ = 0;

    // Update replay time to the seek position
    replay_start_time_ms_ = seek_time_ms;
    history_clock_ms_ = seek_time_ms;

    // Keep initial_load_complete_ = true so incoming replay data isn't dropped
    // while we wait for the historical batch. The batch will just prepend when
    // it arrives (handle_candle_batch skips the pop-as-building-candle logic
    // when initial_load_complete_ is already true).
    is_loading_ = true;
    older_pending_ = false;

    stream_mgr_.request_candles_before(pair_, timeframe_seconds_, seek_time_ms, preload_count_);
}

void CandleManager::trim_candles_after(int64_t cutoff_ms) {
    clear_ticks(); // Future line points and prints belong to the old traversal.
    carried_candle_valid_ = false;
    replay_start_time_ms_ = cutoff_ms;
    // The cutoff's period restarts from its open below; the periods before it
    // stay as they closed, so only prints from its start on count again.
    replay_floor_ms_ = get_candle_timestamp(cutoff_ms);
    // Remove the building candle if it's past the cutoff
    if (has_current_candle_ && current_candle_.timestamp_ms > cutoff_ms) {
        has_current_candle_ = false;
    }

    // Remove finalized candles past the cutoff (they're sorted by time)
    while (!candles_.empty() && candles_.back().timestamp_ms > cutoff_ms) {
        candles_.pop_back();
    }

    // Promote only the period containing the cutoff. An earlier closed bar
    // is already fully observed and must keep its OHLCV across a rewind gap.
    const int64_t tf_ms = timeframe_seconds_ * 1000;
    if (!has_current_candle_ && !candles_.empty() &&
        candles_.back().timestamp_ms + tf_ms > cutoff_ms) {
        current_candle_ = candles_.back();
        candles_.pop_back();
        has_current_candle_ = true;
    }
    if (has_current_candle_ && current_candle_.timestamp_ms + tf_ms > cutoff_ms) {
        current_candle_.close = current_candle_.open;
        current_candle_.high = current_candle_.open;
        current_candle_.low = current_candle_.open;
        current_candle_.volume = 0.0;
        current_candle_.vbuy = 0.0;
        current_candle_.vsell = 0.0;
        current_candle_.tbuy = 0;
        current_candle_.tsell = 0;
        current_candle_.final = false;
    }

    // Update tracking
    last_close_price_ = !candles_.empty() ? candles_.back().close
        : has_current_candle_ ? current_candle_.open : 0.0;
    replay_latest_time_ms_ = cutoff_ms;
    mark_dirty();
    follow_live_ = true;
}

size_t CandleManager::visible_candles_for_timeframe() const {
    if (timeframe_seconds_ >= 86400) return 60;   // 1d: 2 months
    if (timeframe_seconds_ >= 14400) return 84;   // 4h: 2 weeks
    if (timeframe_seconds_ >= 3600)  return 72;   // 1h: 3 days
    if (timeframe_seconds_ >= 900)   return 96;   // 15m: 1 day
    if (timeframe_seconds_ >= 300)   return 144;  // 5m: 12 hours
    return 180;                                     // 1m: 3 hours
}

// Trade → Candle Building

void CandleManager::handle_trade(const Terminal::Trade& trade) {
    realtime_trades_.append(trade);
    // Don't build candles until the history batch arrives: a building candle
    // made before it collides with the batch (doubled candles, wrong open,
    // high and low). Replay rebuilds the series on the initial load, a
    // timeframe switch, a seek and a chart joining the tape. A scroll-back or
    // reference load (older_pending_) only prepends older candles: gating on
    // it dropped trades for the whole round trip, and froze a replay chart for
    // good when nothing older existed (no answer comes).
    const bool replay = replay_start_time_ms_ > 0;
    if (!initial_load_complete_ || (is_loading_ && replay)) {
        // Keep the trade for the fold once the batch lands, so the request's
        // round trip leaves no gap. After a replay seek the prints still on
        // the wire belong to the old position and are dropped instead.
        if (!replay || tape_continues_) {
            if (pending_trades_.size() >= kMaxPendingTrades)
                pending_trades_.erase(pending_trades_.begin(),
                    pending_trades_.begin() + static_cast<std::ptrdiff_t>(kMaxPendingTrades / 2));
            pending_trades_.push_back(trade);
        }
        return;
    }
    apply_trade(trade);
}

void CandleManager::apply_trade(const Terminal::Trade& trade) {
    // The history already holds everything that traded before its as-of time.
    if (replay_start_time_ms_ > 0 && trade.timestamp_ms < replay_floor_ms_) return;
    if (seam_from_ms_ > 0 && live_from_ms_ == 0) live_from_ms_ = get_candle_timestamp(trade.timestamp_ms);
    // The replay tape position: where a timeframe switch or a chart opened
    // mid-replay asks for history as of.
    if (replay_start_time_ms_ > 0 && trade.timestamp_ms > replay_latest_time_ms_) {
        replay_latest_time_ms_ = trade.timestamp_ms;
    }
    // Feed the recent-tick ring buffer BEFORE building the candle so the Line
    // chart moves tick-by-tick (live and replay). Timeframe-independent.
    append_tick(trade.timestamp_ms, trade.price);
    build_candle_from_trade(trade);
}

// Recent-tick ring buffer (Line chart). Appends one raw trade point and, once a
// slack accumulates, drops the stale front in ONE batched erase so the hot path
// stays push_back (amortized O(1), reused capacity) with no per-trade shift.
// Bounded by BOTH count (MAX_TICKS) and age (MAX_TICK_AGE_MS from the newest).
void CandleManager::append_tick(int64_t time_ms, double price) {
    tick_times_.push_back(time_ms);
    tick_prices_.push_back(price);

    const size_t n = tick_times_.size();
    // Count how many front entries are droppable: over the count cap, or older
    // than the age window relative to the newest tick.
    const int64_t newest = time_ms;
    const int64_t cutoff = newest - MAX_TICK_AGE_MS;
    size_t drop = 0;
    if (n > MAX_TICKS) drop = n - MAX_TICKS;             // count cap
    while (drop < n && tick_times_[drop] < cutoff) drop++; // age cap (front is oldest)

    // Only compact once a slack builds up, so erase runs at most ~1/512 trades.
    if (drop >= kTickTrimSlack) {
        tick_times_.erase(tick_times_.begin(),
                          tick_times_.begin() + static_cast<std::ptrdiff_t>(drop));
        tick_prices_.erase(tick_prices_.begin(),
                           tick_prices_.begin() + static_cast<std::ptrdiff_t>(drop));
    }
}

void CandleManager::clear_ticks() {
    realtime_trades_.clear();
    // Keep capacity so a symbol/seek reset does not re-thrash the allocator.
    tick_times_.clear();
    tick_prices_.clear();
}

void CandleManager::build_candle_from_trade(const Terminal::Trade& trade) {
    const int64_t candle_ts = get_candle_timestamp(trade.timestamp_ms);

    // During replay, reject trades for periods BEFORE the building candle.
    // Out-of-order replay data would create candles behind the playback head,
    // causing the building candle to appear as second-to-last.
    if (replay_start_time_ms_ > 0 && has_current_candle_ &&
        candle_ts < current_candle_.timestamp_ms) {
        // Try to update an existing finalized candle instead
        for (auto it = candles_.rbegin(); it != candles_.rend(); ++it) {
            if (it->timestamp_ms == candle_ts) {
                it->high = std::max(it->high, trade.price);
                it->low = std::min(it->low, trade.price);
                it->close = trade.price;
                it->volume += trade.qty;
                if (trade.is_buy) { it->vbuy += trade.qty; it->tbuy++; }
                else { it->vsell += trade.qty; it->tsell++; }
                mark_dirty();
                return;
            }
        }
        return;  // No matching candle - drop the out-of-order trade
    }

    // Finalize previous candle if we've moved to a new period
    if (has_current_candle_ && current_candle_.timestamp_ms != candle_ts) {
        finalize_current_candle();
    }
    if (!has_current_candle_ || current_candle_.timestamp_ms != candle_ts) {
        // If this period was already finalized by the server, update the
        // finalized candle in-place instead of creating a duplicate building
        // candle. Prevents two candles rendering at the same x position.
        if (!candles_.empty() && candles_.back().timestamp_ms == candle_ts) {
            auto& back = candles_.back();
            back.high = std::max(back.high, trade.price);
            back.low = std::min(back.low, trade.price);
            back.close = trade.price;
            back.volume += trade.qty;
            if (trade.is_buy) { back.vbuy += trade.qty; back.tbuy++; }
            else { back.vsell += trade.qty; back.tsell++; }
            mark_dirty();
            return;
        }
        // Determine open price: continuity from last finalized candle
        double open_price;
        if (!candles_.empty()) {
            open_price = candles_.back().close;
        } else if (has_current_candle_) {
            open_price = current_candle_.close;
        } else {
            open_price = trade.price;
        }
        current_candle_ = Terminal::Candle{
            .timeframe = timeframe_seconds_,
            .open = open_price,
            .high = std::max(open_price, trade.price),
            .low = std::min(open_price, trade.price),
            .close = trade.price,
            .volume = trade.qty,
            .vbuy = trade.is_buy ? trade.qty : 0.0,
            .vsell = trade.is_buy ? 0.0 : trade.qty,
            .tbuy = trade.is_buy ? 1 : 0,
            .tsell = trade.is_buy ? 0 : 1,
            .timestamp_ms = candle_ts,
            .final = false
        };
        has_current_candle_ = true;
    } else {
        // Update existing building candle
        current_candle_.high = std::max(current_candle_.high, trade.price);
        current_candle_.low = std::min(current_candle_.low, trade.price);
        current_candle_.close = trade.price;
        current_candle_.volume += trade.qty;
        if (trade.is_buy) {
            current_candle_.vbuy += trade.qty;
            current_candle_.tbuy++;
        } else {
            current_candle_.vsell += trade.qty;
            current_candle_.tsell++;
        }
    }
}

void CandleManager::finalize_current_candle() {
    if (!has_current_candle_) return;

    // Enforce OHLC invariants before finalizing
    current_candle_.high = std::max({current_candle_.open, current_candle_.close, current_candle_.high});
    current_candle_.low = std::min({current_candle_.open, current_candle_.close, current_candle_.low});

    // Skip if server already finalized this timestamp
    if (!candles_.empty() && candles_.back().timestamp_ms == current_candle_.timestamp_ms) {
        if (replay_start_time_ms_ > 0) {
            // During replay, REPLACE the existing candle with the building one
            // (the building candle has been updated by trades and 15s ticks)
            candles_.back() = current_candle_;
            mark_dirty();
        }
        has_current_candle_ = false;
        return;
    }
    // Never break the sorted-timestamp invariant. candles_ is binary searched
    // by timestamp by the chart, the candle-derived liquidation field and the
    // scrub preview, and one out-of-order entry at the back drags x_max
    // backwards and renders an empty plot. The equal case returned above, so
    // reaching here with a building candle no newer than the back means
    // something upstream sent a candle that should never have been accepted.
    // Drop it rather than corrupt the series.
    if (!candles_.empty() && current_candle_.timestamp_ms <= candles_.back().timestamp_ms) {
        has_current_candle_ = false;
        return;
    }
    candles_.push_back(current_candle_);
    has_current_candle_ = false;
    mark_dirty();
    // Trim if over limit
    if (candles_.size() > MAX_CANDLES * 1.1) {
        const size_t to_remove = candles_.size() - MAX_CANDLES;
        candles_.erase(candles_.begin(), candles_.begin() + static_cast<std::ptrdiff_t>(to_remove));
        mark_dirty();
    }
    if (!candles_.empty()) {
        oldest_candle_timestamp_ = candles_.front().timestamp_ms;
    }
}

int64_t CandleManager::get_candle_timestamp(int64_t trade_timestamp_ms) const {
    const int64_t seconds = trade_timestamp_ms / 1000;
    const int64_t candle_seconds = (seconds / timeframe_seconds_) * timeframe_seconds_;
    return candle_seconds * 1000;
}

// ═══════════════════════════════════════════════════════════════════════════════
// Server Candle Updates
// ═══════════════════════════════════════════════════════════════════════════════

void CandleManager::handle_candle(const Terminal::Candle& candle) {
    // A candle with no timestamp, or with no price at all, is not a candle.
    // This is the exact shape a wire mismatch produces: proto3 skips fields it
    // cannot match as unknown, the parse still succeeds, and every field comes
    // back at its default. Such a candle aligns to bucket 0, becomes the
    // building candle, gets finalized at the BACK of the series, and takes the
    // chart's x_max to 0 against a real epoch x_min. The plot then renders
    // empty and the OHLC readout prints zeros, and nothing recovers it except a
    // timeframe change, because later zero frames are absorbed by the
    // back-merge guard below. Refusing it here is cheap and local.
    if (candle.timestamp_ms <= 0) {
        return;
    }
    if (candle.open == 0.0 && candle.high == 0.0 &&
        candle.low == 0.0 && candle.close == 0.0) {
        return;
    }

    if (!initial_load_complete_) {
        return;
    }

    // Build forming replay candles from trades alone. A completed bar can
    // contain a high, low or volume from beyond the current playhead.
    if (replay_start_time_ms_ > 0) {
        return;
    }

    // Align candle timestamp to our timeframe boundary.
    Terminal::Candle aligned = candle;
    const int64_t tf_ms = timeframe_seconds_ * 1000;
    if (tf_ms > 0) {
        aligned.timestamp_ms = (candle.timestamp_ms / tf_ms) * tf_ms;
    }

    if (!aligned.final) {
        // Coexistence guard (2026-06-28, §3C - higher-TF price-follow bug):
        // If this period is ALREADY a finalized candle (the wall-clock finalizer in update()
        // closed it at the TF boundary, or a server final landed) and it is NOT the current
        // building candle, do NOT spawn a building candle at that same timestamp. A
        // finalized+building pair at one ts makes plot_candles skip the building candle
        // (already_in_finalized), so the STALE finalized candle renders while the live price
        // tag (= building close) floats above it - the "5m/15m building candle goes invisible /
        // close not pinned / price mid-body" bug. 1m hid it because next-period trades recreate
        // the building candle almost instantly; on 5m/15m the client boundary races the server's
        // late partials and next-period trades are sparser, so it lingers. build_candle_from_trade
        // already guards this for trades; mirror it here for server partials. Merge H/L/volume
        // into the finalized candle in place (trades keep its close tracking live) and return.
        if (!candles_.empty() &&
            candles_.back().timestamp_ms == aligned.timestamp_ms &&
            !(has_current_candle_ && current_candle_.timestamp_ms == aligned.timestamp_ms)) {
            auto& back = candles_.back();
            back.high   = std::max(back.high, aligned.high);
            back.low    = std::min(back.low,  aligned.low);
            // Keep the finalized close (trade tape / server-final authoritative); a late
            // partial's aggregated close lags the tape. Enrich H/L/volume only.
            back.volume = std::max(back.volume, aligned.volume);
            back.trade_stats_unavailable |= aligned.trade_stats_unavailable;
            back.vbuy   = std::max(back.vbuy,   aligned.vbuy);
            back.vsell  = std::max(back.vsell,  aligned.vsell);
            back.tbuy   = std::max(back.tbuy,   aligned.tbuy);
            back.tsell  = std::max(back.tsell,  aligned.tsell);
            back.high   = std::max({back.open, back.close, back.high});
            back.low    = std::min({back.open, back.close, back.low});
            mark_dirty();
            return;
        }
        // Partial update - merge with building candle
        if (has_current_candle_ && current_candle_.timestamp_ms == aligned.timestamp_ms) {
            // The server is authoritative for the open price.
            current_candle_.open = aligned.open;
            current_candle_.high = std::max(current_candle_.high, aligned.high);
            current_candle_.low = std::min(current_candle_.low, aligned.low);
            // Close: the trade tape is the real-time price. The server's partial
            // candle for an aggregated TF (5m/15m/1h/…) carries a close built
            // from completed sub-candles, so it LAGS the tape - adopting it here
            // stalled the building candle below price on every TF above 1m (1m looked
            // fine only because its server close already equals the latest trade).
            // Trades own the close (build_candle_from_trade).
            current_candle_.volume = aligned.volume;
            current_candle_.trade_stats_unavailable = aligned.trade_stats_unavailable;
            current_candle_.vbuy = aligned.vbuy;
            current_candle_.vsell = aligned.vsell;
            current_candle_.tbuy = aligned.tbuy;
            current_candle_.tsell = aligned.tsell;
            // Enforce OHLC invariants - prevents mixed red/green rendering
            current_candle_.high = std::max({current_candle_.open, current_candle_.close, current_candle_.high});
            current_candle_.low = std::min({current_candle_.open, current_candle_.close, current_candle_.low});
        } else {
            // A different period than the building candle: the tick establishes
            // or advances it.
            if (has_current_candle_ && current_candle_.timestamp_ms != aligned.timestamp_ms) {
                finalize_current_candle();
            }
            current_candle_ = aligned;
            has_current_candle_ = true;
        }
        return;
    }

    // Final candle from server
    // Clear live candle if it matches
    if (has_current_candle_ && current_candle_.timestamp_ms == aligned.timestamp_ms) {
        has_current_candle_ = false;
    }

    // Find and replace existing candle with this timestamp (may not be at back
    // if trade-finalization pushed a newer candle before server's final arrived)
    bool replaced = false;
    if (!candles_.empty()) {
        // Check back first (common case)
        if (candles_.back().timestamp_ms == aligned.timestamp_ms) {
            candles_.back() = aligned;
            replaced = true;
        } else if (candles_.size() >= 2) {
            // Check second-to-last (race: trade for T+1 finalized before server sent final for T)
            auto& second_last = candles_[candles_.size() - 2];
            if (second_last.timestamp_ms == aligned.timestamp_ms) {
                second_last = aligned;
                replaced = true;
            }
        }
    }
    if (!replaced) {
        candles_.push_back(aligned);
    }

    last_close_price_ = aligned.close;

    // Fix next building candle's open for continuity
    if (has_current_candle_ && !candles_.empty()) {
        const int64_t expected_next_ts = aligned.timestamp_ms + (timeframe_seconds_ * 1000);
        if (current_candle_.timestamp_ms == expected_next_ts) {
            current_candle_.open = aligned.close;
            current_candle_.high = std::max(current_candle_.high, current_candle_.open);
            current_candle_.low = std::min(current_candle_.low, current_candle_.open);
        }
    }

    mark_dirty();

    // Cleanup
    if (candles_.size() > MAX_CANDLES * 1.1) {
        const size_t to_remove = candles_.size() - MAX_CANDLES;
        candles_.erase(candles_.begin(), candles_.begin() + static_cast<std::ptrdiff_t>(to_remove));
        mark_dirty();
    }
    if (!candles_.empty()) {
        oldest_candle_timestamp_ = candles_.front().timestamp_ms;
    }
}

// ═══════════════════════════════════════════════════════════════════════════════
// Historical Batch
// ═══════════════════════════════════════════════════════════════════════════════

void CandleManager::handle_candle_batch(std::span<const Terminal::Candle> batch) {
    if (recent_pending_) {
        recent_pending_ = false;
        if (initial_load_complete_ && replay_start_time_ms_ == 0) {
            merge_recent(batch);
            return;
        }
    }
    if (batch.empty()) {
        is_loading_ = false;
        older_pending_ = false;
        carried_candle_valid_ = false;
        if (replay_start_time_ms_ > 0) fold_replay_trades();
        return;
    }
    // Backend sends oldest → newest. Historical requests can race a TF
    // switch or overlap a previous scroll request, so prepend only timestamps
    // strictly older than the current front. Blindly prepending a repeated
    // batch creates [old..new, old..new], violating the sorted-timestamp
    // invariant used by chart binary searches and the candle-derived liq field.
    const bool had_candles = !candles_.empty();
    // A marked answer to a clock other than the one last asked for (a request
    // a later seek or switch overtook): the series would be rebuilt from the
    // wrong moment, ahead of the tape or cut short, and the right answer,
    // which follows, would then only be prepended. Keep loading for that one.
    if (replay_start_time_ms_ > 0 && !had_candles && batch.back().as_of_ms > 0 &&
        !answers_clock(batch.back().as_of_ms)) {
        return;
    }
    const int64_t prepend_before = had_candles
        ? candles_.front().timestamp_ms
        : std::numeric_limits<int64_t>::max();
    int64_t last_inserted_ts = std::numeric_limits<int64_t>::max();
    size_t inserted = 0;
    for (const auto& it : std::ranges::reverse_view(batch)) {
        // A response requested before a rewind can arrive afterwards. Never
        // let its future tail back into the replay, including secondary charts.
        if (replay_start_time_ms_ > 0 && it.timestamp_ms > replay_playhead_ms()) continue;
        if (it.timestamp_ms >= prepend_before || it.timestamp_ms == last_inserted_ts) continue;
        candles_.push_front(it);
        last_inserted_ts = it.timestamp_ms;
        ++inserted;
    }
    if (inserted == 0) {
        is_loading_ = false;
        older_pending_ = false;
        carried_candle_valid_ = false;
        if (replay_start_time_ms_ > 0) fold_replay_trades();
        return;
    }
    // Trim excess from FRONT (oldest prepended data), not back (newest live data).
    // The old pop_back() approach was wrong - it removed the most recent candles
    // when historical data was loaded, causing "recent data gets cut" on zoom-out.
    while (candles_.size() > MAX_CANDLES) {
        candles_.pop_front();
    }
    oldest_candle_timestamp_ = candles_.front().timestamp_ms;
    if (!had_candles) {
        last_close_price_ = candles_.back().close;
    }
    if (replay_start_time_ms_ > 0) {
        // REPLAY: runs for the initial load, TF switches AND seek batches
        // (reset_for_seek keeps initial_load_complete_ true, but its batch
        // rebuilds the series from empty and needs the same treatment).
        initial_load_complete_ = true;
        // Only a batch that rebuilt the series ends at the clock. A page
        // prepended to existing candles (scroll-back, or another chart's
        // batch on the same key) says nothing about the forming period.
        adopt_replay_building_candle(had_candles ? 0 : batch.back().as_of_ms);
        if (!had_candles) fold_replay_trades();
    } else if (!initial_load_complete_) {
        initial_load_complete_ = true;

        // The last candle in the batch may be the current (incomplete) period.
        // Pop it out and make it the building candle so trades/ticks merge into
        // it instead of creating a duplicate.
        //
        // LIVE MODE: Only pop if wall clock is still within the candle's period
        // (the candle hasn't finished yet), or it is the server's live candle
        // (final = false): a 1s one has usually closed by the time the batch
        // lands, and left in place it sits past the history as a partial bar
        // with the gap before it. As the building candle, update() closes it.
        if (!candles_.empty()) {
            const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()
            ).count();
            const int64_t candle_end_ms = candles_.back().timestamp_ms + (timeframe_seconds_ * 1000);
            if (now_ms < candle_end_ms || !candles_.back().final) {
                const auto& last = candles_.back();
                if (has_current_candle_ &&
                    current_candle_.timestamp_ms == last.timestamp_ms) {
                    current_candle_.open   = last.open;
                    current_candle_.high   = std::max(current_candle_.high, last.high);
                    current_candle_.low    = std::min(current_candle_.low, last.low);
                    current_candle_.volume = std::max(current_candle_.volume, last.volume);
                    current_candle_.trade_stats_unavailable |= last.trade_stats_unavailable;
                    current_candle_.vbuy   = std::max(current_candle_.vbuy, last.vbuy);
                    current_candle_.vsell  = std::max(current_candle_.vsell, last.vsell);
                } else {
                    current_candle_ = last;
                    has_current_candle_ = true;
                }
                candles_.pop_back();
                mark_dirty();
            }
        }
        const int64_t history_end = candles_.empty() ? 0 : candles_.back().timestamp_ms;
        // A pending trade the history already holds means it reached the live
        // feed; otherwise sub-minute history (captured trades) ends before it.
        const bool reached_live = !pending_trades_.empty() &&
            get_candle_timestamp(pending_trades_.front().timestamp_ms) <= history_end;
        const int64_t first_live = fold_pending_trades();
        if (timeframe_seconds_ < 60 && history_end > 0 && !reached_live)
            open_seam(history_end, first_live);
    }

    is_loading_ = false;
    older_pending_ = false;
    mark_dirty();
}

// Trades that arrived while the initial batch was in flight, in arrival order.
// Periods the history holds keep its candle. When the server appended its live
// candle (now the building one), that period keeps the server's state and the
// periods between the history and it are built from these trades ahead of it.
// Later periods build normally. Returns the first period not in the history.
int64_t CandleManager::fold_pending_trades() {
    const int64_t held = candles_.empty() ? std::numeric_limits<int64_t>::min()
                                          : candles_.back().timestamp_ms;
    const bool has_live = has_current_candle_;
    const Terminal::Candle live = current_candle_;
    has_current_candle_ = false;
    bool live_restored = !has_live;
    int64_t first_live = 0;
    for (const auto& trade : pending_trades_) {
        const int64_t period = get_candle_timestamp(trade.timestamp_ms);
        if (period <= held) continue;
        if (!live_restored && period >= live.timestamp_ms) {
            finalize_current_candle();
            current_candle_ = live;
            has_current_candle_ = true;
            live_restored = true;
        }
        if (first_live == 0) first_live = period;
        append_tick(trade.timestamp_ms, trade.price);
        if (has_live && period == live.timestamp_ms) continue;
        build_candle_from_trade(trade);
    }
    if (!live_restored) {
        finalize_current_candle();
        current_candle_ = live;
        has_current_candle_ = true;
    }
    pending_trades_.clear();
    return first_live;
}

// Whether a batch marked as_of_ms answers the clock this series last asked
// for. An answer stops at that clock, at the start of its minute (a server
// holding no trades there, a pack's one-minute seed) or at the start of its
// second (a pack's one-second seed).
bool CandleManager::answers_clock(int64_t as_of_ms) const {
    const int64_t clock = history_clock_ms_;
    return as_of_ms == clock || as_of_ms == clock / 60000 * 60000 || as_of_ms == clock / 1000 * 1000;
}

// An answer that stops before the clock it was asked for leaves out the
// prints from there to the clock, and on a timeframe switch or a chart joining
// the tape nothing plays them again. They are the manager's own played prints
// (a switch) or the running manager's (a join).
void CandleManager::fold_played(int64_t from_ms, int64_t before_ms) {
    auto fold = [&](const auto& prints) {
        auto it = std::lower_bound(prints.begin(), prints.end(), from_ms,
            [](const Terminal::Trade& t, int64_t ts) { return t.timestamp_ms < ts; });
        for (; it != prints.end() && it->timestamp_ms < before_ms; ++it) build_candle_from_trade(*it);
    };
    if (!joined_prints_.empty()) fold(joined_prints_);
    else fold(realtime_trades_.trades());
    joined_prints_.clear();
}

// The prints a replay kept while its history was loading (a timeframe switch
// or a chart joining the tape), in arrival order, behind the batch. Those the
// history already holds are dropped by apply_trade's as-of floor.
void CandleManager::fold_replay_trades() {
    if (pending_trades_.empty()) return;
    std::vector<Terminal::Trade> kept;
    kept.swap(pending_trades_);
    for (const auto& trade : kept) apply_trade(trade);
}

// A replay batch that rebuilt the series ends at the clock it was asked for.
//
// as_of_ms > 0: the server (or the pack engine) answered as of that time. The
// batch holds nothing traded at or after it, and its last candle, when the
// time falls inside its period, is that period exactly as the tape had played
// it: it becomes the forming candle as it is. Tape prints before as_of_ms are
// already in the history and are ignored from here on (replay_floor_ms_).
//
// as_of_ms == 0 (a page prepended to existing candles, a server before
// 2026-11-30, a pack without one-minute seeds): the as-of floor is left as it
// is. The batch ends at `bucket < playhead + 1`, so the LAST candle is the
// playhead's own period whenever the playhead sits mid-period, and it carries
// the FULL period's OHLCV, including data that has not been replayed yet.
// Leaving it finalized leaks the future (the giant active candle with a wick
// playback hasn't reached). Popping a candle from a period the playhead has
// ALREADY LEFT is just as wrong: it flattens real, fully-played history
// (boundary-aligned deep-link anchors and boundary-snapped scrubber seeks hit
// exactly that case). So: pop as the building candle ONLY when the last
// candle's period contains the playhead, and reset it to its open.
void CandleManager::adopt_replay_building_candle(int64_t as_of_ms) {
    if (candles_.empty()) {
        carried_candle_valid_ = false;
        return;
    }
    const int64_t tf_ms = timeframe_seconds_ * 1000;
    const auto& last = candles_.back();
    if (as_of_ms > 0) {
        replay_floor_ms_ = as_of_ms;
        carried_candle_valid_ = false;
        if (as_of_ms > last.timestamp_ms && as_of_ms < last.timestamp_ms + tf_ms) {
            bool forming = true;
            if (!has_current_candle_) {
                current_candle_ = last;
            } else if (current_candle_.timestamp_ms == last.timestamp_ms) {
                // The tape opened before this page arrived (a replay's first
                // page is not waited for): the forming candle holds the prints
                // from as_of_ms on, and the page what traded before them.
                Terminal::Candle joined = last;
                joined.high = std::max(last.high, current_candle_.high);
                joined.low = std::min(last.low, current_candle_.low);
                joined.close = current_candle_.close;
                joined.volume += current_candle_.volume;
                joined.vbuy += current_candle_.vbuy;
                joined.vsell += current_candle_.vsell;
                joined.tbuy += current_candle_.tbuy;
                joined.tsell += current_candle_.tsell;
                current_candle_ = joined;
            } else {
                forming = false;  // The tape is already past this period: it stays history.
            }
            if (forming) {
                current_candle_.final = false;
                has_current_candle_ = true;
                candles_.pop_back();
                mark_dirty();
            }
        }
        // The answer stopped before the clock, and the tape will not play
        // that stretch again (a seek's tape does, from the answer's time on).
        if (tape_continues_ && as_of_ms < history_clock_ms_) {
            fold_played(as_of_ms, history_clock_ms_);
            replay_floor_ms_ = history_clock_ms_;
            mark_dirty();
        }
        return;
    }
    const int64_t playhead = replay_playhead_ms();
    if (playhead < last.timestamp_ms || playhead >= last.timestamp_ms + tf_ms) {
        carried_candle_valid_ = false;
        return;
    }
    if (has_current_candle_ && current_candle_.timestamp_ms == last.timestamp_ms) {
        current_candle_.open = last.open;
    } else {
        current_candle_ = last;
        has_current_candle_ = true;
    }
    if (timeframe_seconds_ >= 60) {
        // The aggregate tables serve full-period candles - reset to the open so
        // replayed trades rebuild only what has actually played.
        current_candle_.high   = current_candle_.open;
        current_candle_.low    = current_candle_.open;
        current_candle_.close  = current_candle_.open;
        current_candle_.volume = 0;
        current_candle_.vbuy   = 0;
        current_candle_.vsell  = 0;
        current_candle_.tbuy   = 0;
        current_candle_.tsell  = 0;
        // TF switch carried the played slice of this period from the old
        // (finer) timeframe's candles: restore it so the building candle does
        // not restart flat mid-period. The batch open stays authoritative (the
        // old TF's coverage may begin after the period start).
        if (carried_candle_valid_ &&
            carried_candle_.timestamp_ms == current_candle_.timestamp_ms) {
            current_candle_.high   = std::max(carried_candle_.high, current_candle_.open);
            current_candle_.low    = std::min(carried_candle_.low,  current_candle_.open);
            current_candle_.close  = carried_candle_.close;
            current_candle_.volume = carried_candle_.volume;
            current_candle_.trade_stats_unavailable = carried_candle_.trade_stats_unavailable;
            current_candle_.vbuy   = carried_candle_.vbuy;
            current_candle_.vsell  = carried_candle_.vsell;
            current_candle_.tbuy   = carried_candle_.tbuy;
            current_candle_.tsell  = carried_candle_.tsell;
        }
    }
    // Sub-minute batches aggregate trades strictly before the request end, so
    // they are already exact to the playhead - keep their OHLCV as-is.
    carried_candle_valid_ = false;
    candles_.pop_back();
    mark_dirty();
}

// ═══════════════════════════════════════════════════════════════════════════════
// Auto-Load (Scroll)
// ═══════════════════════════════════════════════════════════════════════════════

bool CandleManager::should_load_more(double visible_x_min) const {
    if (is_loading() || candles_.empty()) return false;
    if (visible_x_min <= 0) return false;
    const double oldest_time = static_cast<double>(oldest_candle_timestamp_);
    const double distance = visible_x_min - oldest_time;
    // Load if we're within 30% of visible range from the oldest candle, or past it
    // Use a fixed trigger based on timeframe
    const double trigger = static_cast<double>(timeframe_seconds_) * 1000.0 *
                           static_cast<double>(visible_candles_for_timeframe()) * 0.3;

    return (distance >= 0 && distance < trigger) || (distance < 0);
}

void CandleManager::check_and_load_more(double visible_x_min) {
    if (!initial_load_complete_ || is_loading() || candles_.empty()) return;

    const auto now = std::chrono::steady_clock::now();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        now - last_load_time_).count();
    if (elapsed < LOAD_COOLDOWN_MS) return;

    if (should_load_more(visible_x_min)) {
        older_pending_ = true;
        last_load_time_ = now;
        stream_mgr_.request_historical_candles(
            pair_, timeframe_seconds_,
            scroll_load_count_,
            oldest_candle_timestamp_ - 1
        );
    }
}

// SoA Cache Rebuild

void CandleManager::rebuild_cache() const {
    // Runs at most once/frame (lazy, via ensure_cache) but copies the WHOLE
    // deque - cost scales with loaded candles. Section shows up in the perf
    // overlay when replay 15s-tick merges keep dirtying the cache.
    ProfileScope _ps("SoARebuild");
    const size_t n = candles_.size();

    cached_timestamps_.clear();
    cached_opens_.clear();
    cached_highs_.clear();
    cached_lows_.clear();
    cached_closes_.clear();
    cached_volumes_.clear();
    cached_vbuys_.clear();
    cached_vsells_.clear();

    cached_timestamps_.reserve(n);
    cached_opens_.reserve(n);
    cached_highs_.reserve(n);
    cached_lows_.reserve(n);
    cached_closes_.reserve(n);
    cached_volumes_.reserve(n);
    cached_vbuys_.reserve(n);
    cached_vsells_.reserve(n);

    for (const auto& c : candles_) {
        cached_timestamps_.push_back(static_cast<double>(c.timestamp_ms));
        cached_opens_.push_back(c.open);
        cached_highs_.push_back(c.high);
        cached_lows_.push_back(c.low);
        cached_closes_.push_back(c.close);
        cached_volumes_.push_back(c.volume);
        cached_vbuys_.push_back(c.vbuy);
        cached_vsells_.push_back(c.vsell);
    }

    // ── Heikin Ashi derived SoA (recursive over the real OHLC) ──────────────
    // HA_close = (O+H+L+C)/4; HA_open seeds at (O0+C0)/2 then rolls forward as
    // (HA_open[i-1]+HA_close[i-1])/2; HA_high/low fold in the HA body. Path-
    // dependent from the oldest loaded candle, so a scroll-load prepend repaints
    // the left edge slightly (matches every platform) - automatic via this
    // full rebuild under cache_dirty_.
    cached_ha_opens_.clear();
    cached_ha_highs_.clear();
    cached_ha_lows_.clear();
    cached_ha_closes_.clear();
    cached_ha_opens_.reserve(n);
    cached_ha_highs_.reserve(n);
    cached_ha_lows_.reserve(n);
    cached_ha_closes_.reserve(n);
    for (size_t i = 0; i < n; i++) {
        const double o = cached_opens_[i];
        const double h = cached_highs_[i];
        const double l = cached_lows_[i];
        const double c = cached_closes_[i];
        const double ha_close = (o + h + l + c) * 0.25;
        const double ha_open  = (i == 0)
            ? (o + c) * 0.5
            : (cached_ha_opens_[i - 1] + cached_ha_closes_[i - 1]) * 0.5;
        const double ha_high = std::max({h, ha_open, ha_close});
        const double ha_low  = std::min({l, ha_open, ha_close});
        cached_ha_opens_.push_back(ha_open);
        cached_ha_highs_.push_back(ha_high);
        cached_ha_lows_.push_back(ha_low);
        cached_ha_closes_.push_back(ha_close);
    }

    cache_dirty_ = false;
}
