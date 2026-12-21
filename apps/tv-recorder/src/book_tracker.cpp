#include "tv/recorder/book_tracker.hpp"

#include "tv/book/checksum.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <iterator>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace tv {
namespace {

std::unexpected<IntegrityError> err(IntegrityError::Kind kind, std::string detail) {
  return std::unexpected(IntegrityError{.kind = kind, .detail = std::move(detail)});
}

// Levels past `depth` on one side, best first.
template <typename Map>
void collect_beyond(const Map& side, std::size_t depth, Side s, std::vector<Level>& out) {
  if (side.size() <= depth) {
    return;
  }
  auto it = side.begin();
  std::advance(it, static_cast<std::ptrdiff_t>(depth));
  for (; it != side.end(); ++it) {
    out.push_back(Level{.side = s, .price = it->first, .size = Size{0}});
  }
}

}  // namespace

std::string to_string(const IntegrityError& e) {
  std::string kind;
  switch (e.kind) {
    case IntegrityError::Kind::kChecksumMismatch:
      kind = "checksum mismatch";
      break;
    case IntegrityError::Kind::kSequenceGap:
      kind = "sequence gap";
      break;
    case IntegrityError::Kind::kNoSnapshot:
      kind = "update before snapshot";
      break;
    case IntegrityError::Kind::kNoPrecision:
      kind = "no instrument precision";
      break;
    case IntegrityError::Kind::kChecksumError:
      kind = "checksum not computable";
      break;
    case IntegrityError::Kind::kWrongSymbol:
      kind = "wrong symbol";
      break;
  }
  return e.detail.empty() ? kind : kind + ": " + e.detail;
}

BookTracker::BookTracker(TrackerConfig config) : config_(config) {}

void BookTracker::set_precision(int price_decimals, int qty_decimals) {
  precision_ = Precision{.price = price_decimals, .qty = qty_decimals};
}

void BookTracker::reset() {
  book_.clear();
  linked_.reset();
  have_snapshot_ = false;
}

std::expected<ApplyResult, IntegrityError> BookTracker::apply(const BookMessage& msg,
                                                              std::int64_t recv_ts_ns,
                                                              std::vector<BookEvent>& out) {
  if (msg.symbol != config_.symbol) {
    return err(IntegrityError::Kind::kWrongSymbol, std::string(msg.symbol.view()));
  }
  // Sequence continuity is checked before applying: a gapped update must not touch the book.
  if (const auto* linked = std::get_if<SeqLinked>(&msg.seq)) {
    if (auto r = linked_.check(msg.snapshot, linked->prev, linked->cur); !r) {
      if (r.error().kind == SeqGap::Kind::kNoSnapshot) {
        return err(IntegrityError::Kind::kNoSnapshot, {});
      }
      return err(IntegrityError::Kind::kSequenceGap, "expected prev " +
                                                         std::to_string(r.error().expected) +
                                                         ", got " + std::to_string(r.error().got));
    }
  }
  if (!msg.snapshot && !have_snapshot_) {
    return err(IntegrityError::Kind::kNoSnapshot, {});
  }
  if (msg.snapshot) {
    book_.clear();
    have_snapshot_ = true;
  }

  const std::size_t first = out.size();
  const std::uint8_t base = msg.snapshot ? flags::kSnapshot : std::uint8_t{0};
  const auto emit = [&](const Level& lv) {
    out.push_back(BookEvent{.exchange = config_.exchange,
                            .symbol = config_.symbol,
                            .exchange_ts_ns = msg.exchange_ts_ns,
                            .recv_ts_ns = recv_ts_ns,
                            .side = lv.side,
                            .price = lv.price,
                            .size = lv.size,
                            .flags = base,
                            .seq = msg.seq});
  };
  for (const Level& lv : msg.levels) {
    book_.apply(lv.side, lv.price, lv.size);
    emit(lv);
  }
  if (config_.depth > 0) {
    // The venue silently drops levels that fall out of the subscribed depth. Emit them as
    // deletes so the event stream alone reproduces this book.
    std::vector<Level> dropped;
    collect_beyond(book_.bids(), config_.depth, Side::kBid, dropped);
    collect_beyond(book_.asks(), config_.depth, Side::kAsk, dropped);
    book_.truncate(config_.depth);
    for (const Level& lv : dropped) {
      emit(lv);
    }
  }
  if (out.size() > first) {
    out[first].flags |= flags::kBatchStart;
    out.back().flags |= flags::kBatchEnd;
  }

  ApplyResult result;
  if (const auto* crc = std::get_if<SeqChecksum>(&msg.seq)) {
    if (!precision_) {
      return err(IntegrityError::Kind::kNoPrecision, {});
    }
    const auto computed = kraken_checksum(book_, precision_->price, precision_->qty);
    if (!computed) {
      return err(IntegrityError::Kind::kChecksumError, std::string(to_string(computed.error())));
    }
    if (*computed != crc->crc) {
      return err(IntegrityError::Kind::kChecksumMismatch,
                 "venue " + std::to_string(crc->crc) + ", computed " + std::to_string(*computed));
    }
    result.checksum_verified = true;
  }
  return result;
}

}  // namespace tv
