// Prometheus metrics. Exposed on :9100 by main(); rate(tv_frames_total) gives messages/sec.
#pragma once

#include "tv/core/event.hpp"

#include <cstdint>
#include <memory>
#include <optional>

namespace prometheus {
class Counter;
class Gauge;
class Registry;
}  // namespace prometheus

namespace tv {

// Per-feed metric handles (labels: exchange, symbol). Owned by the Metrics registry.
struct FeedMetrics {
  prometheus::Counter* frames = nullptr;           // websocket frames received
  prometheus::Counter* book_messages = nullptr;    // book snapshots and updates applied
  prometheus::Counter* events = nullptr;           // BookEvents emitted
  prometheus::Counter* gaps = nullptr;             // sequence gaps (OKX, Coinbase)
  prometheus::Counter* checksum_checks = nullptr;  // Kraken checksums verified
  prometheus::Counter* checksum_failures = nullptr;
  prometheus::Counter* parse_errors = nullptr;
  prometheus::Counter* venue_errors = nullptr;
  prometheus::Counter* reconnects = nullptr;       // every new connection after the first
  prometheus::Counter* resyncs = nullptr;          // reconnects forced by integrity failures
  prometheus::Counter* storage_dropped = nullptr;  // items refused by a full storage queue
  prometheus::Counter* raw_bytes_written = nullptr;
  prometheus::Counter* event_bytes_written = nullptr;
  prometheus::Gauge* connected = nullptr;        // 1 while subscribed and healthy
  prometheus::Gauge* last_frame_unix = nullptr;  // receive time of the last frame, seconds
};

class Metrics {
 public:
  Metrics();
  Metrics(const Metrics&) = delete;
  Metrics& operator=(const Metrics&) = delete;
  Metrics(Metrics&&) = delete;
  Metrics& operator=(Metrics&&) = delete;
  ~Metrics();

  FeedMetrics add_feed(Exchange exchange, const Symbol& symbol);

  // Process-wide gauges, refreshed by update_process().
  void update_process(std::uint64_t storage_queue_bytes);

  [[nodiscard]] std::shared_ptr<prometheus::Registry> registry() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Resident set size of this process, if the platform exposes it.
std::optional<std::uint64_t> process_rss_bytes() noexcept;

void inc(prometheus::Counter* c, double v = 1.0) noexcept;
void set(prometheus::Gauge* g, double v) noexcept;

}  // namespace tv
