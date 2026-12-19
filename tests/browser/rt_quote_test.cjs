// Actual WASM regression; a synthetic market and a local WebSocket only.
// Set CHROME_BIN for a system browser, or use Playwright Chromium.
// NODE_PATH=<Playwright modules> node tests/browser/rt_quote_test.cjs <build dir> <evidence dir>
//
// The real-time chart draws its top of book (the quote lines, the ladder's quote marks) from the native quote
// stream while that quote is the later word, and from the sampled book once the book has overtaken it
// (core/realtime_quotes.h, realtime_quote_stands). The quote stream can lose or delay an update where depth
// cannot; until 2026-11-30 a stalled quote stayed on screen for up to 15 s, ticks away from the book beside it.
//   A  quotes and book move together: the native quote is drawn.
//   B  the quotes stop while the book walks up 16 ticks: the book's own best bid and ask are drawn.
//   C  the quotes resume and jump 10 ticks 1.5 s before the book does: the quote leads and is drawn.
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const http = require("node:http");
const { chromium } = require("playwright");
const { wsServer } = require("playwright-core/lib/utilsBundle");
const [root, evidence] = process.argv.slice(2);
if (!root || !evidence) throw new Error("Usage: node rt_quote_test.cjs <WASM build dir> <evidence dir>");
fs.mkdirSync(evidence, { recursive: true });

const cat = (...b) => Buffer.concat(b);
const v = (n) => {
  n = BigInt(n);
  const a = [];
  do {
    a.push(Number(n & 127n) | (n > 127n ? 128 : 0));
    n >>= 7n;
  } while (n);
  return Buffer.from(a);
};
const num = (i, n) => cat(v(i * 8), v(n));
const bytes = (i, b) => {
  b = Buffer.from(b);
  return cat(v(i * 8 + 2), v(b.length), b);
};
const dbl = (i, n) => {
  const b = Buffer.alloc(8);
  b.writeDoubleLE(n);
  return cat(v(i * 8 + 1), b);
};
const envelope = (pair, stream, tf, b, t) =>
  cat(bytes(1, cat(bytes(1, pair.exchange), bytes(2, pair.symbol))), num(2, stream), num(3, tf), bytes(4, b), num(5, t));
const level = (p, q) => cat(dbl(1, p), dbl(2, q));

const pair = { exchange: "binancef", symbol: "btcusdt" };
const TICK = 0.1, BASE = 829550; // best bid in ticks before the script moves it
const price = (ticks) => +(ticks * TICK).toFixed(1);
const LEVELS = 30;

// The script, in ms since the page's real-time view was up. bookAt: the book's best bid in ticks;
// quoteAt: the quote stream's best bid in ticks, or null while it is silent.
let scriptStart = 0;
const WALK_FROM = 8000, WALK_TO = 16000, QUOTE_JUMP = 18000, BOOK_JUMP = 19500;
const bookAt = (ms) =>
  ms < WALK_FROM ? BASE + (Math.floor(ms / 1000) % 2)
  : ms < WALK_TO ? BASE + 1 + Math.floor((ms - WALK_FROM) / 500)
  : BASE + 17 + (ms >= BOOK_JUMP ? 10 : 0);
const quoteAt = (ms) =>
  ms < WALK_FROM ? bookAt(ms) : ms < WALK_TO ? null : BASE + 17 + (ms >= QUOTE_JUMP ? 10 : 0);
const elapsed = (t) => (scriptStart ? t - scriptStart : 0);

const server = http.createServer((req, res) => {
  res.setHeader("Cross-Origin-Opener-Policy", "same-origin");
  res.setHeader("Cross-Origin-Embedder-Policy", "require-corp");
  res.setHeader("Cache-Control", "no-store");
  const pathname = new URL(req.url, "http://localhost").pathname;
  const file = path.join(root,
    pathname === "/" || (pathname.startsWith("/terminal/") && !path.extname(pathname)) ? "index.html" : path.basename(pathname));
  if (!fs.existsSync(file) || fs.statSync(file).isDirectory()) {
    res.setHeader("Content-Type", "application/json");
    return res.end("{}");
  }
  res.setHeader("Content-Type", file.endsWith(".html") ? "text/html" : file.endsWith(".js") ? "text/javascript"
    : file.endsWith(".wasm") ? "application/wasm" : "application/octet-stream");
  fs.createReadStream(file).pipe(res);
});

const sockets = new wsServer({ server });
sockets.on("connection", (ws) => {
  const subs = new Map();
  let prev = { bid: new Map(), ask: new Map() }, u = 500, seeded = false, tradeId = 1, step = 0;
  const book = (bid) => {
    const next = { bid: new Map(), ask: new Map() };
    for (let k = 0; k < LEVELS; k++) {
      next.bid.set(bid - k, 1 + (k % 5));
      next.ask.set(bid + 1 + k, 1 + ((k + 2) % 5));
    }
    return next;
  };
  const sendBook = (t, bid) => {
    const next = book(bid);
    let b = cat(num(1, t), num(4, seeded ? 0 : 1), dbl(5, price(bid)), num(6, u + 1), num(7, u + 1), num(8, u));
    u++;
    for (const side of ["bid", "ask"]) {
      const now = next[side], was = seeded ? prev[side] : new Map(), field = side === "bid" ? 3 : 2;
      for (const [k, q] of now) if (was.get(k) !== q) b = cat(b, bytes(field, level(price(k), q)));
      for (const k of was.keys()) if (!now.has(k)) b = cat(b, bytes(field, level(price(k), 0)));
    }
    seeded = true;
    prev = next;
    ws.send(envelope(pair, 3, 0, b, t));
  };
  ws.on("message", (raw) => {
    const q = JSON.parse(raw);
    if (q.method === "subscribe") {
      subs.set(JSON.stringify(q.data), q.data);
      if (q.data.stream === 3) seeded = false;
    }
    if (q.method === "unsubscribe") subs.delete(JSON.stringify(q.data));
  });
  const timer = setInterval(() => {
    if (ws.readyState !== 1) return;
    const t = Date.now(), ms = elapsed(t), bid = bookAt(ms), quote = quoteAt(ms);
    const want = (stream) => [...subs.values()].some((d) => d.stream === stream);
    if (want(3)) {
      sendBook(t, bid);
      // The hub sends the quote stream with the order book subscription.
      if (quote !== null)
        ws.send(envelope(pair, 7, 0,
          cat(num(1, t), dbl(2, price(quote)), dbl(3, 1), dbl(4, price(quote + 1)), dbl(5, 3), num(6, u), num(7, t)), t));
    }
    if (want(1) && step++ % 3 === 0) {
      const buy = step % 2 === 0;
      ws.send(envelope(pair, 1, 0,
        cat(dbl(1, price(buy ? bid + 1 : bid)), dbl(2, 0.05), num(3, buy ? 1 : 0), num(4, t), num(5, tradeId++)), t));
    }
    for (const d of subs.values())
      if (d.stream === 2) {
        const p = price(bid);
        ws.send(envelope(pair, 2, d.timeframe || 0,
          cat(dbl(1, p), dbl(2, p), dbl(3, p), dbl(4, p), dbl(5, 20), num(10, Math.floor(t / 60000) * 60000), num(11, 60)), t));
      }
  }, 100);
  ws.on("close", () => clearInterval(timer));
});

(async () => {
  await new Promise((r) => server.listen(0, "127.0.0.1", r));
  const base = `http://127.0.0.1:${server.address().port}`;
  const browser = await chromium.launch({
    headless: true, executablePath: process.env.CHROME_BIN, args: ["--enable-unsafe-swiftshader"],
  });
  try {
    const page = await browser.newPage({ viewport: { width: 1600, height: 900 } });
    const errors = [];
    page.on("pageerror", (e) => errors.push(e.message));
    page.on("console", (m) => { if (/IM_ASSERT|Assertion failed|User Error/.test(m.text())) errors.push(m.text()); });
    await page.addInitScript(() => {
      window.__EDGEDEPTH_TEST_UI__ = true;
      sessionStorage.setItem("edgedepth.workspace.tab.v1", JSON.stringify({ version: 1, layout: "",
        widgets: [{ type: "chart", title: "", settings: { timeframe: 60, chart_type: 0, rt_mode: true, rt_span_ms: 30000, rt_dom: true } }] }));
    });
    await page.route("**/*", (r) => new URL(r.request().url()).origin === base ? r.continue() : r.fulfill({
      contentType: "application/json",
      body: JSON.stringify(new URL(r.request().url()).pathname.includes("symbols/metadata")
        ? { symbols: [{ exchange: "binancef", symbol: "btcusdt", tick_size: TICK, step_size: 0.001, base_asset: "BTC", quote_asset: "USDT" }] }
        : {}),
    }));
    await page.goto(`${base}/terminal/binancef/btcusdt?ws=${encodeURIComponent(base.replace("http:", "ws:") + "/ws")}&realtime=1`);
    await page.waitForFunction(() => window.Module?.edRtQuote?.native === true, null, { timeout: 90000 });
    await page.waitForTimeout(1500);
    scriptStart = Date.now();

    const samples = [];
    while (Date.now() - scriptStart < 23000) {
      const drawn = await page.evaluate(() => window.Module.edRtQuote);
      samples.push({ ms: Date.now() - scriptStart, ...drawn });
      if (samples.length === 1 || [9000, 14000, 18700].some((at) => samples.at(-1).ms >= at && samples.at(-2).ms < at))
        await page.screenshot({ path: path.join(evidence, `rt-quote-${Math.round(samples.at(-1).ms / 1000)}s.png`) });
      await page.waitForTimeout(80);
    }
    fs.writeFileSync(path.join(evidence, "rt-quote-samples.json"), JSON.stringify(samples));
    const within = (from, to) => samples.filter((s) => s.ms >= from && s.ms <= to);
    const near = (a, b) => Math.abs(a - b) < TICK * 0.5;

    // A: together.
    const together = within(2500, 7500);
    assert.ok(together.length >= 10, `A: sampled (${together.length})`);
    assert.ok(together.filter((s) => s.native && Math.abs(s.bid - s.bookBid) <= TICK * 1.5).length >= together.length * 0.8,
      "A: while quotes and book move together the native quote is drawn");

    // B: the quote stream is silent and the book has walked at least 6 ticks past it.
    const stalled = price(bookAt(WALK_FROM - 1));
    const walked = within(11500, 15500);
    assert.ok(walked.length >= 10, `B: sampled (${walked.length})`);
    for (const s of walked) {
      assert.ok(s.bookBid >= stalled + 5 * TICK, `B: the book has moved on (${s.bookBid} from ${stalled}) at ${s.ms} ms`);
      assert.ok(!s.native && near(s.bid, s.bookBid) && near(s.ask, s.bookAsk),
        `B: a quote the book overtook is not drawn: drew ${s.bid} / ${s.ask} with the book at ${s.bookBid} / ${s.bookAsk} at ${s.ms} ms`);
    }

    // C: the quote jumps first and leads; then the book arrives.
    const lead = within(QUOTE_JUMP + 300, BOOK_JUMP - 300);
    assert.ok(lead.length >= 3, `C: sampled (${lead.length})`);
    assert.ok(lead.some((s) => s.native && near(s.bid, price(BASE + 27)) && near(s.bookBid, price(BASE + 17))),
      "C: a quote newer than the book leads it");
    const settled = within(BOOK_JUMP + 1500, 23000);
    assert.ok(settled.length >= 3 && settled.every((s) => near(s.bid, price(BASE + 27)) && near(s.bookBid, price(BASE + 27))),
      "C: the book arrives where the quote already was");
    assert.deepEqual(errors, []);
    console.log(`PASS: native quote drawn together (${together.length} samples), book's own while the quote was stalled (${walked.length}), quote leading (${lead.length})`);
  } finally {
    await browser.close();
    server.close();
    for (const ws of sockets.clients) ws.terminate();
  }
})().catch((e) => { console.error(e); process.exit(1); });
