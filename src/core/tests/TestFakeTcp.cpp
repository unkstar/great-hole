#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <unordered_map>
#include <vector>

#include <boost/asio.hpp>
#include <gtest/gtest.h>

#include "Asio.hpp"
#include "Cancel.hpp"
#include "Coroutine.hpp"
#include "EndpointFakeTcp.hpp"
#include "FecConfig.hpp"
#include "FecPipeline.hpp"
#include "Fiber.hpp"
#include "GetCurrentFiber.hpp"
#include "IPv4TcpPacket.hpp"
#include "Manager.hpp"
#include "Packet.hpp"
#include "Select.hpp"
#include "resolvers/ResolverStaticEndpoint.hpp"

using boost::asio::ip::udp;
using namespace gh;
using namespace gh::FakeTcpWire;

namespace {

void RunEventLoop(boost::asio::io_context& io) {
  io.restart();
  io.run();
}

Packet MakeInnerPayloadPacket(uint32_t seq, std::size_t len = 1100) {
  if (len < 16) {
    len = 16;
  }
  Packet p(len);
  uint8_t* b = p.Data().data();
  for (std::size_t i = 0; i < len; ++i) {
    b[i] = static_cast<uint8_t>((seq + i * 31u) & 0xFFu);
  }
  b[0] = 0x45; // IPv4
  b[9] = 17;   // UDP
  TcpPoolProto::WriteU16BE(b + 2, static_cast<uint16_t>(len));
  WriteU32BE(b + 12, seq);
  return p;
}

uint32_t ReadInnerPayloadSeq(const Packet& p) {
  return ReadU32BE(p.Data().data() + 12);
}

// In-memory collector Endpoint so FecPipeline can run rootlessly in GoogleTest!
class MemoryEndpoint : public Endpoint {
public:
  Omni::Fiber::Coroutine<ErrorCode> Read(Packet& p, Cancel& c) override {
    while (_Queue.empty()) {
      if (c.IsTriggered() || _Service.value()._Stop.IsTriggered()) {
        co_return ErrorCode{AppErrorCategory::kOperationAborted, kAppError};
      }
      auto w = std::make_shared<Omni::Fiber::Event<>>();
      _Waiter = w;
      co_await Omni::Fiber::Select(
          Omni::Fiber::SelectPair(c.GetFiberCancelEvent(), []() {}),
          Omni::Fiber::SelectPair(_Service.value()._Stop.GetFiberCancelEvent(), []() {}),
          Omni::Fiber::SelectPair(*w, []() {}));
      if (_Waiter == w) {
        _Waiter.reset();
      }
    }
    p = std::move(_Queue.front());
    _Queue.pop_front();
    co_return ErrorCode{};
  }

  ErrorCode TryRead(Packet& p) override {
    if (_Queue.empty()) {
      return ErrorCode{AppErrorCategory::kOperationAborted, kAppError};
    }
    p = std::move(_Queue.front());
    _Queue.pop_front();
    return ErrorCode{};
  }

  bool TryWriteSync(Packet& p, ErrorCode& ec) override {
    Push(p);
    ec = ErrorCode{};
    return true;
  }

  Omni::Fiber::Coroutine<ErrorCode> Write(Packet& p, Cancel& c) override {
    if (c.IsTriggered()) {
      co_return ErrorCode{AppErrorCategory::kOperationAborted, kAppError};
    }
    Push(p);
    co_return ErrorCode{};
  }

  void InjectInput(Packet p) {
    Push(p);
  }

  std::size_t QueuedCount() const noexcept { return _Queue.size(); }

protected:
  std::string GetName() const override { return "MemoryEndpoint"; }
  Omni::Fiber::Coroutine<ErrorCode> DoStart() override { co_return ErrorCode{}; }
  Omni::Fiber::Coroutine<void> DoWork() override {
    co_await _Service.value()._Stop.GetFiberCancelEvent();
    if (_Waiter) {
      auto w = std::exchange(_Waiter, nullptr);
      w->Fire();
    }
  }
  Omni::Fiber::Coroutine<ErrorCode> DoGracefulStop() override {
    co_await _PipielineUsageCounter.WaitAll();
    co_return ErrorCode{};
  }

private:
  void Push(const Packet& p) {
    Packet copy(p.DataSize());
    std::memcpy(copy.Data().data(), p.Data().data(), p.DataSize());
    _Queue.push_back(std::move(copy));
    if (_Waiter) {
      auto w = std::exchange(_Waiter, nullptr);
      w->Fire();
    }
  }

  std::deque<Packet> _Queue;
  std::shared_ptr<Omni::Fiber::Event<>> _Waiter;
};

// Strict Linux nf_conntrack (be_liberal = 0) + DPI retransmit-byte-consistency verifier!
class StrictConntrackMiddlebox {
public:
  struct DirState {
    bool syn_seen = false;
    uint8_t wscale = 0;
    uint32_t max_end = 0;     // td_end: highest seq+len observed crossing middlebox in this dir
    uint32_t max_win = 65535; // td_maxwin
    uint32_t max_rhs = 0;     // td_maxend: highest ack + scaled_win advertised BY this dir
    std::map<uint32_t, std::vector<uint8_t>> seen_payloads;
  };

  struct ConnTrack {
    DirState dir[2]; // 0 = C->S, 1 = S->C
  };

  uint64_t invalid_packets = 0;
  uint64_t dpi_retx_mismatch = 0;
  uint64_t verified_retx_identical = 0;
  uint64_t total_checked = 0;

  // dir_idx: 0 = client->server, 1 = server->client. Call BEFORE post-middlebox packet drop!
  bool InspectAndValidate(int dir_idx, std::span<const uint8_t> raw) {
    ++total_checked;
    ParsedTcpPacket pkt;
    if (!ParseIpv4TcpPacket(raw, pkt, true)) {
      ++invalid_packets;
      return false;
    }

    const uint16_t cli_port = (dir_idx == 0) ? pkt.src_port : pkt.dst_port;
    const uint16_t srv_port = (dir_idx == 0) ? pkt.dst_port : pkt.src_port;
    const uint32_t key = (static_cast<uint32_t>(cli_port) << 16) | srv_port;
    auto& ct = _Tracks[key];
    auto& s = ct.dir[dir_idx];
    auto& r = ct.dir[1 - dir_idx];

    const uint32_t seg_end = pkt.seq + static_cast<uint32_t>(pkt.payload.size()) +
                             ((pkt.flags & kTcpSyn) ? 1u : 0u) +
                             ((pkt.flags & kTcpFin) ? 1u : 0u);

    if (pkt.flags & kTcpSyn) {
      s.syn_seen = true;
      s.wscale = pkt.has_wscale ? pkt.wscale : 0;
      if (!s.max_end || SeqGt(seg_end, s.max_end)) {
        s.max_end = seg_end;
      }
      const uint32_t win = pkt.window;
      s.max_win = std::max<uint32_t>(s.max_win, win);
      if ((pkt.flags & kTcpAck) && r.syn_seen) {
        // Rule III on SYN+ACK: cannot ACK beyond peer's SYN+1
        if (SeqGt(pkt.ack, r.max_end)) {
          ++invalid_packets;
          return false;
        }
        s.max_rhs = pkt.ack + std::max<uint32_t>(1, win << s.wscale);
      }
      return true;
    }

    if (!s.syn_seen || !r.syn_seen) {
      ++invalid_packets;
      return false;
    }

    // Rule I (be_liberal=0): upper bound seq+len must not exceed receiver's advertised window rhs!
    if (r.max_rhs != 0 && !pkt.payload.empty() && SeqGt(seg_end, r.max_rhs)) {
      ++invalid_packets;
      return false;
    }

    // Rule III (be_liberal=0): ACK & every SACK block must NEVER exceed bytes actually sent by peer (Ghost ACK check!)
    if (pkt.flags & kTcpAck) {
      if (SeqGt(pkt.ack, r.max_end)) {
        ++invalid_packets;
        return false;
      }
      for (std::size_t i = 0; i < pkt.sack_count; ++i) {
        if (SeqGt(pkt.sacks[i].end, r.max_end)) {
          ++invalid_packets;
          return false;
        }
      }
      const uint32_t scaled_win = static_cast<uint32_t>(pkt.window) << s.wscale;
      s.max_win = std::max<uint32_t>(s.max_win, scaled_win);
      const uint32_t new_rhs = pkt.ack + std::max<uint32_t>(1, scaled_win);
      if (s.max_rhs == 0 || SeqGt(new_rhs, s.max_rhs)) {
        s.max_rhs = new_rhs;
      }
    }

    if (SeqGt(seg_end, s.max_end)) {
      s.max_end = seg_end;
    }

    // DPI Retransmission Payload Byte-Consistency Verification
    if (!pkt.payload.empty()) {
      auto it = s.seen_payloads.find(pkt.seq);
      if (it == s.seen_payloads.end()) {
        if (s.seen_payloads.size() > 8192) {
          s.seen_payloads.erase(s.seen_payloads.begin());
        }
        s.seen_payloads.emplace(pkt.seq, std::vector<uint8_t>(pkt.payload.begin(), pkt.payload.end()));
      } else {
        if (it->second.size() != pkt.payload.size() ||
            std::memcmp(it->second.data(), pkt.payload.data(), pkt.payload.size()) != 0) {
          ++dpi_retx_mismatch;
          return false;
        }
        ++verified_retx_identical;
      }
    }

    return true;
  }

private:
  std::unordered_map<uint32_t, ConnTrack> _Tracks;
};

} // namespace

TEST(FakeTcpTest, HandshakeAuthMultiChannelAndTarpitDefense) {
  boost::asio::io_context io;
  Omni::Fiber::AsioExecutor executor(io);
  Omni::Fiber::Manager manager(executor);

  FakeTcpConfig srv_cfg;
  srv_cfg.local_ip = "198.51.100.2";
  srv_cfg.local_port = 24433;
  srv_cfg.cipher = TcpPoolCipher::kAes256Gcm;
  srv_cfg.tarpit_min_ms = 60;
  srv_cfg.tarpit_max_ms = 90;

  FakeTcpConfig cli_cfg;
  cli_cfg.local_ip = "198.51.100.10";
  cli_cfg.cipher = TcpPoolCipher::kAes256Gcm;

  FakeTcpConfig bad_cfg;
  bad_cfg.local_ip = "198.51.100.11";
  bad_cfg.cipher = TcpPoolCipher::kAes256Gcm;

  auto server = std::make_shared<FakeTcp>(io, srv_cfg);
  auto client = std::make_shared<FakeTcp>(io, cli_cfg);
  auto bad_client = std::make_shared<FakeTcp>(io, bad_cfg);

  StrictConntrackMiddlebox conntrack;

  // Wire virtual network between client (.10), bad_client (.11), and server (.2)
  client->SetVirtualWireOutput([&](std::span<const uint8_t> raw) {
    EXPECT_TRUE(conntrack.InspectAndValidate(0, raw));
    std::vector<uint8_t> copy(raw.begin(), raw.end());
    boost::asio::post(io, [server, copy = std::move(copy)]() {
      server->InjectVirtualWirePacket(copy);
    });
  });

  bad_client->SetVirtualWireOutput([&](std::span<const uint8_t> raw) {
    std::vector<uint8_t> copy(raw.begin(), raw.end());
    boost::asio::post(io, [server, copy = std::move(copy)]() {
      server->InjectVirtualWirePacket(copy);
    });
  });

  server->SetVirtualWireOutput([&](std::span<const uint8_t> raw) {
    ParsedTcpPacket p;
    ASSERT_TRUE(ParseIpv4TcpPacket(raw, p, true));
    std::vector<uint8_t> copy(raw.begin(), raw.end());
    if (p.dst_ip == boost::asio::ip::make_address_v4("198.51.100.10").to_uint()) {
      EXPECT_TRUE(conntrack.InspectAndValidate(1, raw));
      boost::asio::post(io, [client, copy = std::move(copy)]() {
        client->InjectVirtualWirePacket(copy);
      });
    } else {
      boost::asio::post(io, [bad_client, copy = std::move(copy)]() {
        bad_client->InjectVirtualWirePacket(copy);
      });
    }
  });

  bool passed = false;
  manager.SpawnRoot("root", [&]() -> Omni::Fiber::Coroutine<void> {
    auto& current = co_await Omni::Fiber::GetCurrentFiber();
    EXPECT_FALSE(co_await server->Start());
    EXPECT_FALSE(co_await client->Start());
    EXPECT_FALSE(co_await bad_client->Start());

    std::vector<uint8_t> psk(32, 0x42);
    std::vector<uint8_t> wrong_psk(32, 0x99);

    FakeTcpChannelConfig ch_cfg;
    ch_cfg.conns = 2;
    auto srv_ch = co_await server->CreateChannel(psk, ch_cfg);

    udp::endpoint target(boost::asio::ip::make_address_v4("198.51.100.2"), 24433);
    auto cli_ch = co_await client->CreateChannel(psk, std::make_shared<ResolverStaticEndpoint>(target), ch_cfg);

    FakeTcpChannelConfig bad_ch_cfg;
    bad_ch_cfg.conns = 1;
    auto bad_ch = co_await bad_client->CreateChannel(wrong_psk, std::make_shared<ResolverStaticEndpoint>(target), bad_ch_cfg);

    boost::asio::steady_timer timer(io);
    for (int i = 0; i < 60 && cli_ch->GetStatsSnapshot().ready_conns < 2; ++i) {
      timer.expires_after(std::chrono::milliseconds(10));
      co_await timer.async_wait(Omni::Fiber::AsioUseFiber);
    }
    EXPECT_EQ(cli_ch->GetStatsSnapshot().ready_conns, 2u);
    EXPECT_EQ(bad_ch->GetStatsSnapshot().ready_conns, 0u);
    EXPECT_GE(server->AuthFailures(), 1u);

    // Bidirectional encrypted packet exchange
    Cancel cancel;
    for (uint32_t i = 0; i < 50; ++i) {
      Packet tx = MakeInnerPayloadPacket(i, 900);
      EXPECT_FALSE(co_await cli_ch->Write(tx, cancel));
    }
    std::set<uint32_t> got;
    for (uint32_t i = 0; i < 50; ++i) {
      Packet rx;
      EXPECT_FALSE(co_await srv_ch->Read(rx, cancel));
      EXPECT_EQ(rx.DataSize(), 900u);
      got.insert(ReadInnerPayloadSeq(rx));
    }
    EXPECT_EQ(got.size(), 50u);
    EXPECT_EQ(conntrack.invalid_packets, 0u);

    // Wait for tarpit FIN+ACK cleanup on bad_client
    timer.expires_after(std::chrono::milliseconds(110));
    co_await timer.async_wait(Omni::Fiber::AsioUseFiber);

    co_await bad_client->Stop();
    co_await client->Stop();
    co_await server->Stop();
    co_await current.WaitAll();
    passed = true;
  });

  RunEventLoop(io);
  EXPECT_TRUE(passed);
}

TEST(FakeTcpTest, StrictConntrackZeroInvalidAndZeroRttFecUnder15PctLoss) {
  boost::asio::io_context io;
  Omni::Fiber::AsioExecutor executor(io);
  Omni::Fiber::Manager manager(executor);

  FakeTcpConfig srv_cfg;
  srv_cfg.local_ip = "198.51.100.2";
  srv_cfg.local_port = 24434;
  srv_cfg.cipher = TcpPoolCipher::kAes256Gcm;

  FakeTcpConfig cli_cfg;
  cli_cfg.local_ip = "198.51.100.10";
  cli_cfg.cipher = TcpPoolCipher::kAes256Gcm;

  auto server = std::make_shared<FakeTcp>(io, srv_cfg);
  auto client = std::make_shared<FakeTcp>(io, cli_cfg);

  StrictConntrackMiddlebox conntrack;
  std::mt19937 loss_rng(20261225);
  std::uniform_real_distribution<double> uni(0.0, 1.0);
  bool loss_active = false;
  uint64_t dropped_c2s = 0;
  uint64_t dropped_s2c = 0;

  // Simulated WAN link: middlebox inspects BEFORE downstream 15% packet loss + 8ms one-way delay
  // (models packets crossing local/egress conntrack and getting lost on the international link!)
  auto schedule_delivery = [&](FakeTcp* dst, std::vector<uint8_t> pkt, int delay_ms) {
    auto t = std::make_shared<boost::asio::steady_timer>(io);
    t->expires_after(std::chrono::milliseconds(delay_ms));
    t->async_wait([t, dst, pkt = std::move(pkt)](const boost::system::error_code& ec) {
      if (!ec) {
        dst->InjectVirtualWirePacket(pkt);
      }
    });
  };

  client->SetVirtualWireOutput([&](std::span<const uint8_t> raw) {
    EXPECT_TRUE(conntrack.InspectAndValidate(0, raw));
    if (loss_active && uni(loss_rng) < 0.15) {
      ++dropped_c2s;
      return;
    }
    schedule_delivery(server.get(), std::vector<uint8_t>(raw.begin(), raw.end()), 8);
  });

  server->SetVirtualWireOutput([&](std::span<const uint8_t> raw) {
    if (loss_active && uni(loss_rng) < 0.15) {
      // Dropped BEFORE reaching client-side NAT conntrack!
      ++dropped_s2c;
      return;
    }
    EXPECT_TRUE(conntrack.InspectAndValidate(1, raw));
    schedule_delivery(client.get(), std::vector<uint8_t>(raw.begin(), raw.end()), 8);
  });

  bool passed = false;
  manager.SpawnRoot("root", [&]() -> Omni::Fiber::Coroutine<void> {
    auto& current = co_await Omni::Fiber::GetCurrentFiber();

    auto cli_tx_in = std::make_shared<MemoryEndpoint>();
    auto cli_rx_out = std::make_shared<MemoryEndpoint>();
    auto srv_tx_in = std::make_shared<MemoryEndpoint>();
    auto srv_rx_out = std::make_shared<MemoryEndpoint>();
    EXPECT_FALSE(co_await cli_tx_in->Start());
    EXPECT_FALSE(co_await cli_rx_out->Start());
    EXPECT_FALSE(co_await srv_tx_in->Start());
    EXPECT_FALSE(co_await srv_rx_out->Start());
    EXPECT_FALSE(co_await server->Start());
    EXPECT_FALSE(co_await client->Start());

    std::vector<uint8_t> psk(32, 0x7E);
    FakeTcpChannelConfig ch_cfg;
    ch_cfg.conns = 2;
    ch_cfg.max_tx_mbps = 100.0;
    auto srv_ch = co_await server->CreateChannel(psk, ch_cfg);

    udp::endpoint target(boost::asio::ip::make_address_v4("198.51.100.2"), 24434);
    auto cli_ch = co_await client->CreateChannel(psk, std::make_shared<ResolverStaticEndpoint>(target), ch_cfg);

    boost::asio::steady_timer timer(io);
    for (int i = 0; i < 100 && cli_ch->GetStatsSnapshot().ready_conns < 2; ++i) {
      timer.expires_after(std::chrono::milliseconds(10));
      co_await timer.async_wait(Omni::Fiber::AsioUseFiber);
    }
    EXPECT_EQ(cli_ch->GetStatsSnapshot().ready_conns, 2u);

    // Attach Cauchy RS FecPipeline (mtu=1320, symbol_size=1360, 35% overhead covering 15% loss!)
    FecConfig fec_cfg;
    fec_cfg.fec_codec = "rs";
    fec_cfg.mtu = 1320;
    fec_cfg.symbol_size = 1360;
    fec_cfg.max_batch = 12;
    fec_cfg.timeout_ms = 10;
    fec_cfg.overhead = 0.40f;
    fec_cfg.max_overhead = 0.55f;
    fec_cfg.interleave_depth = 2;
    fec_cfg.reorder_hold_ms = 15;
    fec_cfg.ping_interval_ms = 200;

    auto cli_shared = std::make_shared<FecSharedState>();
    auto srv_shared = std::make_shared<FecSharedState>();

    auto cli_enc = std::make_shared<FecPipeline>(io, cli_tx_in, std::vector<std::shared_ptr<Filter>>{},
                                                 cli_ch, fec_cfg, true, cli_shared);
    auto cli_dec = std::make_shared<FecPipeline>(io, cli_ch, std::vector<std::shared_ptr<Filter>>{},
                                                 cli_rx_out, fec_cfg, false, cli_shared);
    auto srv_enc = std::make_shared<FecPipeline>(io, srv_tx_in, std::vector<std::shared_ptr<Filter>>{},
                                                 srv_ch, fec_cfg, true, srv_shared);
    auto srv_dec = std::make_shared<FecPipeline>(io, srv_ch, std::vector<std::shared_ptr<Filter>>{},
                                                 srv_rx_out, fec_cfg, false, srv_shared);

    EXPECT_FALSE(co_await cli_enc->Start());
    EXPECT_FALSE(co_await cli_dec->Start());
    EXPECT_FALSE(co_await srv_enc->Start());
    EXPECT_FALSE(co_await srv_dec->Start());

    // Enable 15% bidirectional packet loss and stream 400 x 1100B inner packets
    loss_active = true;
    constexpr uint32_t kTotalPkts = 400;
    for (uint32_t i = 0; i < kTotalPkts; ++i) {
      cli_tx_in->InjectInput(MakeInnerPayloadPacket(i, 1100));
      if (i % 8 == 7) {
        timer.expires_after(std::chrono::milliseconds(2));
        co_await timer.async_wait(Omni::Fiber::AsioUseFiber);
      }
    }

    // Allow time for FEC tail flush + SACK hole-patching
    loss_active = false;
    timer.expires_after(std::chrono::milliseconds(350));
    co_await timer.async_wait(Omni::Fiber::AsioUseFiber);

    std::set<uint32_t> unique_recovered;
    Packet rx;
    while (!srv_rx_out->TryRead(rx)) {
      if (rx.DataSize() == 1100) {
        unique_recovered.insert(ReadInnerPayloadSeq(rx));
      }
    }

    auto cli_st = cli_ch->GetStatsSnapshot();
    auto srv_st = srv_ch->GetStatsSnapshot();

    // 1) STRICT be_liberal=0 conntrack + DPI retransmit consistency MUST have ZERO violations!
    EXPECT_EQ(conntrack.invalid_packets, 0u);
    EXPECT_EQ(conntrack.dpi_retx_mismatch, 0u);
    EXPECT_GT(dropped_c2s, 30u);
    EXPECT_GT(srv_st.ooo_direct_deliveries, 20u);
    EXPECT_GT(cli_st.hole_patch_retransmits + cli_st.rto_retransmits, 20u);
    EXPECT_GT(conntrack.verified_retx_identical, 15u);

    // 2) RS FEC 0-RTT recovery over FakeTcp under 15% loss should recover >= 97% of inner packets!
    EXPECT_GE(unique_recovered.size(), static_cast<std::size_t>(kTotalPkts * 97 / 100));

    co_await cli_dec->Stop();
    co_await cli_enc->Stop();
    co_await srv_dec->Stop();
    co_await srv_enc->Stop();
    co_await client->Stop();
    co_await server->Stop();
    co_await cli_tx_in->Stop();
    co_await cli_rx_out->Stop();
    co_await srv_tx_in->Stop();
    co_await srv_rx_out->Stop();
    co_await current.WaitAll();
    passed = true;
  });

  RunEventLoop(io);
  EXPECT_TRUE(passed);
}

TEST(FakeTcpTest, InflightWindowGuardrailHoldsUnderTotalBlackhole) {
  boost::asio::io_context io;
  Omni::Fiber::AsioExecutor executor(io);
  Omni::Fiber::Manager manager(executor);

  FakeTcpConfig srv_cfg;
  srv_cfg.local_ip = "198.51.100.2";
  srv_cfg.local_port = 24435;

  FakeTcpConfig cli_cfg;
  cli_cfg.local_ip = "198.51.100.10";

  auto server = std::make_shared<FakeTcp>(io, srv_cfg);
  auto client = std::make_shared<FakeTcp>(io, cli_cfg);

  StrictConntrackMiddlebox conntrack;
  bool blackhole_acks = false;

  client->SetVirtualWireOutput([&](std::span<const uint8_t> raw) {
    EXPECT_TRUE(conntrack.InspectAndValidate(0, raw));
    std::vector<uint8_t> copy(raw.begin(), raw.end());
    boost::asio::post(io, [server, copy = std::move(copy)]() {
      server->InjectVirtualWirePacket(copy);
    });
  });

  server->SetVirtualWireOutput([&](std::span<const uint8_t> raw) {
    EXPECT_TRUE(conntrack.InspectAndValidate(1, raw));
    if (blackhole_acks) {
      return; // Drop all ACKs back to client!
    }
    std::vector<uint8_t> copy(raw.begin(), raw.end());
    boost::asio::post(io, [client, copy = std::move(copy)]() {
      client->InjectVirtualWirePacket(copy);
    });
  });

  bool passed = false;
  manager.SpawnRoot("root", [&]() -> Omni::Fiber::Coroutine<void> {
    auto& current = co_await Omni::Fiber::GetCurrentFiber();
    EXPECT_FALSE(co_await server->Start());
    EXPECT_FALSE(co_await client->Start());

    std::vector<uint8_t> psk(32, 0x33);
    FakeTcpChannelConfig ch_cfg;
    ch_cfg.conns = 1;
    ch_cfg.inflight_cap_bytes = 32768; // Tight 32 KB inflight cap
    ch_cfg.max_tx_mbps = 200.0;

    auto srv_ch = co_await server->CreateChannel(psk, ch_cfg);
    udp::endpoint target(boost::asio::ip::make_address_v4("198.51.100.2"), 24435);
    auto cli_ch = co_await client->CreateChannel(psk, std::make_shared<ResolverStaticEndpoint>(target), ch_cfg);

    boost::asio::steady_timer timer(io);
    for (int i = 0; i < 60 && cli_ch->GetStatsSnapshot().ready_conns < 1; ++i) {
      timer.expires_after(std::chrono::milliseconds(10));
      co_await timer.async_wait(Omni::Fiber::AsioUseFiber);
    }
    EXPECT_EQ(cli_ch->GetStatsSnapshot().ready_conns, 1u);

    // Blackhole ACKs and push 200 x 1000B = 200 KB (6x inflight_cap_bytes)
    blackhole_acks = true;
    Cancel cancel;
    for (uint32_t i = 0; i < 200; ++i) {
      Packet p = MakeInnerPayloadPacket(i, 1000);
      EXPECT_FALSE(co_await cli_ch->Write(p, cancel));
    }

    timer.expires_after(std::chrono::milliseconds(20));
    co_await timer.async_wait(Omni::Fiber::AsioUseFiber);

    // Client MUST respect inflight_cap_bytes (32 KB => at most ~32 packets sent on wire while ACKs blocked!)
    EXPECT_LE(cli_ch->GetStatsSnapshot().tx_packets, 35u);
    EXPECT_EQ(conntrack.invalid_packets, 0u);

    // Restore ACKs -> remaining queued packets drain cleanly!
    blackhole_acks = false;
    for (int i = 0; i < 60 && srv_ch->GetStatsSnapshot().rx_packets < 200; ++i) {
      timer.expires_after(std::chrono::milliseconds(15));
      co_await timer.async_wait(Omni::Fiber::AsioUseFiber);
    }
    EXPECT_EQ(srv_ch->GetStatsSnapshot().rx_packets, 200u);
    EXPECT_EQ(conntrack.invalid_packets, 0u);

    co_await client->Stop();
    co_await server->Stop();
    co_await current.WaitAll();
    passed = true;
  });

  RunEventLoop(io);
  EXPECT_TRUE(passed);
}

TEST(FakeTcpTest, FiveTupleAffinityPinsInnerTcpAndMicrosecondPacingTimerDrainsBurst) {
  boost::asio::io_context io;
  Omni::Fiber::AsioExecutor executor(io);
  Omni::Fiber::Manager manager(executor);

  FakeTcpConfig srv_cfg;
  srv_cfg.local_ip = "198.51.100.2";
  srv_cfg.local_port = 24436;

  FakeTcpConfig cli_cfg;
  cli_cfg.local_ip = "198.51.100.10";

  auto server = std::make_shared<FakeTcp>(io, srv_cfg);
  auto client = std::make_shared<FakeTcp>(io, cli_cfg);

  StrictConntrackMiddlebox conntrack;
  std::set<uint16_t> c2s_data_outer_ports;
  client->SetVirtualWireOutput([&](std::span<const uint8_t> raw) {
    EXPECT_TRUE(conntrack.InspectAndValidate(0, raw));
    ParsedTcpPacket p;
    ASSERT_TRUE(ParseIpv4TcpPacket(raw, p, true));
    if (p.payload.size() >= 200) {
      c2s_data_outer_ports.insert(p.src_port);
    }
    std::vector<uint8_t> copy(raw.begin(), raw.end());
    boost::asio::post(io, [server, copy = std::move(copy)]() {
      server->InjectVirtualWirePacket(copy);
    });
  });

  server->SetVirtualWireOutput([&](std::span<const uint8_t> raw) {
    EXPECT_TRUE(conntrack.InspectAndValidate(1, raw));
    std::vector<uint8_t> copy(raw.begin(), raw.end());
    boost::asio::post(io, [client, copy = std::move(copy)]() {
      client->InjectVirtualWirePacket(copy);
    });
  });

  auto make_inner_tcp_pkt = [](uint16_t sport, uint32_t seq_idx, std::size_t len) {
    Packet p(len);
    uint8_t* b = p.Data().data();
    std::memset(b, 0xAB, len);
    b[0] = 0x45; // IPv4 IHL=5
    TcpPoolProto::WriteU16BE(b + 2, static_cast<uint16_t>(len));
    b[9] = 6;    // TCP
    WriteU32BE(b + 12, 0x0A000001u); // src 10.0.0.1
    WriteU32BE(b + 16, 0x0A000002u); // dst 10.0.0.2
    TcpPoolProto::WriteU16BE(b + 20, sport);
    TcpPoolProto::WriteU16BE(b + 22, 5201);
    WriteU32BE(b + 24, seq_idx);
    return p;
  };

  bool passed = false;
  manager.SpawnRoot("root", [&]() -> Omni::Fiber::Coroutine<void> {
    auto& current = co_await Omni::Fiber::GetCurrentFiber();
    EXPECT_FALSE(co_await server->Start());
    EXPECT_FALSE(co_await client->Start());

    std::vector<uint8_t> psk(32, 0x5A);
    FakeTcpChannelConfig ch_cfg;
    ch_cfg.conns = 4;
    ch_cfg.affinity = TcpPoolAffinity::kFiveTuple;
    ch_cfg.max_tx_mbps = 200.0;
    ch_cfg.inflight_cap_bytes = 262144; // 256 KB per conn -> 96 KB FEC spillover threshold exercises multi-conn spillover!
    ch_cfg.keepalive_ms = 60; // Trigger keepalive pings on the 3 idle connections to verify zero stale-TSecr RTT inflation!
    ch_cfg.rtt_inflate_ms = 30;

    auto srv_ch = co_await server->CreateChannel(psk, ch_cfg);
    udp::endpoint target(boost::asio::ip::make_address_v4("198.51.100.2"), 24436);
    auto cli_ch = co_await client->CreateChannel(psk, std::make_shared<ResolverStaticEndpoint>(target), ch_cfg);

    boost::asio::steady_timer timer(io);
    for (int i = 0; i < 60 && cli_ch->GetStatsSnapshot().ready_conns < 4; ++i) {
      timer.expires_after(std::chrono::milliseconds(10));
      co_await timer.async_wait(Omni::Fiber::AsioUseFiber);
    }
    EXPECT_EQ(cli_ch->GetStatsSnapshot().ready_conns, 4u);

    // 1) Single inner TCP flow (sport=40001 -> dport=5201): MUST pin to exactly ONE outer TCP connection!
    c2s_data_outer_ports.clear();
    Cancel cancel;
    for (uint32_t i = 0; i < 40; ++i) {
      Packet p = make_inner_tcp_pkt(40001, i, 1000);
      EXPECT_FALSE(co_await cli_ch->Write(p, cancel));
    }
    EXPECT_EQ(c2s_data_outer_ports.size(), 1u);

    for (uint32_t i = 0; i < 40; ++i) {
      Packet rx;
      EXPECT_FALSE(co_await srv_ch->Read(rx, cancel));
      // Strict FIFO order preserved within the single pinned TCP connection!
      EXPECT_EQ(ReadU32BE(rx.Data().data() + 24), i);
    }

    // 2) Burst 360 x 1200B = 432 KB (> 256 KB burst bucket) of non-IP FEC-like frames:
    //    - Must stripe across all 4 outer TCP connections in 32-pkt bursts
    //    - Must drain overflow via _PacingTimer in well under 25 ms!
    c2s_data_outer_ports.clear();
    for (uint32_t i = 0; i < 360; ++i) {
      Packet p(1200);
      uint8_t* b = p.Data().data();
      std::memset(b, 0xCC, 1200);
      b[0] = 0x83; // Non-IP header byte (e.g. FEC frame)
      WriteU32BE(b + 4, i);
      EXPECT_FALSE(co_await cli_ch->Write(p, cancel));
    }

    // Wait 25 ms for microsecond _PacingTimer to drain the remaining ~180 KB overflow
    timer.expires_after(std::chrono::milliseconds(25));
    co_await timer.async_wait(Omni::Fiber::AsioUseFiber);

    EXPECT_GE(c2s_data_outer_ports.size(), 2u);
    EXPECT_EQ(srv_ch->GetStatsSnapshot().rx_packets, 400u);

    // 3) Wait past keepalive_ms (80 ms) while 3 of 4 connections remain idle -> verify zero false SRTT inflation or rate drop!
    timer.expires_after(std::chrono::milliseconds(85));
    co_await timer.async_wait(Omni::Fiber::AsioUseFiber);
    EXPECT_LE(cli_ch->GetStatsSnapshot().srtt_ms, 15u);
    EXPECT_DOUBLE_EQ(cli_ch->GetStatsSnapshot().cur_pacing_mbps, 200.0);
    EXPECT_EQ(conntrack.invalid_packets, 0u);

    // 4) Even with zero inflight spillover (small 220B frames sent in paced micro-batches),
    //    512-packet stripe rotation MUST distribute non-IP FEC frames across ALL 4 outer TCP connections!
    c2s_data_outer_ports.clear();
    for (uint32_t batch = 0; batch < 22; ++batch) {
      for (uint32_t j = 0; j < 100; ++j) {
        Packet p(220);
        uint8_t* b = p.Data().data();
        std::memset(b, 0xDD, 220);
        b[0] = 0x83;
        WriteU32BE(b + 4, batch * 100 + j);
        EXPECT_FALSE(co_await cli_ch->Write(p, cancel));
      }
      timer.expires_after(std::chrono::milliseconds(4));
      co_await timer.async_wait(Omni::Fiber::AsioUseFiber);
    }
    EXPECT_EQ(c2s_data_outer_ports.size(), 4u);
    EXPECT_EQ(srv_ch->GetStatsSnapshot().rx_packets, 2600u);
    EXPECT_EQ(conntrack.invalid_packets, 0u);

    co_await client->Stop();
    co_await server->Stop();
    co_await current.WaitAll();
    passed = true;
  });

  RunEventLoop(io);
  EXPECT_TRUE(passed);
}
