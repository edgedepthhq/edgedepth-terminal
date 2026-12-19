"""Reproduce trade-message counts for the four public recordings. Run from repository root
with Python 3.11+, protobuf, requests, protoc and the zstd CLI. Downloads stay in memory."""
import csv, datetime, hashlib, json, struct, subprocess, sys
import requests
from pathlib import Path
from google.protobuf import descriptor_pb2, message_factory

def load_types():
    command = ['protoc', '-I', 'protos', '--descriptor_set_out=/dev/stdout', 'messages.proto']
    descriptor = descriptor_pb2.FileDescriptorSet.FromString(subprocess.check_output(command))
    return message_factory.GetMessages(descriptor.file)

def utc(ms):
    return datetime.datetime.fromtimestamp(ms / 1000, datetime.timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ')

def minutes(pack, messages):
    url = pack['pack_url']
    if not url.startswith('https://replays.edgedepth.com/replays/'):
        raise ValueError('Unexpected host')
    with requests.get(url, stream=True, timeout=50) as r:
        r.raise_for_status()
        data = r.raw.read(pack['size_bytes'] + 1, decode_content=True)
    if len(data) != pack['size_bytes'] or hashlib.sha256(data).hexdigest() != pack['sha256']:
        raise ValueError('File does not match the published catalogue')
    magic, version, size = struct.unpack_from('<4sBI', data)
    if magic != b'EDPK' or version != 2:
        raise ValueError('Expected a version 2 recording')
    start = 9 + size
    header = messages['pb.PackHeader'].FromString(data[9:start])
    assert header.symbol == pack['symbol'] and header.exchange == pack['exchange_id']
    assert utc(header.start_ts_ms) == pack['window_start'] and utc(header.end_ts_ms) == pack['window_end']
    counts = {t: 0 for t in range(((header.start_ts_ms + 59999) // 60000) * 60000,
                                  header.end_ts_ms - 59999, 60000)}
    frame = messages['pb.PackFrame']()
    total = 0
    for block in header.blocks:
        pos = start + block.offset
        raw = subprocess.run(['zstd', '-dq', '-c'], input=data[pos:pos + block.length],
                             stdout=subprocess.PIPE, check=True).stdout
        offset = 0
        for _ in range(block.frame_count):
            n, = struct.unpack_from('<I', raw, offset)
            offset += 4
            frame.ParseFromString(raw[offset:offset + n])
            offset += n
            if frame.stream == 1:  # STREAM_TRADES, one frame per recorded message
                minute = (frame.ts_ms // 60000) * 60000
                if minute in counts:
                    counts[minute] += 1
            total += 1
        assert offset == len(raw)
    assert total == header.total_frames
    peak = max(counts, key=counts.get)
    for minute, count in counts.items():
        yield [pack['display_symbol'], utc(minute), count, int(minute == peak)]

if __name__ == '__main__':
    types = load_types()
    catalog = json.loads(Path('replay-library/manifest.json').read_text())
    writer = csv.writer(sys.stdout, lineterminator='\n')
    writer.writerow(['market', 'minute_start_utc', 'recorded_trade_messages', 'first_peak_in_recording'])
    for item in catalog['packs']:
        writer.writerows(minutes(item, types))
        sys.stdout.flush()
