// One websocket feed (exchange x symbol): connect, subscribe, record, verify, and reconnect.
//
// The session supervises itself. Any failure (network error, venue error, sequence gap,
// checksum mismatch, idle timeout, or an exception escaping Beast) ends the current connection
// and schedules a reconnect with exponential backoff and jitter. Nothing in one feed can stop
// the process or another feed.
#pragma once

#include "tv/book/sequence.hpp"
#include "tv/core/event.hpp"
#include "tv/recorder/book_tracker.hpp"
#include "tv/recorder/feed.hpp"
#include "tv/recorder/metrics.hpp"
#include "tv/recorder/storage_service.hpp"
#include "tv/recorder/venue.hpp"

#include <boost/asio/awaitable.hpp>
#include <boost/asio/ssl/context.hpp>

#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace tv {

enum class EndReason : std::uint8_t {
  kNetwork,     // connect, TLS, handshake, read or write failure, idle timeout
  kResync,      // gap, checksum mismatch or unparseable frame: rebuild from a fresh snapshot
  kVenueError,  // the venue rejected us
  kStopped,     // shutdown
};

std::string_view to_string(EndReason r) noexcept;

// Per-connection state machine for incoming frames, independent of the network so it can be
// tested directly.
class FrameHandler {
 public:
  FrameHandler(const FeedConfig& feed, const VenueSpec& spec, StorageService* storage,
               FeedId feed_id, FeedMetrics metrics);

  // Handle one text frame. Returns a reason when the connection must end. Messages to send
  // (Kraken's deferred book subscription) are appended to `outbox`.
  std::optional<EndReason> on_frame(std::string_view frame, std::int64_t recv_ts_ns,
                                    std::deque<std::string>& outbox);

  // True once a snapshot has been applied on this connection.
  [[nodiscard]] bool live() const noexcept { return live_; }
  [[nodiscard]] const BookTracker& tracker() const noexcept { return tracker_; }
  [[nodiscard]] const std::string& last_error() const noexcept { return last_error_; }

 private:
  std::optional<EndReason> fail(EndReason reason, std::string detail);

  FeedConfig feed_;
  VenueSpec spec_;
  StorageService* storage_;
  FeedId feed_id_;
  FeedMetrics m_;
  std::unique_ptr<FeedParser> parser_;
  BookTracker tracker_;
  CounterSeq conn_seq_;
  bool book_subscribed_ = false;
  bool live_ = false;
  std::string last_error_;
  std::vector<BookEvent> events_;
};

struct SessionOptions {
  std::chrono::milliseconds backoff_base{500};
  std::chrono::milliseconds backoff_cap{30'000};
  // A connection that stayed live this long resets the backoff.
  std::chrono::seconds healthy_after{60};
  std::chrono::seconds connect_timeout{15};
  // No frame (data, pong or heartbeat) for this long ends the connection.
  std::chrono::seconds idle_timeout{45};
  std::size_t max_message_bytes = std::size_t{64} * 1024 * 1024;
};

class FeedSession {
 public:
  FeedSession(FeedConfig feed, boost::asio::ssl::context& tls, StorageService* storage,
              FeedId feed_id, FeedMetrics metrics, SessionOptions options = {});

  // Run until the executor stops or the coroutine is cancelled.
  boost::asio::awaitable<void> run();

 private:
  // Run one connection. `error` describes why it ended; `was_live` reports whether a snapshot
  // was applied before it did.
  boost::asio::awaitable<EndReason> connect_and_stream(std::string& error, bool& was_live);

  FeedConfig feed_;
  VenueSpec spec_;
  boost::asio::ssl::context& tls_;
  StorageService* storage_;
  FeedId feed_id_;
  FeedMetrics m_;
  SessionOptions opt_;
  std::mt19937_64 rng_;
  std::string name_;
};

}  // namespace tv
