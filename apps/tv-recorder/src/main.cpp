// tv-recorder: record live L2 order books from Kraken, OKX and Coinbase.
//
//   tv-recorder [--config tickvault.toml] [--run-for SECONDS]

#include "tv/recorder/config.hpp"
#include "tv/recorder/metrics.hpp"
#include "tv/recorder/session.hpp"
#include "tv/recorder/storage_service.hpp"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/error_code.hpp>
#include <openssl/ssl.h>
#include <prometheus/exposer.h>
#include <prometheus/registry.h>
#include <spdlog/spdlog.h>

#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace asio = boost::asio;

struct Args {
  std::optional<std::filesystem::path> config;
  std::optional<std::int64_t> run_for_seconds;
};

void usage() {
  static_cast<void>(
      std::fputs("usage: tv-recorder [--config FILE] [--run-for SECONDS]\n"
                 "  --config FILE      TOML config (default: built-in six feeds, ./data, :9100)\n"
                 "  --run-for SECONDS  stop cleanly after this long (for soak tests)\n",
                 stderr));
}

std::optional<Args> parse_args(std::span<char*> argv) {
  Args a;
  for (std::size_t i = 1; i < argv.size(); ++i) {
    const std::string_view arg = argv[i];
    const bool has_value = i + 1 < argv.size();
    if (arg == "--config" && has_value) {
      a.config = argv[++i];
    } else if (arg == "--run-for" && has_value) {
      const std::string_view v = argv[++i];
      std::int64_t secs = 0;
      const auto [ptr, ec] = std::from_chars(v.begin(), v.end(), secs);
      if (ec != std::errc{} || ptr != v.end() || secs <= 0) {
        return std::nullopt;
      }
      a.run_for_seconds = secs;
    } else {
      return std::nullopt;
    }
  }
  return a;
}

bool configure_tls(asio::ssl::context& ctx, const std::filesystem::path& ca_file) {
  ctx.set_options(asio::ssl::context::default_workarounds | asio::ssl::context::no_sslv2 |
                  asio::ssl::context::no_sslv3 | asio::ssl::context::no_tlsv1 |
                  asio::ssl::context::no_tlsv1_1);
  ctx.set_verify_mode(asio::ssl::verify_peer);
  boost::system::error_code ec;
  std::optional<std::filesystem::path> bundle =
      ca_file.empty() ? tv::find_system_ca_bundle() : std::optional(ca_file);
  if (bundle) {
    ctx.load_verify_file(bundle->string(), ec);  // NOLINT(bugprone-unused-return-value): ec
    if (!ec) {
      spdlog::info("TLS: trusting CAs from {}", bundle->string());
      return true;
    }
    spdlog::error("TLS: cannot load {}: {}", bundle->string(), ec.message());
    return false;
  }
  ctx.set_default_verify_paths(ec);  // NOLINT(bugprone-unused-return-value): ec
  if (ec) {
    spdlog::error("TLS: no CA bundle found; set ca_file in the config");
    return false;
  }
  spdlog::warn("TLS: no CA bundle found, using OpenSSL default paths");
  return true;
}

asio::awaitable<void> process_metrics_loop(tv::Metrics& metrics,
                                           const tv::StorageService& storage) {
  asio::steady_timer timer(co_await asio::this_coro::executor);
  for (;;) {
    metrics.update_process(storage.queued_bytes());
    timer.expires_after(std::chrono::seconds{5});
    if (const auto [ec] = co_await timer.async_wait(asio::as_tuple(asio::use_awaitable)); ec) {
      co_return;
    }
  }
}

int run(const Args& args) {
  auto loaded = args.config ? tv::load_config(*args.config) : tv::default_config();
  if (!loaded) {
    spdlog::critical("{}", loaded.error());
    return 2;
  }
  const tv::RecorderConfig& cfg = *loaded;
  spdlog::set_level(spdlog::level::from_str(cfg.log_level));

  tv::Metrics metrics;
  std::optional<prometheus::Exposer> exposer;
  try {
    exposer.emplace(cfg.metrics_listen);
    exposer->RegisterCollectable(metrics.registry());
  } catch (const std::exception& e) {
    spdlog::critical("metrics: cannot listen on {}: {}", cfg.metrics_listen, e.what());
    return 2;
  }
  spdlog::info("metrics on http://{}/metrics", cfg.metrics_listen);

  std::vector<tv::FeedKey> keys;
  std::vector<tv::FeedMetrics> feed_metrics;
  keys.reserve(cfg.feeds.size());
  feed_metrics.reserve(cfg.feeds.size());
  for (const tv::FeedConfig& f : cfg.feeds) {
    keys.push_back(tv::FeedKey{.exchange = f.exchange, .symbol = f.symbol});
    feed_metrics.push_back(metrics.add_feed(f.exchange, f.symbol));
  }

  const tv::StorageHooks hooks{
      .on_bytes =
          [&feed_metrics](tv::FeedId id, tv::SegmentKind kind, std::uint64_t n) {
            const tv::FeedMetrics& m = feed_metrics.at(id);
            tv::inc(kind == tv::SegmentKind::kRaw ? m.raw_bytes_written : m.event_bytes_written,
                    static_cast<double>(n));
          },
      .on_error =
          [&cfg](tv::FeedId id, tv::SegmentKind kind, const tv::IoError& e) {
            const tv::FeedConfig& f = cfg.feeds.at(id);
            spdlog::error("storage {} {} {}: {}", tv::to_string(f.exchange), f.symbol.view(),
                          tv::to_string(kind), e.message());
          },
      .on_open =
          [](const std::filesystem::path& p, const tv::RecoveryInfo& r) {
            if (r.truncated_bytes > 0) {
              spdlog::warn("storage: {} recovered {} records, truncated {} torn bytes", p.string(),
                           r.records, r.truncated_bytes);
            } else {
              spdlog::info("storage: writing {}", p.string());
            }
          },
  };
  tv::StorageService storage(cfg.storage, keys, hooks);
  storage.start();

  asio::io_context ioc(1);
  asio::ssl::context tls(asio::ssl::context::tls_client);
  if (!configure_tls(tls, cfg.ca_file)) {
    storage.stop();
    return 2;
  }

  std::vector<std::unique_ptr<tv::FeedSession>> sessions;
  sessions.reserve(cfg.feeds.size());
  for (std::size_t i = 0; i < cfg.feeds.size(); ++i) {
    sessions.push_back(std::make_unique<tv::FeedSession>(
        cfg.feeds[i], tls, &storage, static_cast<tv::FeedId>(i), feed_metrics[i]));
    asio::co_spawn(
        ioc, sessions.back()->run(),
        [name = std::string(tv::to_string(cfg.feeds[i].exchange))](const std::exception_ptr& e) {
          if (e) {
            // run() catches per-connection exceptions; reaching here means its own loop failed.
            spdlog::critical("{}: feed supervisor stopped unexpectedly", name);
          }
        });
  }
  asio::co_spawn(ioc, process_metrics_loop(metrics, storage), asio::detached);

  asio::signal_set signals(ioc, SIGINT, SIGTERM);
  signals.async_wait([&ioc](const boost::system::error_code& ec, int sig) {
    if (!ec) {
      spdlog::info("signal {}: shutting down", sig);
      ioc.stop();
    }
  });
  asio::steady_timer deadline(ioc);
  if (args.run_for_seconds) {
    deadline.expires_after(std::chrono::seconds{*args.run_for_seconds});
    deadline.async_wait([&ioc](const boost::system::error_code& ec) {
      if (!ec) {
        spdlog::info("--run-for elapsed: shutting down");
        ioc.stop();
      }
    });
  }

  spdlog::info("recording {} feeds into {}", cfg.feeds.size(), cfg.storage.root.string());
  ioc.run();

  // Sessions are suspended; flush and fsync everything that was queued.
  storage.stop();
  spdlog::info("storage flushed and closed");
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  // Last-resort boundary: startup code may throw (allocation, Asio setup, logging).
  try {
    spdlog::set_pattern("%Y-%m-%dT%H:%M:%S.%eZ %^%-5l%$ %v", spdlog::pattern_time_type::utc);
    const auto args = parse_args(std::span(argv, static_cast<std::size_t>(argc)));
    if (!args) {
      usage();
      return 2;
    }
    return run(*args);
  } catch (const std::exception& e) {
    static_cast<void>(std::fputs("fatal: ", stderr));
    static_cast<void>(std::fputs(e.what(), stderr));
    static_cast<void>(std::fputs("\n", stderr));
    return 1;
  } catch (...) {
    static_cast<void>(std::fputs("fatal: unknown exception\n", stderr));
    return 1;
  }
}
