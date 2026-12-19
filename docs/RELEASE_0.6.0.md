# EdgeDepth Terminal v0.6.0

## Replay candles follow the playhead

A five-minute candle should only show what has traded so far. The terminal now builds forming replay candles from the tape and can reconstruct the elapsed part of a candle from finer history. Seeking, reopening a chart or changing timeframes no longer needs to import the high and low of a completed period when that history is available.

Try the [four recording walkthrough](REPLAY_GUIDE.md) to compare a burst of trades with displayed order book depth.

## Returning to a live chart

- After a reconnect, a background pause with dropped updates or a switch back from replay, the terminal asks for candles covering the missed interval. Recovery depends on feed coverage and the chart preload limit.
- A newer valid depth sample replaces an older conflicting quote. A quote newer than the depth sample can still lead it.
- The crosshair stays aligned with the candle when the reported liquidations pane is open.

## Compatibility

Existing packs and feeds remain usable. Replay history requests can now include `as_of: true`. A compatible source can set `Candle.as_of_ms` (field 16) on the final row of a batch to mark the exclusive cutoff in milliseconds. The client skips trades already represented by that history. Without the marker, the existing fallback can show incomplete candles after a seek. No existing field or stream number changes.

Also included since v0.5.1 are the previously published theme presets, real-time depth defaults, refreshed Replay Library and reconnect improvements. The [setup guide](SETUP.md) covers Docker Compose, image pinning and source builds.
