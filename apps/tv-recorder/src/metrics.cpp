#include "tv/recorder/metrics.hpp"

#include <prometheus/counter.h>
#include <prometheus/family.h>
#include <prometheus/gauge.h>
#include <prometheus/registry.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>

#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(__linux__)
#include <unistd.h>

#include <fstream>
#endif

namespace tv {

struct Metrics::Impl {
  std::shared_ptr<prometheus::Registry> registry = std::make_shared<prometheus::Registry>();

  prometheus::Family<prometheus::Counter>& counter(const std::string& name,
                                                   const std::string& help) const {
    return prometheus::BuildCounter().Name(name).Help(help).Register(*registry);
  }
  prometheus::Family<prometheus::Gauge>& gauge(const std::string& name,
                                               const std::string& help) const {
    return prometheus::BuildGauge().Name(name).Help(help).Register(*registry);
  }

  prometheus::Family<prometheus::Counter>& frames =
      counter("tv_frames_total", "Websocket frames received");
  prometheus::Family<prometheus::Counter>& book_messages =
      counter("tv_book_messages_total", "Book snapshots and updates applied");
  prometheus::Family<prometheus::Counter>& events =
      counter("tv_book_events_total", "Normalized BookEvents emitted");
  prometheus::Family<prometheus::Counter>& gaps =
      counter("tv_sequence_gaps_total", "Sequence gaps detected");
  prometheus::Family<prometheus::Counter>& checksum_checks =
      counter("tv_checksum_checks_total", "Exchange checksums verified");
  prometheus::Family<prometheus::Counter>& checksum_failures =
      counter("tv_checksum_failures_total", "Exchange checksum mismatches");
  prometheus::Family<prometheus::Counter>& parse_errors =
      counter("tv_parse_errors_total", "Frames that failed to parse");
  prometheus::Family<prometheus::Counter>& venue_errors =
      counter("tv_venue_errors_total", "Error messages sent by the venue");
  prometheus::Family<prometheus::Counter>& reconnects =
      counter("tv_reconnects_total", "Connections opened after the first");
  prometheus::Family<prometheus::Counter>& resyncs =
      counter("tv_resyncs_total", "Reconnects forced by gaps or checksum failures");
  prometheus::Family<prometheus::Counter>& dropped =
      counter("tv_storage_dropped_total", "Items refused by a full storage queue");
  prometheus::Family<prometheus::Counter>& bytes =
      counter("tv_bytes_written_total", "Bytes appended to segment files");
  prometheus::Family<prometheus::Gauge>& connected =
      gauge("tv_feed_connected", "1 while the feed is connected");
  prometheus::Family<prometheus::Gauge>& last_frame =
      gauge("tv_last_frame_timestamp_seconds", "Receive time of the last frame");
  prometheus::Gauge& rss = gauge("tv_process_resident_memory_bytes", "Resident set size").Add({});
  prometheus::Gauge& queue =
      gauge("tv_storage_queue_bytes", "Bytes waiting for the storage thread").Add({});
};

Metrics::Metrics() : impl_(std::make_unique<Impl>()) {}
Metrics::~Metrics() = default;

FeedMetrics Metrics::add_feed(Exchange exchange, const Symbol& symbol) {
  const std::map<std::string, std::string> labels = {{"exchange", std::string(to_string(exchange))},
                                                     {"symbol", std::string(symbol.view())}};
  const auto with = [&labels](const char* key, const char* value) {
    auto l = labels;
    l.emplace(key, value);
    return l;
  };
  Impl& m = *impl_;
  return FeedMetrics{
      .frames = &m.frames.Add(labels),
      .book_messages = &m.book_messages.Add(labels),
      .events = &m.events.Add(labels),
      .gaps = &m.gaps.Add(labels),
      .checksum_checks = &m.checksum_checks.Add(labels),
      .checksum_failures = &m.checksum_failures.Add(labels),
      .parse_errors = &m.parse_errors.Add(labels),
      .venue_errors = &m.venue_errors.Add(labels),
      .reconnects = &m.reconnects.Add(labels),
      .resyncs = &m.resyncs.Add(labels),
      .storage_dropped = &m.dropped.Add(labels),
      .raw_bytes_written = &m.bytes.Add(with("kind", "raw")),
      .event_bytes_written = &m.bytes.Add(with("kind", "events")),
      .connected = &m.connected.Add(labels),
      .last_frame_unix = &m.last_frame.Add(labels),
  };
}

void Metrics::update_process(std::uint64_t storage_queue_bytes) {
  if (const auto rss = process_rss_bytes()) {
    impl_->rss.Set(static_cast<double>(*rss));
  }
  impl_->queue.Set(static_cast<double>(storage_queue_bytes));
}

std::shared_ptr<prometheus::Registry> Metrics::registry() const {
  return impl_->registry;
}

std::optional<std::uint64_t> process_rss_bytes() noexcept {
#if defined(__APPLE__)
  mach_task_basic_info_data_t info{};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  // NOLINTNEXTLINE(*-reinterpret-cast)
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info),
                &count) != KERN_SUCCESS) {
    return std::nullopt;
  }
  return info.resident_size;
#elif defined(__linux__)
  std::ifstream statm("/proc/self/statm");
  std::uint64_t pages_total = 0;
  std::uint64_t pages_resident = 0;
  if (!(statm >> pages_total >> pages_resident)) {
    return std::nullopt;
  }
  const long page = ::sysconf(_SC_PAGESIZE);
  return page > 0 ? std::optional<std::uint64_t>(pages_resident * static_cast<std::uint64_t>(page))
                  : std::nullopt;
#else
  return std::nullopt;
#endif
}

void inc(prometheus::Counter* c, double v) noexcept {
  if (c != nullptr) {
    c->Increment(v);
  }
}

void set(prometheus::Gauge* g, double v) noexcept {
  if (g != nullptr) {
    g->Set(v);
  }
}

}  // namespace tv
