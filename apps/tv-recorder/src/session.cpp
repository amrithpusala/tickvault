#include "tv/recorder/session.hpp"

#include "tv/recorder/time.hpp"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/host_name_verification.hpp>
#include <boost/asio/ssl/stream_base.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/core/stream_traits.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/http/field.hpp>
#include <boost/beast/ssl/ssl_stream.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/beast/websocket/stream.hpp>
#include <openssl/ssl.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdint>
#include <deque>
#include <exception>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace tv {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace websocket = beast::websocket;
using asio::ip::tcp;
using WsStream = websocket::stream<beast::ssl_stream<beast::tcp_stream>>;

constexpr auto kTok = asio::as_tuple(asio::use_awaitable);

// Outgoing messages, drained by write_loop. One websocket write may be in flight at a time.
struct Outbox {
  explicit Outbox(const asio::any_io_executor& ex)
      : wake(ex, asio::steady_timer::time_point::max()) {}

  void notify() {
    kicked = true;
    wake.cancel();
  }

  std::deque<std::string> queue;
  asio::steady_timer wake;
  bool kicked = false;
};

asio::awaitable<EndReason> read_loop(WsStream& ws, FrameHandler& handler, Outbox& out,
                                     std::string& error) {
  beast::flat_buffer buf;
  for (;;) {
    buf.clear();
    const auto [ec, n] = co_await ws.async_read(buf, kTok);
    if (ec) {
      error = "read: " + ec.message();
      co_return ec == asio::error::operation_aborted ? EndReason::kStopped : EndReason::kNetwork;
    }
    const std::int64_t recv = wall_clock_ns();
    const auto data = buf.cdata();
    const std::string_view frame(static_cast<const char*>(data.data()), data.size());
    const std::size_t queued = out.queue.size();
    if (auto end = handler.on_frame(frame, recv, out.queue)) {
      error = handler.last_error();
      co_return *end;
    }
    if (out.queue.size() != queued) {
      out.notify();
    }
  }
}

asio::awaitable<EndReason> write_loop(WsStream& ws, Outbox& out, std::string& error) {
  for (;;) {
    while (!out.queue.empty()) {
      ws.text(true);
      const auto [ec, n] = co_await ws.async_write(asio::buffer(out.queue.front()), kTok);
      if (ec) {
        error = "write: " + ec.message();
        co_return EndReason::kNetwork;
      }
      out.queue.pop_front();
    }
    out.kicked = false;
    out.wake.expires_at(asio::steady_timer::time_point::max());
    const auto [ec] = co_await out.wake.async_wait(kTok);
    if (ec == asio::error::operation_aborted && !out.kicked) {
      co_return EndReason::kStopped;  // cancelled because another loop finished
    }
  }
}

asio::awaitable<EndReason> ping_loop(const VenueSpec& spec, Outbox& out) {
  asio::steady_timer timer(co_await asio::this_coro::executor);
  if (!spec.ping_text) {
    // Nothing to send: park until the connection ends.
    timer.expires_at(asio::steady_timer::time_point::max());
    co_await timer.async_wait(kTok);
    co_return EndReason::kStopped;
  }
  const std::string ping = *spec.ping_text;
  for (;;) {
    timer.expires_after(spec.ping_interval);
    const auto [ec] = co_await timer.async_wait(kTok);
    if (ec) {
      co_return EndReason::kStopped;
    }
    out.queue.push_back(ping);
    out.notify();
  }
}

std::string feed_name(const FeedConfig& f) {
  return std::string(to_string(f.exchange)) + " " + std::string(f.symbol.view());
}

}  // namespace

std::string_view to_string(EndReason r) noexcept {
  switch (r) {
    case EndReason::kNetwork:
      return "network";
    case EndReason::kResync:
      return "resync";
    case EndReason::kVenueError:
      return "venue error";
    case EndReason::kStopped:
      return "stopped";
  }
  return "unknown";
}

// ---------------------------------------------------------------------------------------------
// FrameHandler
// ---------------------------------------------------------------------------------------------

FrameHandler::FrameHandler(const FeedConfig& feed, const VenueSpec& spec, StorageService* storage,
                           FeedId feed_id, FeedMetrics metrics)
    : feed_(feed),
      spec_(spec),
      storage_(storage),
      feed_id_(feed_id),
      m_(metrics),
      parser_(make_parser(feed.exchange)),
      tracker_(TrackerConfig{
          .exchange = feed.exchange, .symbol = feed.symbol, .depth = spec.tracked_depth}) {}

std::optional<EndReason> FrameHandler::fail(EndReason reason, std::string detail) {
  last_error_ = std::move(detail);
  return reason;
}

std::optional<EndReason> FrameHandler::on_frame(std::string_view frame, std::int64_t recv_ts_ns,
                                                std::deque<std::string>& outbox) {
  inc(m_.frames);
  set(m_.last_frame_unix, static_cast<double>(recv_ts_ns) / 1e9);
  if (storage_ != nullptr && !storage_->submit_raw(feed_id_, recv_ts_ns, std::string(frame))) {
    inc(m_.storage_dropped);
  }

  auto parsed = parser_->parse(frame);
  if (!parsed) {
    inc(m_.parse_errors);
    return fail(EndReason::kResync, "parse: " + parsed.error().message);
  }
  if (parsed->conn_seq) {
    if (auto r = conn_seq_.check(*parsed->conn_seq); !r) {
      inc(m_.gaps);
      return fail(EndReason::kResync, "connection sequence gap: expected " +
                                          std::to_string(r.error().expected) + ", got " +
                                          std::to_string(r.error().got));
    }
  }

  events_.clear();
  std::optional<EndReason> end;
  for (const FeedItem& item : parsed->items) {
    if (const auto* err = std::get_if<VenueError>(&item)) {
      inc(m_.venue_errors);
      end = fail(EndReason::kVenueError, "venue: " + err->message);
      break;
    }
    if (const auto* info = std::get_if<InstrumentInfo>(&item)) {
      if (info->symbol == feed_.symbol) {
        tracker_.set_precision(info->price_decimals, info->qty_decimals);
        if (spec_.deferred_subscribe && !book_subscribed_) {
          outbox.push_back(*spec_.deferred_subscribe);
          book_subscribed_ = true;
        }
      }
      continue;
    }
    const auto* msg = std::get_if<BookMessage>(&item);
    if (msg == nullptr || msg->symbol != feed_.symbol) {
      continue;
    }
    inc(m_.book_messages);
    const auto r = tracker_.apply(*msg, recv_ts_ns, events_);
    if (!r) {
      switch (r.error().kind) {
        case IntegrityError::Kind::kChecksumMismatch:
          inc(m_.checksum_checks);
          inc(m_.checksum_failures);
          break;
        case IntegrityError::Kind::kSequenceGap:
        case IntegrityError::Kind::kNoSnapshot:
          inc(m_.gaps);
          break;
        default:
          break;
      }
      end = fail(EndReason::kResync, to_string(r.error()));
      break;
    }
    if (r->checksum_verified) {
      inc(m_.checksum_checks);
    }
    if (msg->snapshot && !live_) {
      live_ = true;
      set(m_.connected, 1);
    }
  }

  if (!events_.empty()) {
    inc(m_.events, static_cast<double>(events_.size()));
    if (storage_ != nullptr && !storage_->submit_events(feed_id_, std::move(events_))) {
      inc(m_.storage_dropped);
    }
    events_ = {};
  }
  return end;
}

// ---------------------------------------------------------------------------------------------
// FeedSession
// ---------------------------------------------------------------------------------------------

FeedSession::FeedSession(FeedConfig feed, asio::ssl::context& tls, StorageService* storage,
                         FeedId feed_id, FeedMetrics metrics, SessionOptions options)
    : feed_(feed),
      spec_(venue_spec(feed)),
      tls_(tls),
      storage_(storage),
      feed_id_(feed_id),
      m_(metrics),
      opt_(options),
      rng_(std::random_device{}()),
      name_(feed_name(feed)) {}

asio::awaitable<EndReason> FeedSession::connect_and_stream(std::string& error, bool& was_live) {
  const auto ex = co_await asio::this_coro::executor;

  tcp::resolver resolver(ex);
  const auto [rec, endpoints] = co_await resolver.async_resolve(spec_.host, spec_.port, kTok);
  if (rec) {
    error = "resolve " + spec_.host + ": " + rec.message();
    co_return EndReason::kNetwork;
  }

  WsStream ws(ex, tls_);
  auto& tcp_layer = beast::get_lowest_layer(ws);
  tcp_layer.expires_after(opt_.connect_timeout);
  if (const auto [ec, ep] = co_await tcp_layer.async_connect(endpoints, kTok); ec) {
    error = "connect: " + ec.message();
    co_return EndReason::kNetwork;
  }

  // SNI and certificate hostname verification.
  if (SSL_set_tlsext_host_name(ws.next_layer().native_handle(), spec_.host.c_str()) != 1) {
    error = "TLS: cannot set SNI";
    co_return EndReason::kNetwork;
  }
  ws.next_layer().set_verify_mode(asio::ssl::verify_peer);
  ws.next_layer().set_verify_callback(asio::ssl::host_name_verification(spec_.host));
  tcp_layer.expires_after(opt_.connect_timeout);
  if (const auto [ec] =
          co_await ws.next_layer().async_handshake(asio::ssl::stream_base::client, kTok);
      ec) {
    error = "TLS handshake: " + ec.message();
    co_return EndReason::kNetwork;
  }
  tcp_layer.expires_never();

  websocket::stream_base::timeout timeouts{};
  timeouts.handshake_timeout = opt_.connect_timeout;
  timeouts.idle_timeout = opt_.idle_timeout;
  timeouts.keep_alive_pings = true;  // websocket pings at half the idle timeout
  ws.set_option(timeouts);
  ws.set_option(websocket::stream_base::decorator([](websocket::request_type& req) {
    req.set(beast::http::field::user_agent, "tickvault-recorder/0.1");
  }));
  ws.read_message_max(opt_.max_message_bytes);
  if (const auto [ec] = co_await ws.async_handshake(spec_.host, spec_.target, kTok); ec) {
    error = "websocket handshake: " + ec.message();
    co_return EndReason::kNetwork;
  }
  spdlog::info("{}: connected to {}{}", name_, spec_.host, spec_.target);

  FrameHandler handler(feed_, spec_, storage_, feed_id_, m_);
  Outbox out(ex);
  for (const std::string& msg : spec_.subscribe) {
    out.queue.push_back(msg);
  }

  using namespace asio::experimental::awaitable_operators;
  const auto result = co_await (read_loop(ws, handler, out, error) || write_loop(ws, out, error) ||
                                ping_loop(spec_, out));
  was_live = handler.live();
  co_return std::visit([](EndReason r) { return r; }, result);
}

asio::awaitable<void> FeedSession::run() {
  asio::steady_timer timer(co_await asio::this_coro::executor);
  std::uint32_t attempt = 0;
  bool first = true;
  for (;;) {
    if (!first) {
      inc(m_.reconnects);
    }
    first = false;
    const auto started = std::chrono::steady_clock::now();
    std::string error;
    bool was_live = false;
    EndReason reason = EndReason::kNetwork;
    // Session boundary: an exception from Beast/Asio/OpenSSL ends this connection only.
    try {
      reason = co_await connect_and_stream(error, was_live);
    } catch (const std::exception& e) {
      error = std::string("exception: ") + e.what();
    }
    set(m_.connected, 0);
    if (reason == EndReason::kStopped) {
      co_return;
    }
    if (reason == EndReason::kResync) {
      inc(m_.resyncs);
    }
    if (was_live && std::chrono::steady_clock::now() - started >= opt_.healthy_after) {
      attempt = 0;
    }
    const auto delay = backoff_delay(attempt, opt_.backoff_base, opt_.backoff_cap, rng_);
    if (attempt < std::numeric_limits<std::uint32_t>::max()) {
      ++attempt;
    }
    spdlog::warn("{}: connection ended ({}): {}; reconnecting in {} ms", name_, to_string(reason),
                 error, delay.count());
    timer.expires_after(delay);
    if (const auto [ec] = co_await timer.async_wait(kTok); ec) {
      co_return;
    }
  }
}

}  // namespace tv
