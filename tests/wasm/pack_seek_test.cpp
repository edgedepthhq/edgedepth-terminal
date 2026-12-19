#include "replayer/pack_replay_engine.h"
#include "replayer/replay_manager.h"
#include "core/message_handler.h"
#include "core/orderbook_manager.h"
#include "core/realtime_archive.h"
#include "stream_handler.h"
#include <cstdio>

std::function<bool(const std::string&)> StreamManager::pack_request_hook_;
// The production block decoder and seek state run here without HTTP or UI.
// The route is unused (the test feeds decoded records to the real book owner).
bool RealtimeArchive::prepare_replay(CandleManager*, int64_t, int64_t) { return true; }
MessageContext ReplayManager::replay_message_context() const { return {}; }
void MessageHandler::route_parsed(const pb::WSPayload&, const MessageContext&) {}

struct PackReplayEngineTest {
    static int run() {
        int failures = 0;
        auto check = [&](bool ok, const char* why) {
            if (!ok) { std::fprintf(stderr, "FAIL: %s\n", why); ++failures; }
        };
        PackReplayEngine engine(nullptr);
        engine.header_.set_start_ts_ms(1000);
        engine.header_.set_end_ts_ms(200000);
        engine.header_.add_blocks()->set_last_ts_ms(50000);
        engine.header_.add_blocks()->set_last_ts_ms(100000);
        engine.header_.add_blocks()->set_last_ts_ms(150000);
        engine.header_ready_ = true;
        engine.control_seek(61000);
        check(engine.next_block_ == 0, "seek reads all depth blocks after opening seed");
        engine.wall_base_ms_ -= 10000;
        check(engine.market_now_ms() == 61000, "clock holds throughout reconstruction");
        check(engine.emit_queue_.size() == 1, "seek ack is deferred until caller transition");
        auto old_generation = engine.generation_;
        engine.control_seek(60000);
        engine.on_fetch(old_generation, 2, 0, nullptr, 0, 206);
        check(engine.fetch_responses_.empty(), "previous seek response cannot enter new generation");

        pb::BookUpdate seed;
        seed.set_snapshot(true); seed.set_timestamp_ms(1000); seed.set_last_update_id(100);
        auto* bid = seed.add_bids(); bid->set_price(100); bid->set_size(2);
        auto* ask = seed.add_asks(); ask->set_price(101); ask->set_size(3);
        OrderbookManager books;
        books.set_replay_mode(true);
        Terminal::Pair pair{"binancef", "fixture"};
        books.apply_orderbook_snapshot_from_pb(pair, seed);
        std::string block;
        auto append = [&](int64_t ts, pb::Stream stream, const std::string& payload) {
            pb::PackFrame frame; frame.set_ts_ms(ts); frame.set_stream(stream); frame.set_payload(payload);
            auto bytes = frame.SerializeAsString(); uint32_t size = bytes.size();
            for (int i=0;i<4;++i) block.push_back(static_cast<char>((size >> (8*i)) & 255));
            block += bytes;
        };
        pb::BookUpdate delta;
        delta.set_first_update_id(101); delta.set_last_update_id(102); delta.set_previous_update_id(100);
        delta.set_timestamp_ms(2000);
        auto* remove = delta.add_bids(); remove->set_price(100); remove->set_size(0);
        auto* replace = delta.add_bids(); replace->set_price(99); replace->set_size(4);
        append(2000, pb::STREAM_ORDERBOOK, delta.SerializeAsString());
        append(3000, pb::STREAM_TRADES, "pre-target trade");
        delta.clear_bids(); delta.set_first_update_id(103); delta.set_last_update_id(104);
        delta.set_previous_update_id(102); delta.set_timestamp_ms(60000);
        append(60000, pb::STREAM_ORDERBOOK, delta.SerializeAsString());
        append(60000, pb::STREAM_TRADES, "target trade");
        delta.set_first_update_id(105); delta.set_last_update_id(106);
        delta.set_previous_update_id(104); delta.set_timestamp_ms(60100);
        append(60100, pb::STREAM_ORDERBOOK, delta.SerializeAsString());
        check(engine.decode_block_into_queue(block), "production block decoder accepts fixture");
        engine.next_block_ = 1;  // the fixture is block 0, as a fetch would have delivered it
        const size_t first_block_frames = engine.frame_queue_.size();
        // Blocks 1 and 2 sit in a whole-file buffer so the next-block path runs
        // without HTTP. Each holds one trade after the target.
        auto raw_block = [&](int64_t ts) {
            block.clear(); append(ts, pb::STREAM_TRADES, "later trade"); return block;
        };
        const std::string later = raw_block(70000), last = raw_block(120000);
        engine.full_file_ = later + last;
        engine.have_full_file_ = true;
        engine.data_start_ = 0;
        engine.header_.mutable_blocks(1)->set_offset(0);
        engine.header_.mutable_blocks(1)->set_length(static_cast<int64_t>(later.size()));
        engine.header_.mutable_blocks(2)->set_offset(static_cast<int64_t>(later.size()));
        engine.header_.mutable_blocks(2)->set_length(static_cast<int64_t>(last.size()));
        engine.maybe_fetch_next_block();
        check(engine.next_block_ == 2 && engine.frame_queue_.size() == first_block_frames + 1,
              "catch-up reads the next block while the current one drains");
        check(engine.older_block_frames_ == first_block_frames,
              "the draining block's frames are counted as older");
        engine.maybe_fetch_next_block();
        check(engine.next_block_ == 2, "catch-up never reads a second block ahead of delivery");
        int trades=0;
        for (const auto& frame : engine.frame_queue_) {
            if (frame.ts > engine.market_now_ms()) break;
            if (frame.stream == pb::STREAM_ORDERBOOK) {
                pb::BookUpdate update; update.ParseFromString(frame.payload);
                books.apply_book_update_from_pb(pair, update);
            } else { ++trades; check(frame.ts == (trades == 1 ? 3000 : 60000), "both historical and target trade timestamps remain original"); }
        }
        std::vector<RealtimeDepthHistory::SamplePtr> samples;
        check(books.copy_realtime_since(pair, 0, samples), "seed plus intervening deltas preserves strict RT continuity");
        books.swap_buffers();
        const auto* book=books.get_orderbook(pair);
        check(book->last_update_id == 104 && book->bids.begin()->first == 99,
              "target book includes pre-target removals and excludes future deltas");
        check(samples.back()->timestamp_ms == 60000 && trades == 2, "seek restores historical trades through the inclusive target");
        engine.wall_base_ms_ -= 10000;
        check(engine.is_seeking() && engine.playback_time_ms() == 60000,
              "display clock stays at target throughout seek reconstruction");
        engine.control_pause(); engine.wall_base_ms_ -= 10000;
        check(engine.market_now_ms() == 60000, "pause freezes target while reconstruction is pending");
        delta.set_previous_update_id(105); delta.set_first_update_id(106);
        books.apply_book_update_from_pb(pair, delta);
        check(!books.copy_realtime_since(pair, 0, samples), "real depth gap still invalidates reconstructed book");
        // History asked as of a replay clock stops there. Seed candles are
        // whole periods: the period the clock is inside is rebuilt from the
        // finished minutes before it and the batch says where it stops.
        const int64_t B = 1795861200000;  // a five-minute boundary
        auto add = [](pb::Candles& to, int64_t ts, int64_t tf, double open, double high,
                      double low, double close, double volume) {
            auto* c = to.add_values();
            c->set_timestamp_ms(ts); c->set_timeframe(tf); c->set_open(open); c->set_high(high);
            c->set_low(low); c->set_close(close); c->set_volume(volume); c->set_vbuy(volume);
            c->set_tbuy(1); c->set_final(true);
        };
        pb::Candles minutes;
        add(minutes, B - 60000, 60, 9, 9, 9, 9, 1);
        add(minutes, B,         60, 10, 12, 9, 11, 5);
        add(minutes, B + 60000, 60, 11, 13, 10, 12, 7);
        add(minutes, B + 120000, 60, 12, 30, 12, 20, 9);  // the minute the clock is inside
        auto five = [&] {
            pb::Candles out;
            add(out, B - 300000, 300, 8, 9, 8, 9, 40);
            add(out, B, 300, 10, 30, 9, 25, 99);  // the whole period, its later high included
            return out;
        };
        pb::Candles out = five();
        PackReplayEngine::end_at_clock(&minutes, 60000, 300, B + 150000, out);
        const auto& part = out.values(1);
        check(out.values_size() == 2 && part.timestamp_ms() == B && part.timeframe() == 300 &&
              part.open() == 10 && part.high() == 13 && part.low() == 9 && part.close() == 12 &&
              part.volume() == 12 && part.tbuy() == 2 && !part.final(),
              "the clock's period holds only the minutes finished before it");
        check(part.as_of_ms() == B + 120000 && out.values(0).as_of_ms() == 0,
              "the batch says where it stops: the start of the clock's minute");
        out = five();
        PackReplayEngine::end_at_clock(&minutes, 60000, 300, B + 20000, out);
        check(out.values_size() == 1 && out.values(0).timestamp_ms() == B - 300000 &&
              out.values(0).high() == 9 && out.values(0).as_of_ms() == B,
              "a period with no finished minute is left out, and the batch stops at its start");
        out = five();
        PackReplayEngine::end_at_clock(&minutes, 60000, 300, B + 300000, out);
        check(out.values_size() == 2 && out.values(1).high() == 30 && out.values(1).as_of_ms() == B + 300000,
              "a clock on the period's end keeps the finished period");
        pb::Candles late_seed;
        add(late_seed, B + 60000, 60, 11, 13, 10, 12, 7);
        out = five();
        PackReplayEngine::end_at_clock(&late_seed, 60000, 300, B + 150000, out);
        check(out.values(1).high() == 30 && out.values(1).as_of_ms() == 0,
              "a seed that starts after the period leaves the batch unmarked");
        out = five();
        PackReplayEngine::end_at_clock(nullptr, 60000, 300, B + 150000, out);
        check(out.values(1).as_of_ms() == 0, "a pack without the finer seed leaves the batch unmarked");
        pb::Candles seconds, fifteen;
        add(seconds, B, 1, 10, 10, 10, 10, 1);
        add(seconds, B + 3000, 1, 10, 11, 10, 11, 2);
        add(seconds, B + 9000, 1, 11, 40, 11, 40, 3);  // after the clock
        add(fifteen, B, 15, 10, 40, 10, 40, 6);
        PackReplayEngine::end_at_clock(&seconds, 1000, 15, B + 7500, fifteen);
        check(fifteen.values(0).high() == 11 && fifteen.values(0).volume() == 3 &&
              fifteen.values(0).as_of_ms() == B + 7000,
              "below a minute the period is rebuilt from finished seconds");
        std::printf("pack seek regression: %d failures\n", failures);
        return failures;
    }
};
int main() { return PackReplayEngineTest::run() ? 1 : 0; }
