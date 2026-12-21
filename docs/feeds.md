# Feed reference (verified against official docs, 2026-12-20)

## Kraken (Spot WebSocket v2, `book`)
Sources: https://docs.kraken.com/api/docs/websocket-v2/book, https://docs.kraken.com/api/docs/guides/spot-ws-book-v2
- Endpoint: wss://ws.kraken.com/v2, no auth.
- Subscribe: `{"method":"subscribe","params":{"channel":"book","symbol":["BTC/USD","ETH/USD"],"depth":10,"snapshot":true},"req_id":1}`
- depth: 10, 25, 100, 500, 1000 (default 10).
- Message: `{"channel":"book","type":"snapshot"|"update","data":[{"symbol","bids":[{"price","qty"}],"asks":[...],"checksum":u32,"timestamp":"RFC3339 us"}]}`
- price/qty are JSON numbers. Parse them as exact decimals that keep trailing zeros. Never use f64, or the checksum breaks.
- There's no sequence number. The checksum is the only integrity check.
- The server also sends `{"channel":"heartbeat"}` frames and a `status` frame on connect.
- Live instrument values (2026-12-21): BTC/USD price 1 / qty 8 decimals, ETH/USD price 2 / qty 8 decimals.
- qty 0 deletes the level. After each message, truncate both sides to the subscribed depth (dropped levels are not sent).
- Checksum: always over the top 10 levels per side.
  - Asks go first, price ascending; then bids, price descending.
  - For each level, append price digits then qty digits. Digits are the number as sent, with the "." removed and leading zeros stripped.
  - Take CRC32 (IEEE) of the concatenated string as a u32.
  - Test vector: the guide's BTC/USD book should give 3310070434 (fixture in tv-book tests).
- Decimal places come from the `instrument` channel: `ws_display_price_precision` (price) and `qty_precision` (qty). Do not use price_precision.

## OKX (API v5, `books`)
Source: https://www.okx.com/docs-v5/en/#order-book-trading-market-data-ws-order-book-channel
- Endpoint: wss://ws.okx.com:8443/ws/v5/public. Docs say port 8443 is being retired, so use wss://ws.okx.com/ws/v5/public on 443. No login needed for `books`.
- Subscribe: `{"id":"1","op":"subscribe","args":[{"channel":"books","instId":"BTC-USDT"}]}`
- `books`: a 400-level snapshot, then incremental updates every 100 ms.
- Level layout: `[price, size, "0" (deprecated), numOrders]`, all strings. A size of "0" deletes the level.
- Message: `{"arg":{...},"action":"snapshot"|"update","data":[{"asks","bids","ts":"ms","checksum":0,"prevSeqId","seqId"}]}`
- **CHECKSUM IS DEPRECATED.** The field is still present but fixed at 0. Docs: "must no longer be used for integrity verification. Please use seqId/prevSeqId".
- Sequencing rules:
  - Each message's prevSeqId must equal the previous message's seqId. A snapshot has prevSeqId = -1.
  - A keepalive message has empty asks/bids and seqId == prevSeqId (sent after about 60s with no changes).
  - After maintenance a reset can arrive with seqId < prevSeqId. Accept it if prevSeqId still matches.
- Verified live: the first update's prevSeqId equals the snapshot's seqId.
- Keepalive: send the text "ping" when idle (<30s) and expect "pong". The server drops the connection after 30s with no data.
- **No BTC-USD or ETH-USD spot on OKX global**: /api/v5/public/instruments returns 51001 for both. The options are BTC-USDT/ETH-USDT or -USDC.

## Coinbase Advanced Trade (`level2`)
Sources: https://docs.cdp.coinbase.com/coinbase-app/advanced-trade-apis/websocket/websocket-overview, .../websocket-channels, https://docs.cdp.coinbase.com/api-reference/advanced-trade-api/websocket/level2
- Endpoint: wss://advanced-trade-ws.coinbase.com.
- Auth: the channels page says "A JWT is not required" for level2. The AsyncAPI spec calls it optional but "recommended for connection reliability".
- Subscribe within 5s of connecting, or the server disconnects. Only one channel per subscribe message.
  - `{"type":"subscribe","channel":"level2","product_ids":["BTC-USD","ETH-USD"]}`
  - Also subscribe to `heartbeats`, because idle channels close after 60-90s.
- Message: `{"channel":"l2_data","timestamp":RFC3339,"sequence_num":int,"events":[{"type":"snapshot"|"update","product_id","updates":[{"side":"bid"|"offer","event_time","price_level","new_quantity"}]}]}`
- new_quantity is an absolute size, and "0" removes the level.
- There's no checksum. sequence_num is the only integrity check. The docs conflict on whether it counts per connection or per product.
  **Verified live (2026-12-21):** it is one counter per connection, across all channels and products. subscriptions, heartbeats and l2_data frames for BTC-USD and ETH-USD all share 0, 1, 2, ...
- Snapshots are deep (about 37k BTC-USD levels, a ~3.5 MB frame), so the websocket read limit must allow large messages.
- Rate limit: 8 connections/s and 8 unauthenticated messages/s per IP.
