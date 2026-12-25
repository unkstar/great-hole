#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include <boost/asio.hpp>
#include <gtest/gtest.h>

#include "Asio.hpp"
#include "Cancel.hpp"
#include "Coroutine.hpp"
#include "EndpointUdpDynMux.hpp"
#include "EndpointUdpDynMuxProtocol.hpp"
#include "Fiber.hpp"
#include "GetCurrentFiber.hpp"
#include "Manager.hpp"
#include "Packet.hpp"
#include "Yield.hpp"
#include "resolvers/ResolverStaticEndpoint.hpp"

using boost::asio::ip::udp;
using namespace gh;

namespace {

void RunEventLoop(boost::asio::io_context& io) {
  io.restart();
  io.run();
}

} // namespace

TEST(UdpDynMuxTest, SuccessfulChannelCreationAndDataTransfer) {
  boost::asio::io_context io;
  Omni::Fiber::AsioExecutor executor(io);
  Omni::Fiber::Manager manager(executor);

  auto dev1 = std::make_shared<UdpDynMux>(io, udp::endpoint(boost::asio::ip::address_v6::loopback(), 0));
  auto dev2 = std::make_shared<UdpDynMux>(io, udp::endpoint(boost::asio::ip::address_v6::loopback(), 0));

  bool testPassed = false;

  manager.SpawnRoot("root", [&]() -> Omni::Fiber::Coroutine<void> {
    Omni::Fiber::Fiber& current = co_await Omni::Fiber::GetCurrentFiber();

    auto err1 = co_await dev1->Start();
    EXPECT_FALSE(err1);
    auto err2 = co_await dev2->Start();
    EXPECT_FALSE(err2);

    UdpDynMux::PskType psk = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

    auto ch1 = co_await dev1->CreateChannel(psk);
    EXPECT_NE(ch1, nullptr);

    auto resolver = std::make_shared<ResolverStaticEndpoint>(dev1->LocalEndpoint());
    auto ch2 = co_await dev2->CreateChannel(psk, resolver);
    EXPECT_NE(ch2, nullptr);

    Cancel cancelObj;
    co_await Omni::Fiber::Yield();
    boost::asio::steady_timer waitTimer(io);
    waitTimer.expires_after(std::chrono::milliseconds(20));
    co_await waitTimer.async_wait(Omni::Fiber::AsioUseFiber);
    co_await Omni::Fiber::Yield();

    Packet p1;
    std::string msg1 = "Hello Symmetric Mux!";
    p1._Offset = 2;
    std::copy(msg1.begin(), msg1.end(), p1._Data.begin() + p1._Offset);
    p1._Length = msg1.size();

    bool writeCompleted = false;
    bool readCompleted = false;

    auto writeFiber = current.Spawn("writer", [&]() -> Omni::Fiber::Coroutine<void> {
      auto writeErr = co_await ch2->Write(p1, cancelObj);
      EXPECT_FALSE(writeErr);
      writeCompleted = true;
      co_return;
    });

    auto readFiber = current.Spawn("reader", [&]() -> Omni::Fiber::Coroutine<void> {
      Packet rxP;
      auto readErr = co_await ch1->Read(rxP, cancelObj);
      EXPECT_FALSE(readErr);
      std::string rxMsg(rxP._Data.begin() + rxP._Offset, rxP._Data.begin() + rxP._Offset + rxP._Length);
      EXPECT_EQ(rxMsg, msg1);
      readCompleted = true;
      co_return;
    });

    co_await current.Join(writeFiber);
    co_await current.Join(readFiber);

    EXPECT_TRUE(writeCompleted);
    EXPECT_TRUE(readCompleted);

    Packet p2;
    std::string msg2 = "Reply Symmetric!";
    p2._Offset = 2;
    std::copy(msg2.begin(), msg2.end(), p2._Data.begin() + p2._Offset);
    p2._Length = msg2.size();

    bool replyWriteCompleted = false;
    bool replyReadCompleted = false;

    auto replyWriteFiber = current.Spawn("reply_writer", [&]() -> Omni::Fiber::Coroutine<void> {
      auto writeErr = co_await ch1->Write(p2, cancelObj);
      EXPECT_FALSE(writeErr);
      replyWriteCompleted = true;
      co_return;
    });

    auto replyReadFiber = current.Spawn("reply_reader", [&]() -> Omni::Fiber::Coroutine<void> {
      Packet rxP;
      auto readErr = co_await ch2->Read(rxP, cancelObj);
      EXPECT_FALSE(readErr);
      std::string rxMsg(rxP._Data.begin() + rxP._Offset, rxP._Data.begin() + rxP._Offset + rxP._Length);
      EXPECT_EQ(rxMsg, msg2);
      replyReadCompleted = true;
      co_return;
    });

    co_await current.Join(replyWriteFiber);
    co_await current.Join(replyReadFiber);

    EXPECT_TRUE(replyWriteCompleted);
    EXPECT_TRUE(replyReadCompleted);

    co_await dev1->Stop();
    co_await dev2->Stop();

    co_await current.WaitAll();
    testPassed = true;
    co_return;
  });

  RunEventLoop(io);
  EXPECT_TRUE(testPassed);
}

TEST(UdpDynMuxTest, SimultaneousConnectionStart) {
  boost::asio::io_context io;
  Omni::Fiber::AsioExecutor executor(io);
  Omni::Fiber::Manager manager(executor);

  auto dev1 = std::make_shared<UdpDynMux>(io, udp::endpoint(boost::asio::ip::address_v6::loopback(), 0));
  auto dev2 = std::make_shared<UdpDynMux>(io, udp::endpoint(boost::asio::ip::address_v6::loopback(), 0));

  bool testPassed = false;

  manager.SpawnRoot("root", [&]() -> Omni::Fiber::Coroutine<void> {
    Omni::Fiber::Fiber& current = co_await Omni::Fiber::GetCurrentFiber();

    auto err1 = co_await dev1->Start();
    EXPECT_FALSE(err1);
    auto err2 = co_await dev2->Start();
    EXPECT_FALSE(err2);

    UdpDynMux::PskType psk = {9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9};

    auto res1 = std::make_shared<ResolverStaticEndpoint>(dev2->LocalEndpoint());
    auto res2 = std::make_shared<ResolverStaticEndpoint>(dev1->LocalEndpoint());

    auto ch1 = co_await dev1->CreateChannel(psk, res1);
    auto ch2 = co_await dev2->CreateChannel(psk, res2);

    EXPECT_NE(ch1, nullptr);
    EXPECT_NE(ch2, nullptr);

    Cancel cancelObj;
    co_await Omni::Fiber::Yield();
    boost::asio::steady_timer timer(io);
    timer.expires_after(std::chrono::milliseconds(20));
    co_await timer.async_wait(Omni::Fiber::AsioUseFiber);
    co_await Omni::Fiber::Yield();

    Packet p1;
    std::string msg1 = "Simultaneous!";
    p1._Offset = 2;
    std::copy(msg1.begin(), msg1.end(), p1._Data.begin() + p1._Offset);
    p1._Length = msg1.size();

    bool writeCompleted = false;
    bool readCompleted = false;

    auto writeFiber = current.Spawn("writer", [&]() -> Omni::Fiber::Coroutine<void> {
      auto writeErr = co_await ch1->Write(p1, cancelObj);
      EXPECT_FALSE(writeErr);
      writeCompleted = true;
      co_return;
    });

    auto readFiber = current.Spawn("reader", [&]() -> Omni::Fiber::Coroutine<void> {
      Packet rxP;
      auto readErr = co_await ch2->Read(rxP, cancelObj);
      EXPECT_FALSE(readErr);
      std::string rxMsg(rxP._Data.begin() + rxP._Offset, rxP._Data.begin() + rxP._Offset + rxP._Length);
      EXPECT_EQ(rxMsg, msg1);
      readCompleted = true;
      co_return;
    });

    co_await current.Join(writeFiber);
    co_await current.Join(readFiber);

    EXPECT_TRUE(writeCompleted);
    EXPECT_TRUE(readCompleted);

    co_await dev1->Stop();
    co_await dev2->Stop();

    co_await current.WaitAll();
    testPassed = true;
    co_return;
  });

  RunEventLoop(io);
  EXPECT_TRUE(testPassed);
}

TEST(UdpDynMuxTest, AddressMigration) {
  boost::asio::io_context io;
  Omni::Fiber::AsioExecutor executor(io);
  Omni::Fiber::Manager manager(executor);

  auto dev1 = std::make_shared<UdpDynMux>(io, udp::endpoint(boost::asio::ip::address_v6::loopback(), 0));
  auto dev2 = std::make_shared<UdpDynMux>(io, udp::endpoint(boost::asio::ip::address_v6::loopback(), 0));

  bool testPassed = false;

  manager.SpawnRoot("root", [&]() -> Omni::Fiber::Coroutine<void> {
    Omni::Fiber::Fiber& current = co_await Omni::Fiber::GetCurrentFiber();

    auto err1 = co_await dev1->Start();
    EXPECT_FALSE(err1);
    auto err2 = co_await dev2->Start();
    EXPECT_FALSE(err2);

    UdpDynMux::PskType psk = {7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7};

    auto ch1 = co_await dev1->CreateChannel(psk);
    auto res2 = std::make_shared<ResolverStaticEndpoint>(dev1->LocalEndpoint());
    auto ch2 = co_await dev2->CreateChannel(psk, res2);

    Cancel cancelObj;
    co_await Omni::Fiber::Yield();
    boost::asio::steady_timer waitTimer(io);
    waitTimer.expires_after(std::chrono::milliseconds(20));
    co_await waitTimer.async_wait(Omni::Fiber::AsioUseFiber);
    co_await Omni::Fiber::Yield();

    Packet p1;
    std::string msg1 = "Init Migration!";
    p1._Offset = 2;
    std::copy(msg1.begin(), msg1.end(), p1._Data.begin() + p1._Offset);
    p1._Length = msg1.size();

    auto initialWriter = current.Spawn("writer", [&]() -> Omni::Fiber::Coroutine<void> {
      auto writeErr = co_await ch2->Write(p1, cancelObj);
      EXPECT_FALSE(writeErr);
      co_return;
    });

    Packet rxP;
    auto readErr = co_await ch1->Read(rxP, cancelObj);
    EXPECT_FALSE(readErr);
    co_await current.Join(initialWriter);

    auto dev2New = std::make_shared<UdpDynMux>(io, udp::endpoint(boost::asio::ip::address_v6::loopback(), 0));
    auto err3 = co_await dev2New->Start();
    EXPECT_FALSE(err3);

    auto ch2New = co_await dev2New->CreateChannel(psk, res2);

    co_await Omni::Fiber::Yield();
    boost::asio::steady_timer waitTimer2(io);
    waitTimer2.expires_after(std::chrono::milliseconds(20));
    co_await waitTimer2.async_wait(Omni::Fiber::AsioUseFiber);
    co_await Omni::Fiber::Yield();

    Packet p2;
    std::string msg2 = "Migrated Packet!";
    p2._Offset = 2;
    std::copy(msg2.begin(), msg2.end(), p2._Data.begin() + p2._Offset);
    p2._Length = msg2.size();

    bool migrateReadPassed = false;
    auto readFiber = current.Spawn("mig_reader", [&]() -> Omni::Fiber::Coroutine<void> {
      Packet rxP2;
      auto readErr2 = co_await ch1->Read(rxP2, cancelObj);
      EXPECT_FALSE(readErr2);
      std::string rxMsg2(rxP2._Data.begin() + rxP2._Offset, rxP2._Data.begin() + rxP2._Offset + rxP2._Length);
      EXPECT_EQ(rxMsg2, msg2);
      migrateReadPassed = true;
      co_return;
    });

    auto migrateWriter = current.Spawn("mig_writer", [&]() -> Omni::Fiber::Coroutine<void> {
      auto writeErr = co_await ch2New->Write(p2, cancelObj);
      EXPECT_FALSE(writeErr);
      co_return;
    });

    co_await current.Join(readFiber);
    co_await current.Join(migrateWriter);
    EXPECT_TRUE(migrateReadPassed);

    co_await dev1->Stop();
    co_await dev2->Stop();
    co_await dev2New->Stop();

    co_await current.WaitAll();
    testPassed = true;
    co_return;
  });

  RunEventLoop(io);
  EXPECT_TRUE(testPassed);
}

TEST(UdpDynMuxTest, ReadCancellation) {
  boost::asio::io_context io;
  Omni::Fiber::AsioExecutor executor(io);
  Omni::Fiber::Manager manager(executor);

  auto server = std::make_shared<UdpDynMux>(io, udp::endpoint(boost::asio::ip::address_v6::loopback(), 0));
  bool testPassed = false;

  manager.SpawnRoot("root", [&]() -> Omni::Fiber::Coroutine<void> {
    Omni::Fiber::Fiber& current = co_await Omni::Fiber::GetCurrentFiber();

    auto err = co_await server->Start();
    EXPECT_FALSE(err);

    UdpDynMux::PskType psk = {5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5};
    auto channel = co_await server->CreateChannel(psk);
    EXPECT_NE(channel, nullptr);

    Cancel cancelObj;
    bool readCompleted = false;
    ErrorCode readErrResult;

    auto readFiber = current.Spawn("reader", [&]() -> Omni::Fiber::Coroutine<void> {
      Packet receivePacket;
      readErrResult = co_await channel->Read(receivePacket, cancelObj);
      readCompleted = true;
      co_return;
    });

    auto interrupterFiber = current.Spawn("interrupter", [&]() -> Omni::Fiber::Coroutine<void> {
      cancelObj.Trigger();
      co_return;
    });

    co_await current.Join(readFiber);
    co_await current.Join(interrupterFiber);

    EXPECT_TRUE(readCompleted);
    EXPECT_EQ(readErrResult, ErrorCode(AppErrorCategory::kOperationAborted, kAppError));

    auto stopErr = co_await server->Stop();
    EXPECT_FALSE(stopErr);

    co_await current.WaitAll();
    testPassed = true;
    co_return;
  });

  RunEventLoop(io);
  EXPECT_TRUE(testPassed);
}

TEST(UdpDynMuxTest, WriteCancellation) {
  boost::asio::io_context io;
  Omni::Fiber::AsioExecutor executor(io);
  Omni::Fiber::Manager manager(executor);

  auto server = std::make_shared<UdpDynMux>(io, udp::endpoint(boost::asio::ip::address_v6::loopback(), 0));
  bool testPassed = false;

  manager.SpawnRoot("root", [&]() -> Omni::Fiber::Coroutine<void> {
    Omni::Fiber::Fiber& current = co_await Omni::Fiber::GetCurrentFiber();

    auto err = co_await server->Start();
    EXPECT_FALSE(err);

    UdpDynMux::PskType psk = {6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6};
    auto channel = co_await server->CreateChannel(psk);
    EXPECT_NE(channel, nullptr);

    Cancel cancelObj;
    cancelObj.Trigger();

    Packet sendPacket;
    std::string testMsg = "Cancel dynamic write";
    sendPacket._Offset = 2;
    std::copy(testMsg.begin(), testMsg.end(), sendPacket._Data.begin() + sendPacket._Offset);
    sendPacket._Length = testMsg.size();

    auto writeErr = co_await channel->Write(sendPacket, cancelObj);
    EXPECT_EQ(writeErr, ErrorCode(AppErrorCategory::kOperationAborted, kAppError));

    auto stopErr = co_await server->Stop();
    EXPECT_FALSE(stopErr);

    co_await current.WaitAll();
    testPassed = true;
    co_return;
  });

  RunEventLoop(io);
  EXPECT_TRUE(testPassed);
}

TEST(UdpDynMuxTest, InvalidChannelAndRenegotiation) {
  boost::asio::io_context io;
  Omni::Fiber::AsioExecutor executor(io);
  Omni::Fiber::Manager manager(executor);

  auto dev1 = std::make_shared<UdpDynMux>(io, udp::endpoint(boost::asio::ip::address_v6::loopback(), 0));
  auto dev2 = std::make_shared<UdpDynMux>(io, udp::endpoint(boost::asio::ip::address_v6::loopback(), 0));

  bool testPassed = false;

  manager.SpawnRoot("root", [&]() -> Omni::Fiber::Coroutine<void> {
    Omni::Fiber::Fiber& current = co_await Omni::Fiber::GetCurrentFiber();

    auto err1 = co_await dev1->Start();
    EXPECT_FALSE(err1);
    auto err2 = co_await dev2->Start();
    EXPECT_FALSE(err2);

    UdpDynMux::PskType psk = {8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8};

    auto ch1 = co_await dev1->CreateChannel(psk);
    EXPECT_NE(ch1, nullptr);

    auto resolver = std::make_shared<ResolverStaticEndpoint>(dev1->LocalEndpoint());
    auto ch2 = co_await dev2->CreateChannel(psk, resolver);
    EXPECT_NE(ch2, nullptr);

    Cancel cancelObj;
    co_await Omni::Fiber::Yield();
    boost::asio::steady_timer waitTimer(io);
    waitTimer.expires_after(std::chrono::milliseconds(20));
    co_await waitTimer.async_wait(Omni::Fiber::AsioUseFiber);
    co_await Omni::Fiber::Yield();

    Packet p1;
    std::string msg1 = "Hello Symmetric Mux!";
    p1._Offset = 2;
    std::copy(msg1.begin(), msg1.end(), p1._Data.begin() + p1._Offset);
    p1._Length = msg1.size();
    auto writeFiber = current.Spawn("writer", [&]() -> Omni::Fiber::Coroutine<void> {
      auto writeErr = co_await ch2->Write(p1, cancelObj);
      EXPECT_FALSE(writeErr);
      co_return;
    });

    Packet rxP;
    auto readErr = co_await ch1->Read(rxP, cancelObj);
    EXPECT_FALSE(readErr);
    co_await current.Join(writeFiber);

    auto dev1Port = dev1->LocalEndpoint().port();
    co_await dev1->Stop();

    auto dev1New = std::make_shared<UdpDynMux>(io, udp::endpoint(boost::asio::ip::address_v6::loopback(), dev1Port));
    auto err3 = co_await dev1New->Start();
    EXPECT_FALSE(err3);

    auto ch1New = co_await dev1New->CreateChannel(psk);
    EXPECT_NE(ch1New, nullptr);

    Packet p_dummy;
    p_dummy._Offset = 2;
    p_dummy._Length = 0;
    co_await ch2->Write(p_dummy, cancelObj);

    co_await Omni::Fiber::Yield();
    boost::asio::steady_timer waitTimer2(io);
    waitTimer2.expires_after(std::chrono::milliseconds(200));
    co_await waitTimer2.async_wait(Omni::Fiber::AsioUseFiber);
    co_await Omni::Fiber::Yield();

    Packet p2;
    std::string msg2 = "Renegotiated Data!";
    p2._Offset = 2;
    std::copy(msg2.begin(), msg2.end(), p2._Data.begin() + p2._Offset);
    p2._Length = msg2.size();
    Cancel cancelObj2;

    auto renegWriter = current.Spawn("reneg_writer", [&]() -> Omni::Fiber::Coroutine<void> {
      auto writeErr2 = co_await ch2->Write(p2, cancelObj2);
      EXPECT_FALSE(writeErr2);
      co_return;
    });

    auto renegReader = current.Spawn("reneg_reader", [&]() -> Omni::Fiber::Coroutine<void> {
      Packet rxP2;
      auto readErr2 = co_await ch1New->Read(rxP2, cancelObj2);
      EXPECT_FALSE(readErr2);
      std::string rxMsg(rxP2._Data.begin() + rxP2._Offset, rxP2._Data.begin() + rxP2._Offset + rxP2._Length);
      EXPECT_EQ(rxMsg, msg2);
    });

    co_await Omni::Fiber::Yield();
    boost::asio::steady_timer waitTimer3(io);
    waitTimer3.expires_after(std::chrono::milliseconds(20));
    co_await waitTimer3.async_wait(Omni::Fiber::AsioUseFiber);
    cancelObj2.Trigger();
    co_await Omni::Fiber::Yield();

    co_await current.Join(renegReader);
    co_await current.Join(renegWriter);

    co_await dev1New->Stop();
    co_await dev2->Stop();

    co_await current.WaitAll();
    testPassed = true;
    co_return;
  });

  RunEventLoop(io);
  EXPECT_TRUE(testPassed);
}

TEST(UdpDynMuxTest, NegotiatingDoesNotPrematurelyRunOnRepeatedZeroInitiate) {
  boost::asio::io_context io;
  Omni::Fiber::AsioExecutor executor(io);
  Omni::Fiber::Manager manager(executor);

  auto dev1 = std::make_shared<UdpDynMux>(io, udp::endpoint(boost::asio::ip::address_v6::loopback(), 0));
  bool testPassed = false;

  manager.SpawnRoot("root", [&]() -> Omni::Fiber::Coroutine<void> {
    Omni::Fiber::Fiber& current = co_await Omni::Fiber::GetCurrentFiber();
    auto err1 = co_await dev1->Start();
    EXPECT_FALSE(err1);

    UdpDynMux::PskType psk = {9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 1, 2, 3, 4, 5, 6};
    auto ch1 = co_await dev1->CreateChannel(psk);
    EXPECT_NE(ch1, nullptr);

    udp::socket peerSock(io, udp::endpoint(boost::asio::ip::address_v6::loopback(), 0));
    constexpr uint16_t kPeerRx = 12345;
    std::array<uint8_t, UdpDynMuxProto::Initiate::kSize> txBuf{};
    UdpDynMuxProto::Initiate{psk, kPeerRx, 0}.Serialize(txBuf);

    // 1st zero-PeerRxId initiate
    co_await peerSock.async_send_to(boost::asio::buffer(txBuf), dev1->LocalEndpoint(), Omni::Fiber::AsioUseFiber);
    std::array<uint8_t, 256> rxBuf{};
    udp::endpoint sender;
    auto [rxEc1, n1] = co_await peerSock.async_receive_from(boost::asio::buffer(rxBuf), sender, Omni::Fiber::AsioUseFiber);
    auto reply1 = UdpDynMuxProto::Initiate::Deserialize(std::span<const uint8_t>(rxBuf.data(), n1));
    EXPECT_TRUE(reply1.has_value());
    EXPECT_EQ(reply1->PeerRxId, kPeerRx);
    uint16_t dev1Rx = reply1->RxId;
    EXPECT_NE(dev1Rx, 0);

    // 2nd zero-PeerRxId initiate (simulating lost reply1 + retransmit): dev1 must NOT enter kRunning yet
    co_await peerSock.async_send_to(boost::asio::buffer(txBuf), dev1->LocalEndpoint(), Omni::Fiber::AsioUseFiber);
    auto [rxEc2, n2] = co_await peerSock.async_receive_from(boost::asio::buffer(rxBuf), sender, Omni::Fiber::AsioUseFiber);
    auto reply2 = UdpDynMuxProto::Initiate::Deserialize(std::span<const uint8_t>(rxBuf.data(), n2));
    EXPECT_TRUE(reply2.has_value());
    EXPECT_EQ(reply2->PeerRxId, kPeerRx);

    Cancel cancelObj;
    Packet blockedPkt;
    std::string msg = "Hello!";
    blockedPkt._Offset = 2;
    std::copy(msg.begin(), msg.end(), blockedPkt._Data.begin() + blockedPkt._Offset);
    blockedPkt._Length = msg.size();
    auto preWriteErr = co_await ch1->Write(blockedPkt, cancelObj);
    EXPECT_TRUE(static_cast<bool>(preWriteErr));

    // Complete handshake by echoing dev1Rx
    UdpDynMuxProto::Initiate{psk, kPeerRx, dev1Rx}.Serialize(txBuf);
    co_await peerSock.async_send_to(boost::asio::buffer(txBuf), dev1->LocalEndpoint(), Omni::Fiber::AsioUseFiber);
    co_await Omni::Fiber::Yield();
    boost::asio::steady_timer t(io);
    t.expires_after(std::chrono::milliseconds(15));
    co_await t.async_wait(Omni::Fiber::AsioUseFiber);

    Packet okPkt;
    okPkt._Offset = 2;
    std::copy(msg.begin(), msg.end(), okPkt._Data.begin() + okPkt._Offset);
    okPkt._Length = msg.size();
    auto okWriteErr = co_await ch1->Write(okPkt, cancelObj);
    EXPECT_FALSE(okWriteErr);

    auto [rxEcd, dn] = co_await peerSock.async_receive_from(boost::asio::buffer(rxBuf), sender, Omni::Fiber::AsioUseFiber);
    EXPECT_EQ(dn, 2 + msg.size());
    EXPECT_EQ(UdpDynMuxProto::ReadUint16Be(rxBuf.data()), kPeerRx);

    peerSock.close();
    co_await dev1->Stop();
    co_await current.WaitAll();
    testPassed = true;
    co_return;
  });

  RunEventLoop(io);
  EXPECT_TRUE(testPassed);
}

TEST(UdpDynMuxTest, LateZeroPeerRxInitiateDoesNotDeadlock) {
  boost::asio::io_context io;
  Omni::Fiber::AsioExecutor executor(io);
  Omni::Fiber::Manager manager(executor);

  bool testPassed = false;

  manager.SpawnRoot("root", [&]() -> Omni::Fiber::Coroutine<void> {
    Omni::Fiber::Fiber& current = co_await Omni::Fiber::GetCurrentFiber();
    udp::socket rawPeer(io, udp::endpoint(boost::asio::ip::address_v6::loopback(), 0));
    auto resolver = std::make_shared<ResolverStaticEndpoint>(rawPeer.local_endpoint());

    auto dev2 = std::make_shared<UdpDynMux>(io, udp::endpoint(boost::asio::ip::address_v6::loopback(), 0));
    auto err2 = co_await dev2->Start();
    EXPECT_FALSE(err2);

    UdpDynMux::PskType psk = {7, 7, 7, 7, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    auto ch2 = co_await dev2->CreateChannel(psk, resolver);
    EXPECT_NE(ch2, nullptr);

    std::array<uint8_t, 256> rxBuf{};
    udp::endpoint sender;
    auto [rawEc1, n1] = co_await rawPeer.async_receive_from(boost::asio::buffer(rxBuf), sender, Omni::Fiber::AsioUseFiber);
    auto init1 = UdpDynMuxProto::Initiate::Deserialize(std::span<const uint8_t>(rxBuf.data(), n1));
    EXPECT_TRUE(init1.has_value());
    EXPECT_EQ(init1->PeerRxId, 0);
    uint16_t dev2Rx = init1->RxId;

    // Peer replies with matched dev2Rx -> dev2 transitions to kRunning and replies INITIATE(dev2Rx, kRawPeerRx)
    constexpr uint16_t kRawPeerRx = 0x4321;
    std::array<uint8_t, UdpDynMuxProto::Initiate::kSize> txBuf{};
    UdpDynMuxProto::Initiate{psk, kRawPeerRx, dev2Rx}.Serialize(txBuf);
    co_await rawPeer.async_send_to(boost::asio::buffer(txBuf), dev2->LocalEndpoint(), Omni::Fiber::AsioUseFiber);
    auto [ackEc, nAck] = co_await rawPeer.async_receive_from(boost::asio::buffer(rxBuf), sender, Omni::Fiber::AsioUseFiber);
    auto ack = UdpDynMuxProto::Initiate::Deserialize(std::span<const uint8_t>(rxBuf.data(), nAck));
    EXPECT_TRUE(ack.has_value());
    EXPECT_EQ(ack->RxId, dev2Rx);
    EXPECT_EQ(ack->PeerRxId, kRawPeerRx);

    // Delayed stale PeerRxId=0 INITIATE arrives while dev2 is kRunning
    UdpDynMuxProto::Initiate{psk, kRawPeerRx, 0}.Serialize(txBuf);
    co_await rawPeer.async_send_to(boost::asio::buffer(txBuf), dev2->LocalEndpoint(), Omni::Fiber::AsioUseFiber);

    // dev2 MUST reply with dev2's view of PeerRxId AND remain kRunning
    auto [rawEc2, n2] = co_await rawPeer.async_receive_from(boost::asio::buffer(rxBuf), sender, Omni::Fiber::AsioUseFiber);
    auto reply = UdpDynMuxProto::Initiate::Deserialize(std::span<const uint8_t>(rxBuf.data(), n2));
    EXPECT_TRUE(reply.has_value());
    EXPECT_EQ(reply->RxId, dev2Rx);
    EXPECT_EQ(reply->PeerRxId, kRawPeerRx);

    Cancel cancelObj;
    Packet p;
    std::string payload = "StillRunning!";
    p._Offset = 2;
    std::copy(payload.begin(), payload.end(), p._Data.begin() + p._Offset);
    p._Length = payload.size();
    auto writeErr = co_await ch2->Write(p, cancelObj);
    EXPECT_FALSE(writeErr);

    auto [rawEcd, dn] = co_await rawPeer.async_receive_from(boost::asio::buffer(rxBuf), sender, Omni::Fiber::AsioUseFiber);
    EXPECT_EQ(dn, 2 + payload.size());
    EXPECT_EQ(UdpDynMuxProto::ReadUint16Be(rxBuf.data()), kRawPeerRx);

    rawPeer.close();
    co_await dev2->Stop();
    co_await current.WaitAll();
    testPassed = true;
    co_return;
  });

  RunEventLoop(io);
  EXPECT_TRUE(testPassed);
}
