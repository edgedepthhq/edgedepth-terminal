# Find the busiest minute in four crypto order flow replays

The TUT/USDT recording contains **235,217 trade messages in the minute starting at 07:10 UTC** on 9 August 2026. That is 7.8 times its median complete minute. Watch how the order book changes as the tape speeds up.

[Run the terminal](SETUP.md) and use **Open locally** to start ten seconds before a peak on localhost:8080. The market names download the original recordings. You can also choose Replay Library from the Replay menu and scrub to the listed time. Set the chart to UTC if it displays local time. Loading a later point can take a little while because playback rebuilds the book from the start.

| Recording | Date | Peak minute UTC | Messages | Median per minute | Local terminal |
|---|---|---:|---:|---:|---|
| [TUT/USDT](https://replays.edgedepth.com/replays/tutusdt-short-squeeze/v2.edpack) | 9 Aug 2026 | 07:10 | 235,217 | 29,975 | [Open locally](http://localhost:8080/?pack=https%3A%2F%2Freplays.edgedepth.com%2Freplays%2Ftutusdt-short-squeeze%2Fv2.edpack&packsym=tutusdt&packt=1786259390000) |
| [CYS/USDT](https://replays.edgedepth.com/replays/cysusdt-pump/v1.edpack) | 6 Aug 2026 | 22:06 | 2,102 | 313.5 | [Open locally](http://localhost:8080/?pack=https%3A%2F%2Freplays.edgedepth.com%2Freplays%2Fcysusdt-pump%2Fv1.edpack&packsym=cysusdt&packt=1786053950000) |
| [HFT/USDT](https://replays.edgedepth.com/replays/hftusdt-pump/v1.edpack) | 6 Aug 2026 | 16:38 | 10,906 | 2,104.0 | [Open locally](http://localhost:8080/?pack=https%3A%2F%2Freplays.edgedepth.com%2Freplays%2Fhftusdt-pump%2Fv1.edpack&packsym=hftusdt&packt=1786034270000) |
| [ZEC/USDT](https://replays.edgedepth.com/replays/zec_cascade_demo/v2.edpack) | 5 Jun 2026 | 07:12 | 73,880 | 16,102.5 | [Open locally](http://localhost:8080/?pack=https%3A%2F%2Freplays.edgedepth.com%2Freplays%2Fzec_cascade_demo%2Fv2.edpack&packsym=zecusdt&packt=1780643510000) |

## A one-minute exercise

1. Open TUT and pause just before 07:10 UTC. Pick one visible bid or ask near the current price. Write down its price and size.
2. Play through 07:11 UTC. Check the time and sales tape for prints at the selected price. Open a one-minute footprint and read the executed volume there for the completed minute.
3. Repeat with CYS at 22:06 UTC. Compare what happened to the displayed size and what traded. Missing footprint history should stay blank. A shrinking band by itself cannot distinguish cancellations from executions.

For ZEC, use the tape and footprints. Its pack has no separate historical heatmap seed.

## Reproduce the counts

[Download 117 complete minutes](../replay-library/trade-messages.csv) or run the [counter](../examples/count_replay_messages.py) from the repository root on Linux with Python 3.11 or later, protoc and zstd. In a virtual environment run the following commands.

```sh
python -m pip install protobuf==6.33.5 requests
python examples/count_replay_messages.py > counts.csv
diff -u replay-library/trade-messages.csv counts.csv
```

The counter checks sizes and SHA-256 against the [catalogue](../replay-library/manifest.json), decodes each [pack](EDPACK.md) and counts one message per STREAM_TRADES frame using the frame timestamp. Each UTC minute includes its start and excludes the next minute. Only full minutes inside the recording window qualify. The final 25 seconds of TUT are excluded. Ties go to the earliest minute. Median means the middle count, averaging the middle two for an even number of minutes.

Across the four Binance Futures clips the counter found 2,551,937 trade messages. A message may combine trades. Message counts do not measure traded volume or unique traders. These episodes were selected for unusual moves and cannot establish how often such moves happen.

Source · EdgeDepth [Replay Library](https://replays.edgedepth.com/library/v1/manifest.json). The [data terms](https://edgedepth.com/legal/data-license) cover the recordings. The terminal software has its own [licence](../LICENSE).
