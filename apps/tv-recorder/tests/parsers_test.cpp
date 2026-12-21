#include "tv/core/event.hpp"
#include "tv/recorder/feed.hpp"
#include "tv/testing/rapidcheck.hpp"

#include <gtest/gtest.h>

#include <string>
#include <variant>

namespace tv {
namespace {

ParsedFrame parse_ok(Exchange ex, const std::string& frame) {
  auto parser = make_parser(ex);
  auto r = parser->parse(frame);
  EXPECT_TRUE(r.has_value()) << (r ? "" : r.error().message);
  return r ? *r : ParsedFrame{};
}

const BookMessage& only_book(const ParsedFrame& f) {
  EXPECT_EQ(f.items.size(), 1U);
  return std::get<BookMessage>(f.items.at(0));
}

TEST(KrakenParser, BookUpdateKeepsExactDecimals) {
  const auto f = parse_ok(Exchange::kKraken,
                          R"({"channel":"book","type":"update","data":[{"symbol":"BTC/USD",)"
                          R"("bids":[{"price":45281.0,"qty":0.00100000}],"asks":[],)"
                          R"("checksum":3310070434,"timestamp":"2023-10-06T17:35:55.440295Z"}]})");
  const auto& m = only_book(f);
  EXPECT_FALSE(m.snapshot);
  EXPECT_EQ(m.symbol.view(), "BTC/USD");
  ASSERT_EQ(m.levels.size(), 1U);
  EXPECT_EQ(m.levels[0].side, Side::kBid);
  EXPECT_EQ(m.levels[0].price, Price::parse("45281").value());
  EXPECT_EQ(m.levels[0].size, Size::parse("0.001").value());
  EXPECT_EQ(m.seq, Seq{SeqChecksum{3'310'070'434U}});
  EXPECT_EQ(m.exchange_ts_ns, 1'696'613'755'440'295'000);
}

TEST(KrakenParser, ControlMessages) {
  EXPECT_TRUE(std::holds_alternative<Heartbeat>(
      parse_ok(Exchange::kKraken, R"({"channel":"heartbeat"})").items.at(0)));
  EXPECT_TRUE(std::holds_alternative<Heartbeat>(
      parse_ok(Exchange::kKraken, R"({"method":"pong","req_id":3})").items.at(0)));
  const auto ack = parse_ok(Exchange::kKraken,
                            R"({"method":"subscribe","result":{"channel":"book"},"success":true})");
  EXPECT_EQ(std::get<SubscribeAck>(ack.items.at(0)).channel, "book");
  const auto bad =
      parse_ok(Exchange::kKraken,
               R"({"method":"subscribe","success":false,"error":"Currency pair not supported"})");
  EXPECT_EQ(std::get<VenueError>(bad.items.at(0)).message, "Currency pair not supported");
  EXPECT_TRUE(parse_ok(Exchange::kKraken, R"({"channel":"status","type":"update","data":[]})")
                  .items.empty());
}

TEST(KrakenParser, Instrument) {
  const auto f = parse_ok(
      Exchange::kKraken,
      R"({"channel":"instrument","type":"snapshot","data":{"assets":[],"pairs":[)"
      R"({"symbol":"ETH/USD","qty_precision":8,"price_precision":2,"ws_display_price_precision":2},)"
      R"({"symbol":"XYZ/USD","qty_precision":8}]}})");
  ASSERT_EQ(f.items.size(), 1U);
  const auto& info = std::get<InstrumentInfo>(f.items[0]);
  EXPECT_EQ(info.symbol.view(), "ETH/USD");
  EXPECT_EQ(info.price_decimals, 2);
  EXPECT_EQ(info.qty_decimals, 8);
}

TEST(OkxParser, DocExampleSnapshot) {
  const auto f =
      parse_ok(Exchange::kOkx,
               R"({"arg":{"channel":"books","instId":"BTC-USDT"},"action":"snapshot","data":[{)"
               R"("asks":[["8476.98","415","0","13"],["8477","7","0","2"]],)"
               R"("bids":[["8476.97","256","0","12"]],)"
               R"("ts":"1597026383085","checksum":0,"prevSeqId":-1,"seqId":123456}]})");
  const auto& m = only_book(f);
  EXPECT_TRUE(m.snapshot);
  EXPECT_EQ(m.levels.size(), 3U);
  EXPECT_EQ(m.levels[0].side, Side::kAsk);
  EXPECT_EQ(m.levels[0].price, Price::parse("8476.98").value());
  EXPECT_EQ(m.levels[2].side, Side::kBid);
  EXPECT_EQ(m.exchange_ts_ns, 1'597'026'383'085'000'000);
  EXPECT_EQ(m.seq, (Seq{SeqLinked{.prev = -1, .cur = 123456}}));
}

TEST(OkxParser, ControlMessages) {
  EXPECT_TRUE(std::holds_alternative<Heartbeat>(parse_ok(Exchange::kOkx, "pong").items.at(0)));
  const auto err = parse_ok(
      Exchange::kOkx, R"({"event":"error","code":"60012","msg":"Invalid request","connId":"a"})");
  EXPECT_EQ(std::get<VenueError>(err.items.at(0)).message, "Invalid request");
  EXPECT_TRUE(std::holds_alternative<SubscribeAck>(
      parse_ok(
          Exchange::kOkx,
          R"({"id":"1","event":"subscribe","arg":{"channel":"books","instId":"BTC-USDT"},"connId":"x"})")
          .items.at(0)));
  EXPECT_TRUE(parse_ok(Exchange::kOkx, R"({"event":"notice","code":"64008","msg":"upgrade"})")
                  .items.empty());
}

TEST(CoinbaseParser, L2UpdateAndSequence) {
  const auto f = parse_ok(
      Exchange::kCoinbase,
      R"({"channel":"l2_data","timestamp":"2026-12-21T01:08:26.14610683Z","sequence_num":2,)"
      R"("events":[{"type":"update","product_id":"BTC-USD","updates":[)"
      R"({"side":"bid","event_time":"2026-12-21T01:08:26.085064Z","price_level":"45766.3","new_quantity":"0.07419629"},)"
      R"({"side":"offer","event_time":"2026-12-21T01:08:26.085064Z","price_level":"45844.55","new_quantity":"0"}]}]})");
  EXPECT_EQ(f.conn_seq, 2U);
  const auto& m = only_book(f);
  EXPECT_FALSE(m.snapshot);
  EXPECT_EQ(m.exchange_ts_ns, 1'797'815'306'085'064'000);
  ASSERT_EQ(m.levels.size(), 2U);
  EXPECT_EQ(m.levels[1].side, Side::kAsk);
  EXPECT_TRUE(m.levels[1].size.is_zero());
}

TEST(CoinbaseParser, ControlMessages) {
  const auto hb =
      parse_ok(Exchange::kCoinbase, R"({"channel":"heartbeats","sequence_num":9,"events":[]})");
  EXPECT_EQ(hb.conn_seq, 9U);
  EXPECT_TRUE(std::holds_alternative<Heartbeat>(hb.items.at(0)));
  const auto err = parse_ok(Exchange::kCoinbase, R"({"type":"error","message":"rate limited"})");
  EXPECT_EQ(std::get<VenueError>(err.items.at(0)).message, "rate limited");
}

TEST(Parsers, RejectMalformedFrames) {
  for (const Exchange ex : kAllExchanges) {
    auto p = make_parser(ex);
    EXPECT_FALSE(p->parse("{not json").has_value());
    EXPECT_FALSE(p->parse("[1,2,3]").has_value());
  }
  auto kraken = make_parser(Exchange::kKraken);
  EXPECT_FALSE(
      kraken
          ->parse(
              R"({"channel":"book","type":"update","data":[{"symbol":"BTC/USD",)"
              R"("bids":[{"price":-1,"qty":1}],"asks":[],"checksum":1,"timestamp":"2023-10-06T17:35:55Z"}]})")
          .has_value());
  auto okx = make_parser(Exchange::kOkx);
  EXPECT_FALSE(
      okx->parse(
             R"({"arg":{"channel":"books","instId":"BTC-USDT"},"action":"update",)"
             R"("data":[{"asks":[["1.000000001","1","0","1"]],"bids":[],"ts":"1","seqId":2,"prevSeqId":1}]})")
          .has_value());
}

RC_GTEST_PROP(ParsersProp, ArbitraryInputNeverCrashes, (const std::string& frame)) {
  for (const Exchange ex : kAllExchanges) {
    (void)make_parser(ex)->parse(frame);
  }
}

}  // namespace
}  // namespace tv
