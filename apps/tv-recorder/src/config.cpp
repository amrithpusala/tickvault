#include "tv/recorder/config.hpp"

#include <toml++/toml.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace tv {
namespace {

FeedConfig feed(Exchange ex, std::string_view symbol, std::size_t depth = 100) {
  return FeedConfig{
      .exchange = ex, .symbol = Symbol::make(symbol).value_or(Symbol{}), .depth = depth};
}

bool valid_kraken_depth(std::int64_t d) {
  return d == 10 || d == 25 || d == 100 || d == 500 || d == 1000;
}

}  // namespace

RecorderConfig default_config() {
  RecorderConfig c;
  c.feeds = {
      feed(Exchange::kKraken, "BTC/USD"),   feed(Exchange::kKraken, "ETH/USD"),
      feed(Exchange::kOkx, "BTC-USDT"),     feed(Exchange::kOkx, "ETH-USDT"),
      feed(Exchange::kCoinbase, "BTC-USD"), feed(Exchange::kCoinbase, "ETH-USD"),
  };
  return c;
}

std::expected<RecorderConfig, std::string> parse_config(std::string_view toml_text) {
  toml::table tbl;
  // Startup boundary: toml++ reports parse errors by exception; nothing past here throws.
  try {
    tbl = toml::parse(toml_text);
  } catch (const toml::parse_error& e) {
    std::ostringstream os;
    os << "config: " << e.description() << " at " << e.source().begin;
    return std::unexpected(os.str());
  }

  RecorderConfig c = default_config();
  if (auto v = tbl["data_dir"].value<std::string>()) {
    c.storage.root = *v;
  }
  if (auto v = tbl["metrics_listen"].value<std::string>()) {
    c.metrics_listen = *v;
  }
  if (auto v = tbl["ca_file"].value<std::string>()) {
    c.ca_file = *v;
  }
  if (auto v = tbl["log_level"].value<std::string>()) {
    c.log_level = *v;
  }
  if (auto v = tbl["storage"]["flush_interval_ms"].value<std::int64_t>()) {
    if (*v <= 0) {
      return std::unexpected("config: storage.flush_interval_ms must be positive");
    }
    c.storage.flush_interval = std::chrono::milliseconds{*v};
  }
  if (auto v = tbl["storage"]["sync_interval_ms"].value<std::int64_t>()) {
    if (*v <= 0) {
      return std::unexpected("config: storage.sync_interval_ms must be positive");
    }
    c.storage.sync_interval = std::chrono::milliseconds{*v};
  }
  if (auto v = tbl["storage"]["max_queue_mb"].value<std::int64_t>()) {
    if (*v <= 0 || *v > 1024) {
      return std::unexpected("config: storage.max_queue_mb must be in 1..1024");
    }
    c.storage.max_queue_bytes = static_cast<std::size_t>(*v) * 1024 * 1024;
  }
  if (auto v = tbl["storage"]["zstd_level"].value<std::int64_t>()) {
    if (*v < 1 || *v > 19) {
      return std::unexpected("config: storage.zstd_level must be in 1..19");
    }
    c.storage.zstd_level = static_cast<int>(*v);
  }

  if (const toml::array* feeds = tbl["feeds"].as_array()) {
    c.feeds.clear();
    std::size_t i = 0;
    for (const toml::node& node : *feeds) {
      const std::string where = "config: feeds[" + std::to_string(i++) + "]";
      const toml::table* f = node.as_table();
      if (f == nullptr) {
        return std::unexpected(where + " must be a table");
      }
      const auto ex_name = (*f)["exchange"].value<std::string>();
      const auto sym_name = (*f)["symbol"].value<std::string>();
      if (!ex_name || !sym_name) {
        return std::unexpected(where + " needs exchange and symbol");
      }
      const auto ex = exchange_from_name(*ex_name);
      if (!ex) {
        return std::unexpected(where + ": unknown exchange '" + *ex_name + "'");
      }
      const auto sym = Symbol::make(*sym_name);
      if (!sym) {
        return std::unexpected(where + ": invalid symbol '" + *sym_name + "'");
      }
      FeedConfig fc{.exchange = *ex, .symbol = *sym, .depth = 100};
      if (auto d = (*f)["depth"].value<std::int64_t>()) {
        if (*ex == Exchange::kKraken && !valid_kraken_depth(*d)) {
          return std::unexpected(where + ": Kraken depth must be 10, 25, 100, 500 or 1000");
        }
        fc.depth = static_cast<std::size_t>(*d);
      }
      c.feeds.push_back(fc);
    }
  }
  for (std::size_t a = 0; a < c.feeds.size(); ++a) {
    for (std::size_t b = a + 1; b < c.feeds.size(); ++b) {
      if (c.feeds[a].exchange == c.feeds[b].exchange && c.feeds[a].symbol == c.feeds[b].symbol) {
        return std::unexpected("config: duplicate feed " +
                               std::string(to_string(c.feeds[a].exchange)) + " " +
                               std::string(c.feeds[a].symbol.view()));
      }
    }
  }
  if (c.feeds.empty()) {
    return std::unexpected("config: no feeds configured");
  }
  return c;
}

std::expected<RecorderConfig, std::string> load_config(const std::filesystem::path& path) {
  const std::ifstream in(path);
  if (!in) {
    return std::unexpected("config: cannot read " + path.string());
  }
  std::ostringstream text;
  text << in.rdbuf();
  return parse_config(text.str());
}

std::optional<std::filesystem::path> find_system_ca_bundle() {
  constexpr std::array<std::string_view, 5> kCandidates = {
      "/etc/ssl/certs/ca-certificates.crt",                 // Debian, Ubuntu
      "/etc/pki/tls/certs/ca-bundle.crt",                   // RHEL, Oracle Linux
      "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",  // RHEL 7+
      "/etc/ssl/cert.pem",                                  // macOS, Alpine
      "/usr/local/etc/openssl/cert.pem",
  };
  for (const std::string_view p : kCandidates) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(p, ec)) {
      return std::filesystem::path(p);
    }
  }
  return std::nullopt;
}

}  // namespace tv
