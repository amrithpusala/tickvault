#include "tv/recorder/storage_service.hpp"

#include "tv/core/codec.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <mutex>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace tv {
namespace {

std::int64_t wall_ns() noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

}  // namespace

StorageService::StorageService(StorageConfig config, const std::vector<FeedKey>& feeds,
                               StorageHooks hooks)
    : config_(std::move(config)), hooks_(std::move(hooks)) {
  streams_.reserve(feeds.size());
  for (const FeedKey& f : feeds) {
    streams_.push_back(Stream{
        .raw =
            RotatingWriter(config_.root, SegmentKind::kRaw, f.exchange, f.symbol, hooks_.on_open),
        .events = RotatingWriter(config_.root, SegmentKind::kEvents, f.exchange, f.symbol,
                                 hooks_.on_open),
        .block = {},
    });
  }
}

StorageService::~StorageService() {
  stop();
}

void StorageService::start() {
  const std::scoped_lock lock(mu_);
  if (running_) {
    return;
  }
  running_ = true;
  stopping_ = false;
  thread_ = std::thread([this] { run(); });
}

void StorageService::stop() {
  {
    const std::scoped_lock lock(mu_);
    if (!running_) {
      return;
    }
    stopping_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) {
    thread_.join();
  }
  const std::scoped_lock lock(mu_);
  running_ = false;
}

bool StorageService::push(Item item, std::size_t bytes) {
  {
    const std::scoped_lock lock(mu_);
    if (!running_ || stopping_ || queued_bytes_ + bytes > config_.max_queue_bytes) {
      return false;
    }
    queued_bytes_ += bytes;
    queue_.push_back(std::move(item));
  }
  cv_.notify_one();
  return true;
}

bool StorageService::submit_raw(FeedId feed, std::int64_t recv_ts_ns, std::string frame) {
  if (feed >= streams_.size()) {
    return false;
  }
  const std::size_t bytes = frame.size() + sizeof(RawItem);
  return push(RawItem{.feed = feed, .recv_ts_ns = recv_ts_ns, .frame = std::move(frame)}, bytes);
}

bool StorageService::submit_events(FeedId feed, std::vector<BookEvent> events) {
  if (feed >= streams_.size()) {
    return false;
  }
  const std::size_t bytes = (events.size() * sizeof(BookEvent)) + sizeof(EventsItem);
  return push(EventsItem{.feed = feed, .events = std::move(events)}, bytes);
}

std::size_t StorageService::queued_bytes() const {
  const std::scoped_lock lock(mu_);
  return queued_bytes_;
}

void StorageService::report(FeedId feed, SegmentKind kind, const std::expected<void, IoError>& r,
                            std::uint64_t bytes) const {
  if (!r) {
    if (hooks_.on_error) {
      hooks_.on_error(feed, kind, r.error());
    }
    return;
  }
  if (bytes > 0 && hooks_.on_bytes) {
    hooks_.on_bytes(feed, kind, bytes);
  }
}

void StorageService::write_block(FeedId feed, std::int64_t now_ns) {
  Stream& s = streams_[feed];
  if (s.block.empty()) {
    return;
  }
  auto payload = s.block.finish(config_.zstd_level);
  if (!payload) {
    // zstd only fails on misuse or allocation failure; surface it as an I/O error.
    report(feed, SegmentKind::kRaw,
           std::unexpected(IoError{.kind = IoError::Kind::kIo, .err = 0, .op = "zstd"}), 0);
    return;
  }
  report(feed, SegmentKind::kRaw, s.raw.append(now_ns, *payload),
         payload->size() + kRecordHeaderSize);
}

void StorageService::handle(RawItem& item) {
  Stream& s = streams_[item.feed];
  s.block.add(item.recv_ts_ns, item.frame);
  if (s.block.raw_bytes() >= kRawBlockTargetBytes) {
    write_block(item.feed, item.recv_ts_ns);
  }
}

void StorageService::handle(const EventsItem& item) {
  Stream& s = streams_[item.feed];
  std::vector<std::uint8_t> buf;
  buf.reserve(kMaxEncodedLen);
  for (const BookEvent& ev : item.events) {
    buf.clear();
    encode(ev, buf);
    report(item.feed, SegmentKind::kEvents, s.events.append(ev.recv_ts_ns, buf),
           buf.size() + kRecordHeaderSize);
  }
}

void StorageService::flush_all(bool sync, std::int64_t now_ns) {
  for (FeedId f = 0; f < streams_.size(); ++f) {
    write_block(f, now_ns);
    Stream& s = streams_[f];
    report(f, SegmentKind::kRaw, sync ? s.raw.sync() : s.raw.flush(), 0);
    report(f, SegmentKind::kEvents, sync ? s.events.sync() : s.events.flush(), 0);
  }
}

void StorageService::run() {
  using Clock = std::chrono::steady_clock;
  auto next_flush = Clock::now() + config_.flush_interval;
  auto next_sync = Clock::now() + config_.sync_interval;
  std::deque<Item> batch;

  for (;;) {
    bool stopping = false;
    {
      std::unique_lock lock(mu_);
      cv_.wait_until(lock, next_flush, [this] { return stopping_ || !queue_.empty(); });
      batch.swap(queue_);
      queued_bytes_ = 0;
      stopping = stopping_;
    }
    for (Item& item : batch) {
      std::visit([this](auto& it) { handle(it); }, item);
    }
    batch.clear();

    const auto now = Clock::now();
    if (stopping) {
      flush_all(/*sync=*/true, wall_ns());
      for (FeedId f = 0; f < streams_.size(); ++f) {
        report(f, SegmentKind::kRaw, streams_[f].raw.close(), 0);
        report(f, SegmentKind::kEvents, streams_[f].events.close(), 0);
      }
      return;
    }
    if (now >= next_flush) {
      const bool sync = now >= next_sync;
      flush_all(sync, wall_ns());
      next_flush = now + config_.flush_interval;
      if (sync) {
        next_sync = now + config_.sync_interval;
      }
    }
  }
}

}  // namespace tv
