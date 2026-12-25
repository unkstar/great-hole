#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <boost/asio.hpp>
#include <gtest/gtest.h>

#include "Asio.hpp"
#include "Cancel.hpp"
#include "Coroutine.hpp"
#include "EndpointTcpPool.hpp"
#include "Fiber.hpp"
#include "GetCurrentFiber.hpp"
#include "Manager.hpp"
#include "Packet.hpp"
#include "Yield.hpp"
#include "resolvers/ResolverStaticEndpoint.hpp"

using boost::asio::ip::tcp;
using boost::asio::ip::udp;
using namespace gh;

namespace {

void RunEventLoop(boost::asio::io_context& io) {
  io.restart();
  io.run();
}

Packet MakeIpv4TcpPacket(uint32_t src_ip, uint32_t dst_ip, uint16_t sport, uint16_t dport,
                         uint32_t seq, std::size_t total_len = 512) {
  if (total_len < 40) total_len = 40;
  Packet p(total_len);
  uint8_t* b = p.Data().data();
  std::memset(b, 0xAB, total_len);
  b[0] = 0x45; // IPv4, IHL=5 (20B)
  b[9] = 6;    // TCP
  TcpPoolProto::WriteU16BE(b + 2, static_cast<uint16_t>(total_len));
  b[12] = static_cast<uint8_t>(src_ip >> 24);
  b[13] = static_cast<uint8_t>(src_ip >> 16);
  b[14] = static_cast<uint8_t>(src_ip >> 8);
  b[15] = static_cast<uint8_t>(src_ip);
  b[16] = static_cast<uint8_t>(dst_ip >> 24);
  b[17] = static_cast<uint8_t>(dst_ip >> 16);
  b[18] = static_cast<uint8_t>(dst_ip >> 8);
  b[19] = static_cast<uint8_t>(dst_ip);
  TcpPoolProto::WriteU16BE(b + 20, sport);
  TcpPoolProto::WriteU16BE(b + 22, dport);
  b[24] = static_cast<uint8_t>(seq >> 24);
  b[25] = static_cast<uint8_t>(seq >> 16);
  b[26] = static_cast<uint8_t>(seq >> 8);
  b[27] = static_cast<uint8_t>(seq);
  return p;
}

uint32_t ReadPacketSeq(const Packet& p) {
  const uint8_t* b = p.Data().data();
  return (static_cast<uint32_t>(b[24]) << 24) | (static_cast<uint32_t>(b[25]) << 16) |
         (static_cast<uint32_t>(b[26]) << 8) | static_cast<uint32_t>(b[27]);
}

} // namespace

TEST(TcpPoolTest, MultiChannelSinglePortAndStrictInOrderDelivery) {
  boost::asio::io_context io;
  Omni::Fiber::AsioExecutor executor(io);
  Omni::Fiber::Manager manager(executor);

  TcpPoolConfig scfg;
  scfg.cipher = TcpPoolCipher::kAes256Gcm;
  auto server = std::make_shared<TcpPool>(io, tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0), scfg);
  auto clientA = std::make_shared<TcpPool>(io, scfg);
  auto clientB = std::make_shared<TcpPool>(io, scfg);

  bool passed = false;

  manager.SpawnRoot("root", [&]() -> Omni::Fiber::Coroutine<void> {
    auto& current = co_await Omni::Fiber::GetCurrentFiber();

    EXPECT_FALSE(co_await server->Start());
    EXPECT_FALSE(co_await clientA->Start());
    EXPECT_FALSE(co_await clientB->Start());

    std::vector<uint8_t> pskA(32, 0xA1);
    std::vector<uint8_t> pskB(32, 0xB2);

    auto srvChA = co_await server->CreateChannel(pskA);
    auto srvChB = co_await server->CreateChannel(pskB);

    udp::endpoint target_udp(server->LocalEndpoint().address(), server->LocalEndpoint().port());
    auto resA = std::make_shared<ResolverStaticEndpoint>(target_udp);
    auto resB = std::make_shared<ResolverStaticEndpoint>(target_udp);

    TcpPoolChannelConfig ccfg;
    ccfg.conns = 4;
    auto cliChA = co_await clientA->CreateChannel(pskA, resA, ccfg);
    auto cliChB = co_await clientB->CreateChannel(pskB, resB, ccfg);

    // Wait for all 4+4 connections to finish mutual AEAD handshake
    boost::asio::steady_timer waitTimer(io);
    for (int retry = 0; retry < 50; ++retry) {
      if (cliChA->GetStatsSnapshot().ready_conns == 4 && cliChB->GetStatsSnapshot().ready_conns == 4 &&
          srvChA->GetStatsSnapshot().ready_conns == 4 && srvChB->GetStatsSnapshot().ready_conns == 4) {
        break;
      }
      waitTimer.expires_after(std::chrono::milliseconds(10));
      co_await waitTimer.async_wait(Omni::Fiber::AsioUseFiber);
    }
    EXPECT_EQ(cliChA->GetStatsSnapshot().ready_conns, 4u);
    EXPECT_EQ(cliChB->GetStatsSnapshot().ready_conns, 4u);

    // Send 200 packets on single 5-tuple flow over Channel A -> verify 100% strict in-order & Super-Record coalescing!
    Cancel cancelObj;
    constexpr uint32_t kCount = 200;
    auto writerA = current.Spawn("writerA", [&]() -> Omni::Fiber::Coroutine<void> {
      std::vector<Packet> batch;
      for (uint32_t i = 0; i < kCount; ++i) {
        batch.push_back(MakeIpv4TcpPacket(0x0A000001u, 0x08080808u, 54321, 443, i, 600));
        if (batch.size() == 8) {
          EXPECT_FALSE(co_await cliChA->WriteBatch(batch, cancelObj));
          batch.clear();
        }
      }
      if (!batch.empty()) {
        EXPECT_FALSE(co_await cliChA->WriteBatch(batch, cancelObj));
      }
    });

    auto readerA = current.Spawn("readerA", [&]() -> Omni::Fiber::Coroutine<void> {
      for (uint32_t i = 0; i < kCount; ++i) {
        Packet rx;
        EXPECT_FALSE(co_await srvChA->Read(rx, cancelObj));
        EXPECT_EQ(rx.DataSize(), 600u);
        EXPECT_EQ(ReadPacketSeq(rx), i);
      }
    });

    // Simultaneously send reverse traffic on Channel B over the SAME TCP port!
    auto writerB = current.Spawn("writerB", [&]() -> Omni::Fiber::Coroutine<void> {
      for (uint32_t i = 0; i < 40; ++i) {
        auto p = MakeIpv4TcpPacket(0x0A000002u, 0x01010101u, 12345, 8443, 1000 + i, 320);
        EXPECT_FALSE(co_await srvChB->Write(p, cancelObj));
      }
    });

    auto readerB = current.Spawn("readerB", [&]() -> Omni::Fiber::Coroutine<void> {
      for (uint32_t i = 0; i < 40; ++i) {
        Packet rx;
        EXPECT_FALSE(co_await cliChB->Read(rx, cancelObj));
        EXPECT_EQ(rx.DataSize(), 320u);
        EXPECT_EQ(ReadPacketSeq(rx), 1000 + i);
      }
    });

    co_await current.Join(writerA);
    co_await current.Join(readerA);
    co_await current.Join(writerB);
    co_await current.Join(readerB);

    // Super-Record coalescing check: 200 packets in batches of 8 should use far fewer than 200 TLS records!
    auto stA = cliChA->GetStatsSnapshot();
    EXPECT_EQ(stA.tx_packets, kCount);
    EXPECT_LT(stA.tx_records, 60u);

    co_await clientA->Stop();
    co_await clientB->Stop();
    co_await server->Stop();
    co_await current.WaitAll();
    passed = true;
  });

  RunEventLoop(io);
  EXPECT_TRUE(passed);
}

TEST(TcpPoolTest, ActiveProbeTarpitAndWrongPskDefense) {
  boost::asio::io_context io;
  Omni::Fiber::AsioExecutor executor(io);
  Omni::Fiber::Manager manager(executor);

  TcpPoolConfig scfg;
  scfg.cipher = TcpPoolCipher::kChaCha20Poly1305;
  scfg.tarpit_min_ms = 80;
  scfg.tarpit_max_ms = 120;
  scfg.max_tarpit_conns = 4;

  auto server = std::make_shared<TcpPool>(io, tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0), scfg);
  auto badClient = std::make_shared<TcpPool>(io, scfg);

  bool passed = false;

  manager.SpawnRoot("root", [&]() -> Omni::Fiber::Coroutine<void> {
    auto& current = co_await Omni::Fiber::GetCurrentFiber();
    EXPECT_FALSE(co_await server->Start());
    EXPECT_FALSE(co_await badClient->Start());

    std::vector<uint8_t> goodPsk(32, 0x55);
    std::vector<uint8_t> wrongPsk(32, 0x99);
    auto srvCh = co_await server->CreateChannel(goodPsk);

    // 1) Simulate raw HTTP active probe ("GET / HTTP/1.1\r\n\r\n")
    tcp::socket probeSock(io);
    auto [cec] = co_await probeSock.async_connect(server->LocalEndpoint(), Omni::Fiber::AsioUseFiber);
    EXPECT_FALSE(cec);
    std::string httpProbe = "GET / HTTP/1.1\r\nHost: example.com\r\n\r\n";
    co_await probeSock.async_write_some(boost::asio::buffer(httpProbe), Omni::Fiber::AsioUseFiber);

    // 2) Simulate client with wrong PSK
    udp::endpoint target_udp(server->LocalEndpoint().address(), server->LocalEndpoint().port());
    TcpPoolChannelConfig ccfg;
    ccfg.conns = 1;
    auto badCh = co_await badClient->CreateChannel(wrongPsk, std::make_shared<ResolverStaticEndpoint>(target_udp), ccfg);

    boost::asio::steady_timer timer(io);
    timer.expires_after(std::chrono::milliseconds(160));
    co_await timer.async_wait(Omni::Fiber::AsioUseFiber);

    EXPECT_EQ(srvCh->GetStatsSnapshot().ready_conns, 0u);
    EXPECT_GE(server->AuthFailures(), 2u);
    EXPECT_GE(server->TarpitActivations(), 2u);

    boost::system::error_code ec;
    probeSock.close(ec);

    co_await badClient->Stop();
    co_await server->Stop();
    co_await current.WaitAll();
    passed = true;
  });

  RunEventLoop(io);
  EXPECT_TRUE(passed);
}

TEST(TcpPoolTest, UdpOverloadAqmPreservesOuterConnections) {
  boost::asio::io_context io;
  Omni::Fiber::AsioExecutor executor(io);
  Omni::Fiber::Manager manager(executor);

  TcpPoolConfig scfg;
  scfg.cipher = TcpPoolCipher::kAes256Gcm;
  auto server = std::make_shared<TcpPool>(io, tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0), scfg);
  auto client = std::make_shared<TcpPool>(io, scfg);

  bool passed = false;

  manager.SpawnRoot("root", [&]() -> Omni::Fiber::Coroutine<void> {
    auto& current = co_await Omni::Fiber::GetCurrentFiber();
    EXPECT_FALSE(co_await server->Start());
    EXPECT_FALSE(co_await client->Start());

    std::vector<uint8_t> psk(32, 0x77);
    auto srvCh = co_await server->CreateChannel(psk);

    udp::endpoint target_udp(server->LocalEndpoint().address(), server->LocalEndpoint().port());
    TcpPoolChannelConfig ccfg;
    ccfg.conns = 2;
    ccfg.udp_max_unsent = 4096; // Very low UDP ceiling to force AQM tail-drops
    ccfg.udp_spillover = 2048;
    auto cliCh = co_await client->CreateChannel(psk, std::make_shared<ResolverStaticEndpoint>(target_udp), ccfg);

    boost::asio::steady_timer waitTimer(io);
    for (int r = 0; r < 50 && cliCh->GetStatsSnapshot().ready_conns < 2; ++r) {
      waitTimer.expires_after(std::chrono::milliseconds(10));
      co_await waitTimer.async_wait(Omni::Fiber::AsioUseFiber);
    }
    EXPECT_EQ(cliCh->GetStatsSnapshot().ready_conns, 2u);

    // Flood 500 UDP packets without reading on server first -> AQM may drop, outer TCP must NOT disconnect!
    Cancel cancelObj;
    for (uint32_t i = 0; i < 500; ++i) {
      Packet p = MakeIpv4TcpPacket(0x0A000009u, 0x08080404u, 9999, 53, i, 1300);
      p.Data()[9] = 17; // proto = UDP
      EXPECT_FALSE(co_await cliCh->Write(p, cancelObj));
    }

    waitTimer.expires_after(std::chrono::milliseconds(30));
    co_await waitTimer.async_wait(Omni::Fiber::AsioUseFiber);

    auto st = cliCh->GetStatsSnapshot();
    EXPECT_EQ(st.ready_conns, 2u);
    EXPECT_EQ(st.reconnects, 0u);

    co_await client->Stop();
    co_await server->Stop();
    co_await current.WaitAll();
    passed = true;
  });

  RunEventLoop(io);
  EXPECT_TRUE(passed);
}

TEST(TcpPoolTest, HighThroughputEagainDrainStressUnderSmallSocketBufs) {
  boost::asio::io_context io;
  Omni::Fiber::AsioExecutor executor(io);
  Omni::Fiber::Manager manager(executor);

  TcpPoolConfig scfg;
  scfg.cipher = TcpPoolCipher::kAes256Gcm;
  auto server = std::make_shared<TcpPool>(io, tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0), scfg);
  auto client = std::make_shared<TcpPool>(io, scfg);

  bool passed = false;

  manager.SpawnRoot("root", [&]() -> Omni::Fiber::Coroutine<void> {
    auto& current = co_await Omni::Fiber::GetCurrentFiber();
    EXPECT_FALSE(co_await server->Start());
    EXPECT_FALSE(co_await client->Start());

    std::vector<uint8_t> psk(32, 0xCC);
    TcpPoolChannelConfig tinyCfg;
    tinyCfg.conns = 4;
    tinyCfg.send_buf = 32768; // Small SO_SNDBUF to force constant EAGAIN -> SlotDrainWriteLoop swaps!
    tinyCfg.recv_buf = 0;
    tinyCfg.tcp_max_unsent = 16 * 1024 * 1024;

    auto srvCh = co_await server->CreateChannel(psk, tinyCfg);
    udp::endpoint target_udp(server->LocalEndpoint().address(), server->LocalEndpoint().port());
    auto cliCh = co_await client->CreateChannel(psk, std::make_shared<ResolverStaticEndpoint>(target_udp), tinyCfg);

    boost::asio::steady_timer waitTimer(io);
    for (int r = 0; r < 50 && cliCh->GetStatsSnapshot().ready_conns < 4; ++r) {
      waitTimer.expires_after(std::chrono::milliseconds(10));
      co_await waitTimer.async_wait(Omni::Fiber::AsioUseFiber);
    }
    EXPECT_EQ(cliCh->GetStatsSnapshot().ready_conns, 4u);

    // Blast 8,000 x 1340B packets (~10.7 MB) concurrently with deliberate reader stalls
    // to force repeated EAGAIN + tx_pending/tx_inflight swaps + ScheduleSlotFlush posts.
    Cancel cancelObj;
    constexpr uint32_t kTotal = 8000;
    uint32_t rxCount = 0;

    auto srvReader = current.Spawn("srvReader", [&]() -> Omni::Fiber::Coroutine<void> {
      boost::asio::steady_timer stallTimer(io);
      for (;;) {
        Packet rx;
        auto ec = co_await srvCh->Read(rx, cancelObj);
        if (ec) break;
        EXPECT_EQ(rx.DataSize(), 1340u);
        ++rxCount;
        if (rxCount % 600 == 0) {
          stallTimer.expires_after(std::chrono::milliseconds(3));
          co_await stallTimer.async_wait(Omni::Fiber::AsioUseFiber);
        }
        if (rxCount >= kTotal) break;
      }
    });

    auto cliWriter = current.Spawn("cliWriter", [&]() -> Omni::Fiber::Coroutine<void> {
      boost::asio::steady_timer paceTimer(io);
      for (uint32_t i = 0; i < kTotal; ++i) {
        Packet p = MakeIpv4TcpPacket(0x0A000100u + (i % 16), 0x08080808u, 20000 + (i % 16), 443, i, 1340);
        ErrorCode wec;
        cliCh->TryWriteSync(p, wec);
        EXPECT_FALSE(wec);
        if (i % 120 == 119) {
          paceTimer.expires_after(std::chrono::milliseconds(1));
          co_await paceTimer.async_wait(Omni::Fiber::AsioUseFiber);
        }
      }
    });

    co_await current.Join(cliWriter);

    // Give up to 1s for any remaining queued bytes to drain cleanly; cancel once all sent packets arrive
    for (int w = 0; w < 100 && srvCh->GetStatsSnapshot().rx_packets + cliCh->GetStatsSnapshot().aqm_drops_tcp < kTotal; ++w) {
      waitTimer.expires_after(std::chrono::milliseconds(10));
      co_await waitTimer.async_wait(Omni::Fiber::AsioUseFiber);
    }
    cancelObj.Trigger();
    co_await current.Join(srvReader);

    auto st = cliCh->GetStatsSnapshot();
    auto srvSt = srvCh->GetStatsSnapshot();
    // CRITICAL INVARIANT: ZERO AEAD auth failures / ZERO socket drops & 100% exact packet conservation!
    EXPECT_EQ(st.ready_conns, 4u);
    EXPECT_EQ(st.reconnects, 0u);
    EXPECT_EQ(srvSt.rx_packets + st.aqm_drops_tcp, kTotal);
    EXPECT_GT(srvSt.rx_packets, 1000u);

    co_await client->Stop();
    co_await server->Stop();
    co_await current.WaitAll();
    passed = true;
  });

  RunEventLoop(io);
  EXPECT_TRUE(passed);
}
