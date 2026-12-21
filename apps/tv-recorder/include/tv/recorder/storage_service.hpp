// Dedicated writer thread for all feeds.
//
// Network threads never touch the disk: they hand raw frames and normalized events to a
// bounded queue. The writer thread owns every segment writer, batches raw frames into zstd
// blocks, flushes every second and fsyncs every few seconds and on shutdown.
#pragma once

#include "tv/core/event.hpp"
#include "tv/recorder/raw_block.hpp"
#include "tv/recorder/rotating_writer.hpp"
#include "tv/recorder/segment.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <variant>
#include <vector>

namespace tv {

using FeedId = std::uint32_t;

struct FeedKey {
  Exchange exchange = Exchange::kKraken;
  Symbol symbol;
};

struct StorageConfig {
  std::filesystem::path root = "data";
  std::chrono::milliseconds flush_interval{1000};
  std::chrono::milliseconds sync_interval{5000};
  // Queue bound. Past it, submissions are refused (and counted by the caller) rather than
  // letting memory grow without limit.
  std::size_t max_queue_bytes = std::size_t{128} * 1024 * 1024;
  int zstd_level = 3;
};

struct StorageHooks {
  std::function<void(FeedId, SegmentKind, std::uint64_t bytes)> on_bytes;
  std::function<void(FeedId, SegmentKind, const IoError&)> on_error;
  std::function<void(const std::filesystem::path&, const RecoveryInfo&)> on_open;
};

class StorageService {
 public:
  StorageService(StorageConfig config, const std::vector<FeedKey>& feeds, StorageHooks hooks = {});
  StorageService(const StorageService&) = delete;
  StorageService& operator=(const StorageService&) = delete;
  StorageService(StorageService&&) = delete;
  StorageService& operator=(StorageService&&) = delete;
  ~StorageService();

  void start();
  // Drain the queue, write pending blocks, fsync and close every segment, join the thread.
  void stop();

  // Thread safe. Return false (and drop the data) when the queue is full or stopped.
  bool submit_raw(FeedId feed, std::int64_t recv_ts_ns, std::string frame);
  bool submit_events(FeedId feed, std::vector<BookEvent> events);

  [[nodiscard]] std::size_t queued_bytes() const;

 private:
  struct RawItem {
    FeedId feed;
    std::int64_t recv_ts_ns;
    std::string frame;
  };
  struct EventsItem {
    FeedId feed;
    std::vector<BookEvent> events;
  };
  using Item = std::variant<RawItem, EventsItem>;

  struct Stream {
    RotatingWriter raw;
    RotatingWriter events;
    RawBlockBuilder block;
  };

  bool push(Item item, std::size_t bytes);
  void run();
  void handle(RawItem& item);
  void handle(const EventsItem& item);
  void write_block(FeedId feed, std::int64_t now_ns);
  void flush_all(bool sync, std::int64_t now_ns);
  void report(FeedId feed, SegmentKind kind, const std::expected<void, IoError>& r,
              std::uint64_t bytes) const;

  StorageConfig config_;
  StorageHooks hooks_;
  std::vector<Stream> streams_;

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::deque<Item> queue_;
  std::size_t queued_bytes_ = 0;
  bool stopping_ = false;
  bool running_ = false;
  std::thread thread_;
};

}  // namespace tv
