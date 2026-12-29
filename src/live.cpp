// depthbook_live: live Binance order book.
//
//   depthbook_live [--symbol btcusdt] [--limit 5000] [--duration SECONDS] [--quiet]
//              [--busy-poll] [--pin-cpu N] [--record BASE] [--drop-every N]
//
// One thread, one io_context, C++20 coroutines. Per WebSocket frame:
//   parse -> BookSync (Binance sync procedure) -> apply -> print top of book
// when it changed. Market data goes to stdout, diagnostics to stderr.
// Connection handling: TLS with SNI + certificate and host-name verification,
// automatic ping/pong (Beast answers server pings while a read is pending),
// idle timeout, reconnect with exponential backoff + jitter (the server also
// drops every connection after 24 h), REST 429/418 Retry-After backoff,
// `serverShutdown` events, sequence gaps (book discarded, new REST snapshot)
// and SIGINT/SIGTERM.
//
// --busy-poll spins on io_context::poll() instead of sleeping in epoll: with
// one event per 100 ms a sleeping core drops its clock and loses its caches,
// which costs ~10x in local latency. Pin it too (--pin-cpu 2).
// --record BASE writes the raw frames to BASE.events.jsonl and the first REST
// snapshot to BASE.snapshot.json (the format depthbook_replay and the tests use).
// --drop-every N drops every Nth frame to demonstrate gap recovery.

#include <pthread.h>
#include <sched.h>

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <openssl/ssl.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ios>
#include <memory>
#include <print>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "book/ladder_side.hpp"
#include "book_sync.hpp"
#include "depth_parser.hpp"
#include "fixed_point.hpp"
#include "order_book.hpp"
#include "types.hpp"

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ssl = asio::ssl;
using tcp = asio::ip::tcp;
using namespace std::chrono_literals;
using asio::use_awaitable;

namespace
{

using Book = depthbook::OrderBook<depthbook::LadderSide<16>>;

struct Options
{
  std::string symbol = "btcusdt";
  std::string ws_host = "stream.binance.com";
  std::string ws_port = "9443";
  std::string rest_host = "api.binance.com";
  unsigned limit = 5000;
  double duration_s = 0; // 0 = run until signalled
  bool quiet = false;
  bool busy_poll = false;
  int pin_cpu = -1;
  unsigned drop_every = 0;
  std::string record;
};

// OpenSSL's SSL_set_tlsext_host_name is a macro containing a C-style cast.
void set_sni(SSL* ssl, const std::string& host)
{
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
  if (SSL_set_tlsext_host_name(ssl, host.c_str()) != 1)
    throw std::runtime_error("SNI setup failed");
#pragma GCC diagnostic pop
}

class LiveClient
{
public:
  LiveClient(asio::io_context& ioc, Options opt)
      : ioc_(ioc), opt_(std::move(opt)), backoff_timer_(ioc)
  {
    ssl_.set_default_verify_paths();
    ssl_.set_verify_mode(ssl::verify_peer);
    if (!opt_.record.empty())
    {
      if (const auto dir = std::filesystem::path(opt_.record).parent_path(); !dir.empty())
        std::filesystem::create_directories(dir);
      record_events_.open(opt_.record + ".events.jsonl", std::ios::binary | std::ios::trunc);
      if (!record_events_)
        throw std::runtime_error("cannot open " + opt_.record + ".events.jsonl");
    }
  }

  // Reconnect loop: one session per connection, exponential backoff with
  // jitter between attempts (reset after a session that went live).
  asio::awaitable<void> run()
  {
    auto delay = 500ms;
    std::mt19937 rng(std::random_device{}());
    while (!stopping_)
    {
      bool went_live = false;
      try
      {
        went_live = co_await session();
      }
      catch (const std::exception& e)
      {
        if (!stopping_)
          std::println(stderr, "[live] session ended: {}", e.what());
      }
      sync_.reset();
      if (stopping_)
        break;
      delay = went_live ? 500ms : delay;
      const auto wait =
          delay + std::chrono::milliseconds(rng() % static_cast<unsigned>(delay.count() / 2 + 1));
      std::println(stderr, "[live] reconnecting in {}", wait);
      backoff_timer_.expires_after(wait);
      boost::system::error_code ec;
      co_await backoff_timer_.async_wait(asio::redirect_error(use_awaitable, ec));
      delay = std::min<std::chrono::milliseconds>(delay * 2, 30s);
    }
    print_stats();
  }

  void stop()
  {
    stopping_ = true;
    backoff_timer_.cancel();
    if (ws_ != nullptr)
      beast::get_lowest_layer(*ws_).cancel();
  }

private:
  using WsStream = beast::websocket::stream<beast::ssl_stream<beast::tcp_stream>>;

  asio::awaitable<bool> session()
  {
    tcp::resolver resolver(ioc_);
    const auto endpoints =
        co_await resolver.async_resolve(opt_.ws_host, opt_.ws_port, use_awaitable);
    auto ws = std::make_unique<WsStream>(ioc_, ssl_);
    ws_ = ws.get();
    struct Clear
    {
      WsStream*& p;
      ~Clear() { p = nullptr; }
    } clear{ws_};

    auto& tcp_layer = beast::get_lowest_layer(*ws);
    tcp_layer.expires_after(10s);
    co_await tcp_layer.async_connect(endpoints, use_awaitable);
    tcp_layer.socket().set_option(tcp::no_delay(true));
    set_sni(ws->next_layer().native_handle(), opt_.ws_host);
    ws->next_layer().set_verify_callback(ssl::host_name_verification(opt_.ws_host));
    co_await ws->next_layer().async_handshake(ssl::stream_base::client, use_awaitable);
    tcp_layer.expires_never(); // websocket timeouts take over: idle 300 s with keep-alive pings
    ws->set_option(beast::websocket::stream_base::timeout::suggested(beast::role_type::client));
    const std::string target = "/ws/" + opt_.symbol + "@depth@100ms";
    co_await ws->async_handshake(opt_.ws_host + ":" + opt_.ws_port, target, use_awaitable);
    std::println(stderr, "[live] connected wss://{}:{}{}", opt_.ws_host, opt_.ws_port, target);

    beast::flat_buffer buffer;
    buffer.reserve(1 << 16);
    bool went_live = false;
    while (!stopping_)
    {
      buffer.consume(buffer.size());
      co_await ws->async_read(buffer, use_awaitable);
      const std::string_view frame(static_cast<const char*>(buffer.cdata().data()), buffer.size());
      if (opt_.drop_every != 0 && ++frames_ % opt_.drop_every == 0)
      {
        std::println(stderr, "[live] debug: dropping frame {}", frames_);
        continue;
      }
      if (record_events_.is_open())
        record_events_ << frame << '\n';
      if (!co_await on_frame(frame))
        break; // serverShutdown: reconnect now
      went_live = went_live || sync_.live();
    }
    if (!stopping_)
    {
      boost::system::error_code ec;
      co_await ws->async_close(beast::websocket::close_code::normal,
                               asio::redirect_error(use_awaitable, ec));
    }
    co_return went_live;
  }

  // Returns false when the connection should be dropped and re-established.
  asio::awaitable<bool> on_frame(std::string_view frame)
  {
    const auto t0 = std::chrono::steady_clock::now();
    const depthbook::ParseStatus st = depthbook::parse_depth(frame, msg_);
    if (st == depthbook::ParseStatus::not_depth_event)
    {
      const bool shutdown = frame.contains("serverShutdown");
      if (shutdown)
        std::println(stderr, "[live] serverShutdown received");
      co_return !shutdown; // otherwise e.g. a subscription response
    }
    if (st != depthbook::ParseStatus::ok)
    {
      // An unparseable event means we may have lost an update: resync.
      std::println(stderr, "[live] bad frame ({}), resyncing", depthbook::to_string(st));
      sync_.reset();
      co_return true;
    }
    const depthbook::UpdateId local_before = sync_.local_id();
    const depthbook::SyncAction a = sync_.on_update(msg_);
    if (a == depthbook::SyncAction::applied)
    {
      const depthbook::TopOfBook top = book_.top();
      latencies_ns_.push_back(
          static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now() - t0)
                                         .count()));
      if (latencies_ns_.size() == latencies_ns_.capacity()) // keep memory bounded on long runs
        latencies_ns_.erase(latencies_ns_.begin(),
                            latencies_ns_.begin() + std::ssize(latencies_ns_) / 2);
      publish(top);
    }
    else if (a == depthbook::SyncAction::request_snapshot || a == depthbook::SyncAction::gap_resync)
    {
      if (a == depthbook::SyncAction::gap_resync)
        std::println(stderr, "[live] sequence gap: book at {}, event starts at U={}: resyncing",
                     local_before, msg_.first_id);
      co_await synchronise();
    }
    co_return true;
  }

  // Fetch REST snapshots until the state machine accepts one. Stream frames
  // keep arriving in the socket meanwhile and are buffered by BookSync once
  // read again (the server tolerates the < 1 s this takes).
  asio::awaitable<void> synchronise()
  {
    for (int attempt = 0; attempt < 10 && !stopping_; ++attempt)
    {
      const std::string body = co_await fetch_snapshot();
      if (depthbook::parse_depth(body, snapshot_) != depthbook::ParseStatus::ok ||
          snapshot_.last_id == 0)
        throw std::runtime_error("bad REST snapshot");
      if (!opt_.record.empty() && !snapshot_recorded_)
      {
        std::ofstream(opt_.record + ".snapshot.json", std::ios::binary) << body;
        snapshot_recorded_ = true;
      }
      else if (!opt_.record.empty())
        std::println(stderr, "[live] WARNING: resync while recording: the capture now has a gap");
      switch (sync_.on_snapshot(snapshot_))
      {
      case depthbook::SnapshotAction::live:
        std::println(stderr, "[live] book live at update id {} ({} bids, {} asks)",
                     sync_.local_id(), book_.bids().size(), book_.asks().size());
        publish(book_.top());
        co_return;
      case depthbook::SnapshotAction::refetch:
        std::println(stderr, "[live] snapshot older than buffered events, refetching");
        break;
      case depthbook::SnapshotAction::gap_resync:
        std::println(stderr, "[live] buffered events do not connect, refetching");
        break;
      }
      asio::steady_timer t(ioc_, 250ms);
      co_await t.async_wait(use_awaitable);
    }
    throw std::runtime_error("could not synchronise with the REST snapshot");
  }

  asio::awaitable<std::string> fetch_snapshot()
  {
    tcp::resolver resolver(ioc_);
    const auto endpoints = co_await resolver.async_resolve(opt_.rest_host, "443", use_awaitable);
    beast::ssl_stream<beast::tcp_stream> stream(ioc_, ssl_);
    set_sni(stream.native_handle(), opt_.rest_host);
    stream.set_verify_callback(ssl::host_name_verification(opt_.rest_host));
    beast::get_lowest_layer(stream).expires_after(10s);
    co_await beast::get_lowest_layer(stream).async_connect(endpoints, use_awaitable);
    co_await stream.async_handshake(ssl::stream_base::client, use_awaitable);
    std::string symbol = opt_.symbol;
    std::ranges::transform(symbol, symbol.begin(), [](unsigned char c) { return std::toupper(c); });
    http::request<http::empty_body> req{
        http::verb::get, "/api/v3/depth?symbol=" + symbol + "&limit=" + std::to_string(opt_.limit),
        11};
    req.set(http::field::host, opt_.rest_host);
    req.set(http::field::user_agent, "depthbook");
    co_await http::async_write(stream, req, use_awaitable);
    beast::flat_buffer buf;
    http::response<http::string_body> res;
    co_await http::async_read(stream, buf, res, use_awaitable);
    boost::system::error_code ec;
    co_await stream.async_shutdown(asio::redirect_error(use_awaitable, ec));
    if (res.result() == http::status::too_many_requests || res.result_int() == 418)
    {
      // Rate limited (418 = IP banned for ignoring 429s): honour Retry-After.
      int wait_s = 5;
      if (const auto it = res.find(http::field::retry_after); it != res.end())
        std::from_chars(it->value().data(), it->value().data() + it->value().size(), wait_s);
      wait_s = std::clamp(wait_s, 1, 120);
      std::println(stderr, "[live] REST rate-limited (HTTP {}), backing off {} s", res.result_int(),
                   wait_s);
      asio::steady_timer backoff(ioc_, std::chrono::seconds(wait_s));
      co_await backoff.async_wait(use_awaitable);
    }
    if (res.result() != http::status::ok)
      throw std::runtime_error("snapshot HTTP " + std::to_string(res.result_int()));
    co_return std::move(res.body());
  }

  // "<bid px> <bid qty> - <ask px> <ask qty>", only when it changed.
  void publish(const depthbook::TopOfBook& top)
  {
    if (top.bid_price != 0 && top.ask_price != 0 && top.bid_price >= top.ask_price) [[unlikely]]
      std::println(stderr, "[live] WARNING: crossed book (bid={} >= ask={})", top.bid_price,
                   top.ask_price);
    if (top == last_top_ || opt_.quiet)
      return;
    last_top_ = top;
    using depthbook::format_fixed, depthbook::price_decimals, depthbook::qty_decimals;
    std::println("{} {} - {} {}", format_fixed(top.bid_price, price_decimals),
                 format_fixed(static_cast<std::uint64_t>(top.bid_qty), qty_decimals),
                 format_fixed(top.ask_price, price_decimals),
                 format_fixed(static_cast<std::uint64_t>(top.ask_qty), qty_decimals));
    std::fflush(stdout);
  }

  void print_stats()
  {
    auto& v = latencies_ns_;
    if (v.empty())
      return;
    std::ranges::sort(v);
    auto pct = [&](double p)
    { return v[static_cast<std::size_t>(p * static_cast<double>(v.size() - 1))]; };
    std::println(stderr,
                 "[live] local processing per event (parse+sync+apply+top), last {} events: "
                 "p50 {} ns, p99 {} ns, p99.9 {} ns, max {} ns",
                 v.size(), pct(0.5), pct(0.99), pct(0.999), v.back());
  }

  asio::io_context& ioc_;
  Options opt_;
  ssl::context ssl_{ssl::context::tls_client};
  depthbook::DepthMessage msg_;
  depthbook::DepthMessage snapshot_;
  Book book_{16384};
  depthbook::BookSync<Book> sync_{book_};
  depthbook::TopOfBook last_top_{};
  asio::steady_timer backoff_timer_;
  WsStream* ws_ = nullptr;
  bool stopping_ = false;
  bool snapshot_recorded_ = false;
  std::uint64_t frames_ = 0;
  std::ofstream record_events_;
  std::vector<std::uint32_t> latencies_ns_ = []
  {
    std::vector<std::uint32_t> v;
    v.reserve(1 << 18);
    return v;
  }();
};

bool parse_args(int argc, char** argv, Options& o)
{
  for (int i = 1; i < argc; ++i)
  {
    const std::string_view a = argv[i];
    auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "--symbol")
      o.symbol = next();
    else if (a == "--limit")
      o.limit = static_cast<unsigned>(std::stoul(next()));
    else if (a == "--duration")
      o.duration_s = std::stod(next());
    else if (a == "--pin-cpu")
      o.pin_cpu = std::stoi(next());
    else if (a == "--drop-every")
      o.drop_every = static_cast<unsigned>(std::stoul(next()));
    else if (a == "--record")
      o.record = next();
    else if (a == "--quiet")
      o.quiet = true;
    else if (a == "--busy-poll")
      o.busy_poll = true;
    else
    {
      std::println(stderr,
                   "usage: depthbook_live [--symbol s] [--limit n] [--duration sec] [--quiet] "
                   "[--busy-poll] [--pin-cpu c] [--record base] [--drop-every n]");
      return false;
    }
  }
  std::ranges::transform(o.symbol, o.symbol.begin(),
                         [](unsigned char c) { return std::tolower(c); });
  return true;
}

} // namespace

int main(int argc, char** argv)
{
  Options opt;
  try
  {
    if (!parse_args(argc, argv, opt))
      return 1;
  }
  catch (const std::exception&) // std::stoul and friends
  {
    std::println(stderr, "invalid or missing option value");
    return 1;
  }
  if (opt.pin_cpu >= 0)
  {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(static_cast<std::size_t>(opt.pin_cpu), &set);
    if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set) != 0)
      std::println(stderr, "[live] WARNING: could not pin to CPU {}", opt.pin_cpu);
  }
  try
  {
    asio::io_context ioc(1);
    LiveClient client(ioc, opt);
    asio::signal_set signals(ioc, SIGINT, SIGTERM);
    signals.async_wait(
        [&](const boost::system::error_code& ec, int)
        {
          if (!ec)
            client.stop();
        });
    asio::steady_timer deadline(ioc);
    if (opt.duration_s > 0)
    {
      deadline.expires_after(std::chrono::duration_cast<std::chrono::steady_clock::duration>(
          std::chrono::duration<double>(opt.duration_s)));
      deadline.async_wait(
          [&](const boost::system::error_code& ec)
          {
            if (!ec)
              client.stop();
          });
    }
    asio::co_spawn(ioc, client.run(),
                   [&](const std::exception_ptr& e)
                   {
                     signals.cancel();
                     deadline.cancel();
                     if (e)
                       std::rethrow_exception(e);
                   });
    if (opt.busy_poll)
      while (!ioc.stopped())
        ioc.poll();
    else
      ioc.run();
  }
  catch (const std::exception& e)
  {
    std::println(stderr, "[live] fatal: {}", e.what());
    return 1;
  }
  return 0;
}
