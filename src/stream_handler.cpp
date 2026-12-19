#include <emscripten.h>
#include "stream_handler.h"
#include "core/data_thread.h"
#include "core/stream_presence.h"

using json = nlohmann::json;

// Pack replay request hook (Hot Replay Path B) - consulted by REPLAY-mode
// managers before the WebSocket; see stream_handler.h.
std::function<bool(const std::string&)> StreamManager::pack_request_hook_;

// Recorded-microstructure history methods that the backend gates to the
// viewer's replay entitlement (footprint, heatmap, OI, funding, VPIN). The
// backend decides access from the signed token; the client simply attaches the
// one the host holds, as it already does for liqmap2 and liq-levels history.
// Candles are deliberately absent: OHLCV history stays open for the free chart.
static bool is_gated_history_method(const std::string& m) {
    return m == "get_footprint_history" || m == "get_historical_heatmap" ||
           m == "get_historical_oi" || m == "get_historical_funding" ||
           m == "get_historical_vpin";
}

// attach_history_token returns message unchanged unless it is a gated-history
// request, in which case it stamps data.entitlement_token with the host's
// current replay token. Harmless when the backend gate is off (the field is
// ignored), required once it is on.
static std::string attach_history_token(const std::string& message) {
    // Cheap guard: only parse when a gated method name is present at all.
    if (message.find("get_footprint_history") == std::string::npos &&
        message.find("get_historical_heatmap") == std::string::npos &&
        message.find("get_historical_oi") == std::string::npos &&
        message.find("get_historical_funding") == std::string::npos &&
        message.find("get_historical_vpin") == std::string::npos) {
        return message;
    }
    auto request = json::parse(message, nullptr, false);
    if (request.is_discarded() || !request.contains("method") ||
        !request["method"].is_string() ||
        !is_gated_history_method(request["method"].get<std::string>())) {
        return message;
    }
    const char* token = emscripten_run_script_string("window.__EDGEDEPTH_REPLAY_TOKEN__ || ''");
    request["data"]["entitlement_token"] = token ? token : "";
    return request.dump();
}

void StreamManager::send_message(const std::string& message) const {
    // Pack replay: the engine owns every replay-context request (candle
    // backfills etc.) - nothing may leak to the box from a pack session.
    if (replay_mode_ && pack_request_hook_ && pack_request_hook_(message)) {
        return;
    }
    if (ws_ <= 0) return;
    // Guard: only send when socket is actually OPEN (readyState == 1)
    // is_connected_ on WebSocketClient is set in on_open, but StreamManager
    // holds the raw handle and can be called before on_open fires.
    unsigned short ready_state = 0;
    emscripten_websocket_get_ready_state(ws_, &ready_state);
    if (ready_state != 1) {  // 1 = OPEN
        return;
    }
    emscripten_websocket_send_utf8_text(ws_, attach_history_token(message).c_str());
}
// void StreamManager::send_message(const std::string& message) const {
//     if (ws_ == 0) {
//         printf("Error: Cannot send message, WebSocket not connected (handle = 0)\n");
//         return;
//     }
//     emscripten_websocket_send_utf8_text(ws_, message.c_str());
//     printf("Sent message: %s\n", message.c_str());
// }

// These payloads go directly to their managers in MessageHandler.
// Keep owners here so reconnect and replay transitions retain the subscription.
bool StreamManager::dispatch_backlogged() const { return dispatch_queue_ && dispatch_queue_->backlogged(); }
uint64_t StreamManager::dispatch_dropped() const { return dispatch_queue_ ? dispatch_queue_->dropped_total() : 0; }

void StreamManager::subscribe_direct(const StreamKey& key, void* owner) {
    auto& owners = direct_subs_[key];
    if (std::find(owners.begin(), owners.end(), owner) != owners.end()) return;
    if (owners.empty() && !orderbook_subs_.contains(key)) send_subscribe(key);
    owners.push_back(owner);
}

void StreamManager::unsubscribe_direct(const StreamKey& key, void* owner) {
    const auto it = direct_subs_.find(key);
    if (it == direct_subs_.end()) return;
    auto& owners = it->second;
    std::erase(owners, owner);
    if (owners.empty()) {
        if (!orderbook_subs_.contains(key)) send_unsubscribe(key);
        direct_subs_.erase(it);
    }
}

// Restart only an owned depth subscription. The fresh seed must still pass
// the orderbook owner's sequence checks; ownership and callbacks are retained.
bool StreamManager::refresh_orderbook(const StreamKey& key, int64_t now_ms) {
    if (key.stream_type != Terminal::Stream::Orderbook || ws_ <= 0 ||
        replay_mode_ || live_subscriptions_paused_ ||
        (!direct_subs_.contains(key) && !orderbook_subs_.contains(key))) return false;
    unsigned short state = 0;
    if (emscripten_websocket_get_ready_state(ws_, &state) != EMSCRIPTEN_RESULT_SUCCESS || state != 1)
        return false;
    auto it = depth_refresh_ms_.find(key);
    if (it != depth_refresh_ms_.end() && now_ms - it->second < 5000) return false;
    depth_refresh_ms_[key] = now_ms;
    send_unsubscribe(key);
    send_subscribe(key);
    return true;
}

void StreamManager::subscribe_trades(StreamKey key, StreamHandler<Terminal::Trade> handler) {
    if (trade_subs_.find(key) == trade_subs_.end()) {
        send_subscribe(key);
    }
    trade_subs_[key].push_back(handler);
}

void StreamManager::subscribe_orderbook(const StreamKey& key) {
    if (const auto it = orderbook_subs_.find(key); it == orderbook_subs_.end()) {
        // Insert empty vector just to track refcount
        orderbook_subs_[key] = {};
        if (!direct_subs_.contains(key)) send_subscribe(key);
    }
}

// void StreamManager::subscribe_orderbook(StreamKey key, StreamHandler<Terminal::Orderbook> handler) {
//     if (orderbook_subs_.find(key) == orderbook_subs_.end()) {
//         send_subscribe(key);
//     }
//     orderbook_subs_[key].push_back(handler);
// }

void StreamManager::subscribe_candles(const StreamKey& key, StreamHandler<Terminal::Candle> handler) {
    // Only send server-side subscribe if neither candle_subs_ nor candle_batch_subs_
    // have registered for this key yet. subscribe_candles_batch() may have already
    // sent the subscribe - sending it twice causes the server to create duplicate
    // NATS consumers, doubling every candle/stat/volume message on this stream.
    if (candle_subs_.find(key) == candle_subs_.end() &&
        candle_batch_subs_.find(key) == candle_batch_subs_.end()) {
        send_subscribe(key);
    }
    candle_subs_[key].push_back(handler);
}

void StreamManager::subscribe_candles_batch(const StreamKey& key, const StreamBatchHandler<Terminal::Candle> handler) {
    candle_batch_subs_[key].push_back(handler);
    // Only send subscribe if this is the FIRST subscription to this key
    if (candle_subs_.find(key) == candle_subs_.end() && candle_batch_subs_[key].size() == 1) {
        send_subscribe(key);  // Only subscribe once
    }
}

void StreamManager::subscribe_stats(const StreamKey& key, StreamHandler<Terminal::Stat> handler) {
    if (stats_subs_.find(key) == stats_subs_.end()) {
        send_subscribe(key);
    }
    stats_subs_[key].push_back(handler);
}

void StreamManager::subscribe_volume(const StreamKey& key, StreamHandler<Terminal::Volume> handler) {
    // Volume is a distinct sampler subscription, shared by chart and Stats.
    if (!volume_subs_.contains(key)) send_subscribe(key);
    volume_subs_[key].push_back(handler);
}

void StreamManager::unsubscribe_volume(const StreamKey& key, void* widget_ptr) {
    unsubscribe_impl(volume_subs_, key, widget_ptr);
}

void StreamManager::unsubscribe_trades(const StreamKey &key, void* widget_ptr) {
    unsubscribe_impl(trade_subs_, key, widget_ptr);
}

void StreamManager::unsubscribe_candles(const StreamKey &key, void* widget_ptr) {
    bool removed = false;

    if (auto it = candle_subs_.find(key); it != candle_subs_.end()) {
        auto& handlers = it->second;
        const size_t before = handlers.size();
        handlers.erase(
            std::remove_if(handlers.begin(), handlers.end(),
                [widget_ptr](const StreamHandler<Terminal::Candle>& h) {
                    return h.widget_ptr == widget_ptr;
                }),
            handlers.end());
        removed = removed || handlers.size() != before;
        if (handlers.empty()) candle_subs_.erase(it);
    }

    if (auto it = candle_batch_subs_.find(key); it != candle_batch_subs_.end()) {
        auto& handlers = it->second;
        const size_t before = handlers.size();
        handlers.erase(
            std::remove_if(handlers.begin(), handlers.end(),
                [widget_ptr](const StreamBatchHandler<Terminal::Candle>& h) {
                    return h.widget_ptr == widget_ptr;
                }),
            handlers.end());
        removed = removed || handlers.size() != before;
        if (handlers.empty()) candle_batch_subs_.erase(it);
    }

    // A candle stream has two client callback maps but only one server-side
    // subscription. Release it only after both maps have lost this key.
    if (removed && candle_subs_.find(key) == candle_subs_.end() &&
        candle_batch_subs_.find(key) == candle_batch_subs_.end()) {
        send_unsubscribe(key);
    }
}

void StreamManager::unsubscribe_orderbook(const StreamKey &key, void* widget_ptr) {
    unsubscribe_impl(orderbook_subs_, key, widget_ptr);
}

void StreamManager::unsubscribe_stats(const StreamKey &key, void* widget_ptr) {
    unsubscribe_impl(stats_subs_, key, widget_ptr);
}

// WS4 Observed markers - discrete @forceOrder liquidation events. Live comes
// from the LIQUIDATIONS NATS stream (numeric stream id 5 in the subscribe
// JSON); replay comes from the archive bundle / the liquidation_events DB
// seed, delivered through the same STREAM_LIQUIDATIONS payload path.
void StreamManager::subscribe_liquidations(const StreamKey& key,
                                           StreamHandler<Terminal::Liquidation> handler) {
    if (liquidation_subs_.find(key) == liquidation_subs_.end()) {
        send_subscribe(key);
    }
    liquidation_subs_[key].push_back(handler);
}

void StreamManager::unsubscribe_liquidations(const StreamKey& key, void* widget_ptr) {
    unsubscribe_impl(liquidation_subs_, key, widget_ptr);
}

void StreamManager::subscribe_patterns(
    const StreamKey& key,
    StreamHandler<Terminal::PatternOverlay> handler) {
    if (pattern_subs_.find(key) == pattern_subs_.end()) {
        send_subscribe(key);
    }
    pattern_subs_[key].push_back(handler);
}

void StreamManager::unsubscribe_patterns(const StreamKey& key, void* widget_ptr) {
    unsubscribe_impl(pattern_subs_, key, widget_ptr);
}

void StreamManager::request_historical_candles(const Terminal::Pair& pair, int64_t timeframe, size_t count, int64_t end_time) const {
    json request = {
        {"method", "get_historical_candles"},
        {"data", {
                {"pair", {
                    {"exchange", pair.exchange},
                    {"symbol", pair.symbol}
                }},
                {"timeframe", timeframe},
                {"count", count}
        }}
    };
    if (end_time > 0) {
        request["data"]["end_time"] = end_time;
    }
    send_message(request.dump());
}

void StreamManager::request_candles_before(
    const Terminal::Pair& pair, int64_t timeframe,
    int64_t before_timestamp_ms, size_t count, bool as_of) const
{
    json request = {
        {"method", "get_historical_candles"},
        {"data", {
            {"pair", {
                {"exchange", pair.exchange},
                {"symbol", pair.symbol}
            }},
            {"timeframe", timeframe},
            {"count", count},
            {"end_time", before_timestamp_ms}
        }}
    };
    // A server without as_of ignores it and sends the whole period, unmarked.
    if (as_of) request["data"]["as_of"] = true;
    send_message(request.dump());
}

void StreamManager::request_replay_preview_candles(const Terminal::Pair& pair, int64_t timeframe) const {
    json request = {
        {"method", "get_replay_preview_candles"},
        {"data", {
            {"pair", {
                {"exchange", pair.exchange},
                {"symbol", pair.symbol}
            }},
            {"timeframe", timeframe}
        }}
    };
    send_message(request.dump());
}

void StreamManager::request_historical_oi(const Terminal::Pair& pair, int64_t timeframe, int count) const {
    json request = {
        {"method", "get_historical_oi"},
        {"data", {
            {"pair", {
                {"exchange", pair.exchange},
                {"symbol", pair.symbol}
            }},
            {"timeframe", timeframe},
            {"count", count}
        }}
    };
    send_message(request.dump());
}

void StreamManager::request_historical_funding(const Terminal::Pair& pair, int64_t timeframe, int count) const {
    json request = {
        {"method", "get_historical_funding"},
        {"data", {
            {"pair", {
                {"exchange", pair.exchange},
                {"symbol", pair.symbol}
            }},
            {"timeframe", timeframe},
            {"count", count}
        }}
    };
    send_message(request.dump());
}

void StreamManager::request_historical_vpin(const Terminal::Pair& pair, int64_t start_ms,
                                            int64_t end_ms, int count) const {
    json request = {
        {"method", "get_historical_vpin"},
        {"data", {
            {"pair", {
                {"exchange", pair.exchange},
                {"symbol", pair.symbol}
            }},
            {"count", count}
        }}
    };
    // F3 absolute range - only send what's set; the server defaults +
    // replay-clamps the rest (no future leak during replay sessions).
    if (start_ms > 0) request["data"]["start_ms"] = start_ms;
    if (end_ms > 0)   request["data"]["end_ms"] = end_ms;
    send_message(request.dump());
}

void StreamManager::request_historical_heatmap(const Terminal::Pair &pair, const std::string &mode, int64_t start_time_ms, int64_t end_time_ms, int64_t timeframe) const {
    json request = {
        {"method", "get_historical_heatmap"},
        {"data", {
                {"pair", {
                    {"exchange", pair.exchange},
                    {"symbol", pair.symbol}
                }},
                {"mode", mode},
                {"timeframe", timeframe},
                {"start_time", start_time_ms},
                {"end_time", end_time_ms}
        }}
    };
    send_message(request.dump());
}


template<typename T>
void StreamManager::unsubscribe_impl(
    std::map<StreamKey, std::vector<StreamHandler<T>>> &subs,
    StreamKey key,
    void* widget_ptr) {
    auto it = subs.find(key);
    if (it == subs.end()) return;

    auto& handlers = it->second;
    handlers.erase(
        std::remove_if(handlers.begin(), handlers.end(),
            [widget_ptr](const StreamHandler<T>& h) {
                return h.widget_ptr == widget_ptr;
            }),
            handlers.end()
    );
    if (handlers.empty()) {
        send_unsubscribe(key);
        subs.erase(it);
    }
}

void StreamManager::dispatch_trade(const StreamKey& key, const Terminal::Trade& trade) {
    if (dispatch_queue_) {
        dispatch_queue_->push({[key, trade](StreamManager& sm) {
            sm.dispatch_trade_impl(key, trade);
        }});
        return;
    }
    dispatch_trade_impl(key, trade);
}

void StreamManager::dispatch_trade_impl(const StreamKey& key, const Terminal::Trade& trade) {
    if (auto it = trade_subs_.find(key); it != trade_subs_.end()) {
        for (auto&[widget_ptr, callback] : it->second) {
            callback(widget_ptr, trade);
        }
    }
}

void StreamManager::dispatch_candle(const StreamKey& key, const Terminal::Candle& candle) {
    if (dispatch_queue_) {
        dispatch_queue_->push({[key, candle](StreamManager& sm) {
            sm.dispatch_candle_impl(key, candle);
        }});
        return;
    }
    dispatch_candle_impl(key, candle);
}

void StreamManager::dispatch_candle_impl(const StreamKey& key, const Terminal::Candle& candle) {
    if (const auto it = candle_subs_.find(key); it != candle_subs_.end()) {
        for (auto&[widget_ptr, callback] : it->second) {
            callback(widget_ptr, candle);
        }
    } else {
        static int miss_count = 0;
        if (++miss_count <= 3) {
        }
    }
}

void StreamManager::dispatch_candles(const StreamKey& key, const std::span<const Terminal::Candle> batch) {
    if (dispatch_queue_) {
        // Must copy the span data since it won't outlive this call
        std::vector<Terminal::Candle> batch_copy(batch.begin(), batch.end());
        dispatch_queue_->push({[key, bc = std::move(batch_copy)](StreamManager& sm) {
            sm.dispatch_candles_impl(key, std::span<const Terminal::Candle>(bc));
        }});
        return;
    }
    dispatch_candles_impl(key, batch);
}

void StreamManager::dispatch_candles_impl(const StreamKey& key, const std::span<const Terminal::Candle> batch) {
    if (const auto it = candle_batch_subs_.find(key); it != candle_batch_subs_.end()) {
        for (auto& [widget_ptr, callback] : it->second) {
            callback(widget_ptr, batch);
        }
    }
}

void StreamManager::dispatch_volume(const StreamKey& key, const Terminal::Volume& volume) {
    if (dispatch_queue_) {
        dispatch_queue_->push({[key, volume](StreamManager& sm) {
            sm.dispatch_volume_impl(key, volume);
        }});
        return;
    }
    dispatch_volume_impl(key, volume);
}

void StreamManager::dispatch_volume_impl(const StreamKey& key, const Terminal::Volume& volume) {
    if (const auto it = volume_subs_.find(key); it != volume_subs_.end()) {
        for (auto&[widget_ptr, callback] : it->second) {
            callback(widget_ptr, volume);
        }
    }
}

void StreamManager::dispatch_stat(const StreamKey& key, const Terminal::Stat& stat) {
    if (dispatch_queue_) {
        dispatch_queue_->push({[key, stat](StreamManager& sm) {
            sm.dispatch_stat_impl(key, stat);
        }});
        return;
    }
    dispatch_stat_impl(key, stat);
}

void StreamManager::dispatch_stat_impl(const StreamKey& key, const Terminal::Stat& stat) {
    if (const auto it = stats_subs_.find(key); it != stats_subs_.end()) {
        for (auto&[widget_ptr, callback] : it->second) {
            callback(widget_ptr, stat);
        }
    }
}

void StreamManager::dispatch_liquidation(const StreamKey& key, const Terminal::Liquidation& liq) {
    if (dispatch_queue_) {
        dispatch_queue_->push({[key, liq](StreamManager& sm) {
            sm.dispatch_liquidation_impl(key, liq);
        }});
        return;
    }
    dispatch_liquidation_impl(key, liq);
}

void StreamManager::dispatch_liquidation_impl(const StreamKey& key, const Terminal::Liquidation& liq) {
    if (const auto it = liquidation_subs_.find(key); it != liquidation_subs_.end()) {
        for (auto&[widget_ptr, callback] : it->second) {
            callback(widget_ptr, liq);
        }
    }
}

void StreamManager::dispatch_pattern(const StreamKey& key, const Terminal::PatternOverlay& pattern) {
    if (dispatch_queue_) {
        dispatch_queue_->push({[key, pattern](StreamManager& sm) {
            sm.dispatch_pattern_impl(key, pattern);
        }});
        return;
    }
    dispatch_pattern_impl(key, pattern);
}

void StreamManager::dispatch_pattern_impl(
    const StreamKey& key,
    const Terminal::PatternOverlay& pattern) {
    if (const auto it = pattern_subs_.find(key); it != pattern_subs_.end()) {
        for (auto& [widget_ptr, callback] : it->second) {
            callback(widget_ptr, pattern);
        }
    }
}

void StreamManager::send_subscribe(const StreamKey& key) const {
    if (ws_ <= 0 || replay_mode_ || live_subscriptions_paused_) return;
    // Presence tracking keys off live subscriptions only: replay data comes
    // from the pack or the box and its gaps are not the feed's fault.
    StreamPresence::instance().note_subscribed(static_cast<uint32_t>(key.stream_type));
    auto msg = Terminal::create_subscribe_message(
        key.pair.exchange,
        key.pair.symbol,
        key.stream_type,
        key.timeframe
    );
    if (key.stream_type == Terminal::Stream::LiquidationLevels ||
        key.stream_type == Terminal::Stream::PatternAdmin ||
        key.stream_type == Terminal::Stream::LiqMapV2 ||
        key.stream_type == Terminal::Stream::LiqMapV2Rails ||
        key.stream_type == Terminal::Stream::HLRails) {
        // The host seeds this before boot and refreshes it. Re-read on every
        // subscribe, including reconnect and return from replay.
        const char* token = emscripten_run_script_string("window.__EDGEDEPTH_REPLAY_TOKEN__ || ''");
        auto request = json::parse(msg);
        request["data"]["entitlement_token"] = token ? token : "";
        msg = request.dump();
    }
    emscripten_websocket_send_utf8_text(ws_, msg.c_str());
}

// The one definition of "this client holds a server-side subscription for key".
// It must agree with the subscribe_* functions above, which are the only callers
// of send_subscribe:
//
//   trades / stats / liquidations / patterns  subscribe on the first handler, so
//                                             a non-empty vector means subscribed
//   orderbook                                 subscribes on first use and stores an
//                                             EMPTY vector purely as a refcount, so
//                                             PRESENCE is the predicate, not size
//   candles                                   one subscribe covers candle_subs_ and
//                                             candle_batch_subs_, so the two are
//                                             unioned and visited once
//   volumes                                   subscribes on the first handler too
template <typename Fn>
void StreamManager::for_each_server_subscription(Fn&& fn) const {
    auto visit_handlers = [&](const auto& subs) {
        for (const auto& [key, handlers] : subs) {
            if (!handlers.empty()) fn(key);
        }
    };
    visit_handlers(direct_subs_);
    visit_handlers(trade_subs_);
    visit_handlers(stats_subs_);
    visit_handlers(volume_subs_);
    visit_handlers(liquidation_subs_);
    visit_handlers(pattern_subs_);
    // Presence, not size: the vector is always empty here by design.
    for (const auto& [key, handlers] : orderbook_subs_) {
        (void)handlers;
        if (!direct_subs_.contains(key)) fn(key);
    }
    // One subscribe covers both candle maps, so emit each key once.
    for (const auto& [key, handlers] : candle_subs_) {
        if (!handlers.empty()) fn(key);
    }
    for (const auto& [key, handlers] : candle_batch_subs_) {
        if (handlers.empty()) continue;
        const auto it = candle_subs_.find(key);
        if (it != candle_subs_.end() && !it->second.empty()) continue;  // already emitted
        fn(key);
    }
}

void StreamManager::update_websocket_handle(EMSCRIPTEN_WEBSOCKET_T ws) {
    ++connection_generation_;
    ws_ = ws;
    if (ws_ <= 0 || live_subscriptions_paused_) return;
    // Re-establish everything the box knew about on the OLD socket. Same set as
    // pause/resume: the hand-written list this replaced omitted candles entirely,
    // so a reconnect used to leave the chart with no live candle feed.
    for_each_server_subscription([this](const StreamKey& key) { send_subscribe(key); });
}

void StreamManager::pause_live_subscriptions() {
    ++connection_generation_;
    live_subscriptions_paused_ = true;
    for_each_server_subscription([this](const StreamKey& key) { send_unsubscribe(key); });
}

void StreamManager::resume_live_subscriptions() {
    ++connection_generation_;
    live_subscriptions_paused_ = false;
    for_each_server_subscription([this](const StreamKey& key) { send_subscribe(key); });
}

void StreamManager::send_unsubscribe(const StreamKey& key) const {
    if (replay_mode_) return;  // Replay data comes from Replayer, not live NATS
    auto msg = Terminal::create_unsubscribe_message(
        key.pair.exchange,
        key.pair.symbol,
        key.stream_type,
        key.timeframe
    );
    emscripten_websocket_send_utf8_text(ws_, msg.c_str());
}

template void StreamManager::unsubscribe_impl(
    std::map<StreamKey, std::vector<StreamHandler<Terminal::Trade>>>&,
    StreamKey, void*);
template void StreamManager::unsubscribe_impl(
    std::map<StreamKey, std::vector<StreamHandler<Terminal::Orderbook>>>&,
    StreamKey, void*);
template void StreamManager::unsubscribe_impl(
    std::map<StreamKey, std::vector<StreamHandler<Terminal::Stat>>>&,
    StreamKey, void*);
template void StreamManager::unsubscribe_impl(
    std::map<StreamKey, std::vector<StreamHandler<Terminal::Candle>>>&,
    StreamKey, void*);
template void StreamManager::unsubscribe_impl(
    std::map<StreamKey, std::vector<StreamHandler<Terminal::PatternOverlay>>>&,
    StreamKey, void*);

// V2 map history (get_historical_liqmap2, at most six hours). Free BTC markets need no token, so the
// request goes out with whatever token the host holds and the server decides.
bool StreamManager::request_historical_liqmap2(const Terminal::Pair& pair, int64_t start_ms, int64_t end_ms) const {
    unsigned short ready = 0;
    if (ws_ <= 0 || emscripten_websocket_get_ready_state(ws_, &ready) != EMSCRIPTEN_RESULT_SUCCESS || ready != 1) return false;
    const char* token = emscripten_run_script_string("window.__EDGEDEPTH_REPLAY_TOKEN__ || ''");
    json request = {{"method", "get_historical_liqmap2"}, {"data", {
        {"pair", {{"exchange", pair.exchange}, {"symbol", pair.symbol}}},
        {"start_ms", start_ms}, {"end_ms", end_ms}, {"entitlement_token", token ? token : ""}
    }}};
    send_message(request.dump());
    return true;
}

// V2 rails history (get_historical_liqmap2_rails, at most seven days a read): the map's access split.
bool StreamManager::request_historical_liqmap2_rails(const Terminal::Pair& pair, int64_t start_ms, int64_t end_ms) const {
    unsigned short ready = 0;
    if (ws_ <= 0 || emscripten_websocket_get_ready_state(ws_, &ready) != EMSCRIPTEN_RESULT_SUCCESS || ready != 1) return false;
    // Public since 2026-10-11: free markets (BTC) need no token, so an anonymous viewer still asks; the server
    // refuses a paid market without one.
    const char* token = emscripten_run_script_string("window.__EDGEDEPTH_REPLAY_TOKEN__ || ''");
    json request = {{"method", "get_historical_liqmap2_rails"}, {"data", {
        {"pair", {{"exchange", pair.exchange}, {"symbol", pair.symbol}}},
        {"start_ms", start_ms}, {"end_ms", end_ms}, {"entitlement_token", token ? token : ""}
    }}};
    send_message(request.dump());
    return true;
}

// One coin's stored Hyperliquid rails alive within [start, end] (get_historical_hl_rails, stream 43). Free on BTC,
// so an anonymous viewer still asks; the server refuses another coin without a paid token.
bool StreamManager::request_historical_hl_rails(const Terminal::Pair& coin, int64_t start_ms, int64_t end_ms) const {
    unsigned short ready = 0;
    if (ws_ <= 0 || emscripten_websocket_get_ready_state(ws_, &ready) != EMSCRIPTEN_RESULT_SUCCESS || ready != 1) return false;
    const char* token = emscripten_run_script_string("window.__EDGEDEPTH_REPLAY_TOKEN__ || ''");
    json request = {{"method", "get_historical_hl_rails"}, {"data", {
        {"pair", {{"exchange", coin.exchange}, {"symbol", coin.symbol}}},
        {"start_ms", start_ms}, {"end_ms", end_ms}, {"entitlement_token", token ? token : ""}
    }}};
    send_message(request.dump());
    return true;
}

// The market's rolling V2 scorecard (get_liqmap2_scorecard); same access as the map, answered as JSON.
bool StreamManager::request_liqmap2_scorecard(const Terminal::Pair& pair) const {
    unsigned short ready = 0;
    if (ws_ <= 0 || emscripten_websocket_get_ready_state(ws_, &ready) != EMSCRIPTEN_RESULT_SUCCESS || ready != 1) return false;
    const char* token = emscripten_run_script_string("window.__EDGEDEPTH_REPLAY_TOKEN__ || ''");
    json request = {{"method", "get_liqmap2_scorecard"}, {"data", {
        {"pair", {{"exchange", pair.exchange}, {"symbol", pair.symbol}}}, {"entitlement_token", token ? token : ""}
    }}};
    send_message(request.dump());
    return true;
}

bool StreamManager::request_historical_liq_levels(const Terminal::Pair& pair, int64_t start_ms, int64_t end_ms) const {
    unsigned short ready = 0;
    if (ws_ <= 0 || emscripten_websocket_get_ready_state(ws_, &ready) != EMSCRIPTEN_RESULT_SUCCESS || ready != 1) return false;
    const char* token = emscripten_run_script_string("window.__EDGEDEPTH_REPLAY_TOKEN__ || ''");
    if (!token || !*token) return false;
    json request = {{"method", "get_historical_liq_levels"}, {"data", {
        {"pair", {{"exchange", pair.exchange}, {"symbol", pair.symbol}}},
        {"start_ms", start_ms}, {"end_ms", end_ms}, {"entitlement_token", token}
    }}};
    send_message(request.dump());
    return true;
}
