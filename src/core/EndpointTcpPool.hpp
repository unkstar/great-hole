#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include <boost/asio.hpp>

#include "Cancel.hpp"
#include "Coroutine.hpp"
#include "Endpoint.hpp"
#include "EndpointTcpPoolProtocol.hpp"
#include "ErrorCode.hpp"
#include "Event.hpp"
#include "Packet.hpp"
#include "Resolver.hpp"
#include "ServiceBase.hpp"

namespace gh {

class TcpPool : public ServiceBase, public ResolveFor {
public:
  class Channel;
  struct ConnSlot;

  explicit TcpPool(boost::asio::io_context& io, TcpPoolConfig cfg = {});
  explicit TcpPool(boost::asio::io_context& io, boost::asio::ip::tcp::endpoint bind, TcpPoolConfig cfg = {});
  ~TcpPool() override;

  TcpPool(const TcpPool&) = delete;
  TcpPool& operator=(const TcpPool&) = delete;

  ResolveFor& GetResolveFor() { return *this; }
  boost::asio::any_io_executor GetExecutor() override { return _Io.get_executor(); }
  std::string GetService() override { return "great_hole_tcp_pool"; }
  Protocol GetProtocol() override { return Protocol::Tcp; }

  boost::asio::ip::tcp::endpoint LocalEndpoint() const;
  const TcpPoolConfig& GetConfig() const noexcept { return _Cfg; }
  boost::asio::io_context& IoContext() noexcept { return _Io; }

  Omni::Fiber::Coroutine<std::shared_ptr<Channel>> CreateChannel(std::vector<uint8_t> psk,
                                                                 TcpPoolChannelConfig chCfg = {});
  Omni::Fiber::Coroutine<std::shared_ptr<Channel>> CreateChannel(std::vector<uint8_t> psk,
                                                                 std::shared_ptr<ResolverEndpoint> resolver,
                                                                 TcpPoolChannelConfig chCfg = {});

  uint64_t AuthFailures() const noexcept { return _AuthFailures; }
  uint64_t TarpitActivations() const noexcept { return _TarpitActivations; }

protected:
  std::string GetName() const override;
  Omni::Fiber::Coroutine<ErrorCode> DoStart() override;
  Omni::Fiber::Coroutine<void> DoWork() override;
  Omni::Fiber::Coroutine<ErrorCode> DoGracefulStop() override;

private:
  struct ReplayEntry {
    std::array<uint8_t, TcpPoolProto::kHandshakeNonceSize> nonce{};
    uint64_t ts_sec = 0;
  };

  struct TarpitEntry {
    std::shared_ptr<boost::asio::ip::tcp::socket> sock;
    std::shared_ptr<Cancel> cancel;
  };

  bool CheckAndRecordNonce(const uint8_t nonce[TcpPoolProto::kHandshakeNonceSize], uint64_t now_sec);
  Omni::Fiber::Coroutine<void> AcceptLoop();
  Omni::Fiber::Coroutine<void> HandleAcceptedSocket(boost::asio::ip::tcp::socket sock);
  Omni::Fiber::Coroutine<void> RunTarpit(boost::asio::ip::tcp::socket sock);

  static void TuneTcpSocket(int fd, bool enable_bbr, int recv_buf, int send_buf);

  boost::asio::io_context& _Io;
  TcpPoolConfig _Cfg;
  bool _HasListener = false;
  boost::asio::ip::tcp::endpoint _BindEp;
  boost::asio::ip::tcp::acceptor _Acceptor;

  std::vector<std::shared_ptr<Channel>> _Channels;
  std::array<ReplayEntry, 512> _ReplayRing{};
  std::size_t _ReplayCursor = 0;
  std::deque<TarpitEntry> _Tarpits;
  std::deque<std::shared_ptr<Cancel>> _HandshakeCancels;

  uint64_t _AuthFailures = 0;
  uint64_t _TarpitActivations = 0;
  uint64_t _AcceptFiberSeq = 0;
  std::mt19937 _Rng;
};

class TcpPool::Channel : public Endpoint {
  friend class TcpPool;

public:
  Channel(TcpPool& parent, std::vector<uint8_t> psk, std::shared_ptr<ResolverEndpoint> resolver,
          TcpPoolChannelConfig cfg);
  ~Channel() override;

  Channel(const Channel&) = delete;
  Channel& operator=(const Channel&) = delete;

  Omni::Fiber::Coroutine<ErrorCode> Read(Packet& p, Cancel& c) override;
  ErrorCode TryRead(Packet& p) override;
  bool TryWriteSync(Packet& p, ErrorCode& ec) override;
  Omni::Fiber::Coroutine<ErrorCode> Write(Packet& p, Cancel& c) override;
  Omni::Fiber::Coroutine<ErrorCode> WriteBatch(std::vector<Packet>& pkts, Cancel& c) override;

  bool SupportsDirectRawRx() const noexcept override { return true; }
  void SetDirectRawRx(RawRxFn fn) override { _DirectRawRx = std::move(fn); }
  void ClearDirectRawRx() override { _DirectRawRx = nullptr; }

  TcpPoolStatsSnapshot GetStatsSnapshot() const noexcept;

protected:
  std::string GetName() const override;
  Omni::Fiber::Coroutine<ErrorCode> DoStart() override;
  Omni::Fiber::Coroutine<void> DoWork() override;
  Omni::Fiber::Coroutine<ErrorCode> DoGracefulStop() override;

private:
  void AttachServerSlot(std::shared_ptr<ConnSlot> slot);
  void CloseSlot(const std::shared_ptr<ConnSlot>& slot);
  bool EnqueuePacketInternal(std::span<const uint8_t> payload);
  void ScheduleSlotFlush(const std::shared_ptr<ConnSlot>& slot);
  void SealStagedToPending(ConnSlot& slot);
  void FlushSlotNow(const std::shared_ptr<ConnSlot>& slot);
  void EnqueueControlFrame(const std::shared_ptr<ConnSlot>& slot, TcpPoolProto::FrameType type,
                           std::span<const uint8_t> body = {});

  Omni::Fiber::Coroutine<std::optional<boost::asio::ip::tcp::endpoint>> ResolvePeerEndpoint(bool force_refresh);
  Omni::Fiber::Coroutine<void> ClientSlotLoop(std::size_t slot_idx);
  Omni::Fiber::Coroutine<void> SlotReadLoop(std::shared_ptr<ConnSlot> slot);
  Omni::Fiber::Coroutine<void> SlotDrainWriteLoop(std::shared_ptr<ConnSlot> slot);
  Omni::Fiber::Coroutine<void> MaintenanceLoop();

  void DeliverRxPacket(uint8_t* data, std::size_t len);

  TcpPool& _Parent;
  std::vector<uint8_t> _Psk;
  std::shared_ptr<ResolverEndpoint> _PeerResolver;
  TcpPoolChannelConfig _Cfg;

  std::optional<boost::asio::ip::tcp::endpoint> _CachedPeerEp;
  uint64_t _CachedPeerMs = 0;
  std::shared_ptr<Omni::Fiber::Event<>> _ResolvingWaiter;

  std::vector<std::shared_ptr<ConnSlot>> _Slots;
  std::size_t _RrCursor = 0;

  std::deque<Packet> _RxQueue;
  std::shared_ptr<Omni::Fiber::Event<>> _RxWaiter;
  RawRxFn _DirectRawRx;

  Omni::Fiber::Fiber* _WorkFiber = nullptr;
  std::vector<std::shared_ptr<Omni::Fiber::Fiber>> _DynamicFibers;
  uint64_t _FiberSeq = 0;

  // Counters
  uint64_t _TxPackets = 0;
  uint64_t _RxPackets = 0;
  uint64_t _TxBytes = 0;
  uint64_t _RxBytes = 0;
  uint64_t _TxRecords = 0;
  uint64_t _RxRecords = 0;
  uint64_t _AqmDropsTcp = 0;
  uint64_t _AqmDropsUdp = 0;
  uint64_t _Reconnects = 0;
};

} // namespace gh
