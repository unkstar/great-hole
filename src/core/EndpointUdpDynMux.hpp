#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <sys/socket.h>

#include <boost/asio.hpp>

#include "Coroutine.hpp"
#include "Endpoint.hpp"
#include "EndpointUdpDynMuxProtocol.hpp"
#include "ErrorCode.hpp"
#include "Packet.hpp"
#include "Pipe.hpp"
#include "RemoteCall.hpp"
#include "Resolver.hpp"
#include "ServiceBase.hpp"

namespace gh {

class FecStats;

class UdpDynMux : public ServiceBase, public ResolveFor {
public:
  using PskType = UdpDynMuxProto::PskType;

  class Channel;

  explicit UdpDynMux(boost::asio::io_context& ioContext);
  explicit UdpDynMux(boost::asio::io_context& ioContext, boost::asio::ip::udp::endpoint bind);
  ~UdpDynMux() override;

  UdpDynMux(const UdpDynMux&) = delete;
  UdpDynMux& operator=(const UdpDynMux&) = delete;
  UdpDynMux(UdpDynMux&&) = delete;
  UdpDynMux& operator=(UdpDynMux&&) = delete;

  ResolveFor& GetResolveFor() { return *this; }
  boost::asio::any_io_executor GetExecutor() override { return _Socket.get_executor(); }
  std::string GetService() override { return "great_hole_udp_dyn_mux"; }
  Protocol GetProtocol() override { return Protocol::Udp; }

  Omni::Fiber::Coroutine<std::shared_ptr<Channel>> CreateChannel(const UdpDynMux::PskType& psk);
  Omni::Fiber::Coroutine<std::shared_ptr<Channel>> CreateChannel(const UdpDynMux::PskType& psk,
                                                                 std::shared_ptr<ResolverEndpoint> resolver);
  Omni::Fiber::Coroutine<void> RemoveChannel(const UdpDynMux::PskType& psk);
  Omni::Fiber::Coroutine<ErrorCode> WriteTo(boost::asio::ip::udp::endpoint peer, Packet& p, Cancel& c);
  boost::asio::ip::udp::endpoint LocalEndpoint() const { return _Socket.local_endpoint(); }
  int NativeFd() const noexcept { return _RawFd; }

protected:
  std::string GetName() const override;
  Omni::Fiber::Coroutine<ErrorCode> DoStart() override;
  Omni::Fiber::Coroutine<void> DoWork() override;
  Omni::Fiber::Coroutine<ErrorCode> DoGracefulStop() override;

private:
  Omni::Fiber::Coroutine<void> ReadLoop();

  bool CheckRateLimit(const boost::asio::ip::udp::endpoint& peer);
  uint16_t AllocateUniqueRxId();

  Omni::Fiber::Coroutine<void> SendControlInitiate(const boost::asio::ip::udp::endpoint& peer,
                                                   const UdpDynMux::PskType& psk, uint16_t rxId, uint16_t peerRxId);
  Omni::Fiber::Coroutine<void> SendControlKeepalive(const boost::asio::ip::udp::endpoint& peer,
                                                    const UdpDynMux::PskType& psk);
  Omni::Fiber::Coroutine<void> SendControlKeepaliveAck(const boost::asio::ip::udp::endpoint& peer,
                                                       const UdpDynMux::PskType& psk);
  Omni::Fiber::Coroutine<void> SendControlInvalidPsk(const boost::asio::ip::udp::endpoint& peer,
                                                     const UdpDynMux::PskType& psk);
  Omni::Fiber::Coroutine<void> SendControlInvalidChannel(const boost::asio::ip::udp::endpoint& peer,
                                                         uint16_t channelId);

  boost::asio::ip::udp::socket _Socket;
  int _RawFd = -1;
  boost::asio::ip::udp::endpoint _Local;
  std::map<UdpDynMux::PskType, std::shared_ptr<Channel>> _Channels;
  std::map<uint16_t, std::shared_ptr<Channel>> _RxIdToChannel;
  Omni::Fiber::RemoteCall _ChannelRpc;

  // Rate limiting timestamps for control errors based on peer address
  std::map<boost::asio::ip::udp::endpoint, std::chrono::steady_clock::time_point> _LastErrorSent;

  std::mt19937 _Prng;
};

class UdpDynMux::Channel : public Endpoint {
  friend class UdpDynMux;

public:
  enum class State { kNegotiating, kRunning, kStopping };

  explicit Channel(UdpDynMux& parent, const UdpDynMux::PskType& psk, uint16_t rxId,
                   std::shared_ptr<ResolverEndpoint> resolver = nullptr);
  ~Channel() override;

  Channel(const Channel&) = delete;
  Channel& operator=(const Channel&) = delete;
  Channel(Channel&&) = delete;
  Channel& operator=(Channel&&) = delete;

  Omni::Fiber::Coroutine<ErrorCode> Read(Packet& p, Cancel& c) override;
  bool TryWriteSync(Packet& p, ErrorCode& ec) override;
  Omni::Fiber::Coroutine<ErrorCode> Write(Packet& p, Cancel& c) override;
  Omni::Fiber::Coroutine<ErrorCode> WriteBatch(std::vector<Packet>& pkts, Cancel& c) override;

  // 统计系统注入 (可空, 由 lua stats 配置后调用)
  struct FastTxTarget {
    bool running = false;
    uint16_t remote_rx_id = 0;
    struct sockaddr_storage addr {};
    socklen_t addr_len = 0;
  };

  using RawRxFn = std::function<bool(uint8_t*, std::size_t)>;

  int UdpNativeFd() const noexcept { return _Parent.NativeFd(); }
  bool ReadFastTxTarget(FastTxTarget& out) const noexcept;
  bool SupportsDirectRawRx() const noexcept override { return true; }
  void SetDirectRawRx(RawRxFn fn) override { _DirectRawRx = std::move(fn); }
  void ClearDirectRawRx() override { _DirectRawRx = nullptr; }
  bool HasDirectRawRx() const noexcept { return static_cast<bool>(_DirectRawRx); }

  void SetStats(FecStats* stats) { _Stats = stats; }

protected:
  std::string GetName() const override;
  Omni::Fiber::Coroutine<ErrorCode> DoStart() override;
  Omni::Fiber::Coroutine<void> DoWork() override;
  Omni::Fiber::Coroutine<ErrorCode> DoGracefulStop() override;

private:
  UdpDynMux& _Parent;
  const UdpDynMux::PskType _Psk;
  const uint16_t _LocalRxId = 0;
  uint16_t _RemoteRxId = 0;
  std::shared_ptr<ResolverEndpoint> _PeerResolver;
  FecStats* _Stats = nullptr;

  State _State = State::kNegotiating;
  std::optional<boost::asio::ip::udp::endpoint> _Peer;
  std::chrono::steady_clock::time_point _LastSeen;
  std::chrono::steady_clock::time_point _NextKeepaliveTime;
  Omni::Fiber::Pipe<Packet> _DataPacket;
  Omni::Fiber::Pipe<std::tuple<boost::asio::ip::udp::endpoint, Packet>> _ControlPacket;
  RawRxFn _DirectRawRx;
  mutable std::atomic<uint32_t> _FastTxSeq{0};
  FastTxTarget _FastTxTarget;

  void UpdateFastTxTarget() noexcept;
  Omni::Fiber::Coroutine<State> DoWorkNegotiating();
  Omni::Fiber::Coroutine<State> DoWorkRunning();
  Omni::Fiber::Coroutine<UdpDynMux::Channel::State> HandleControlPacket(boost::asio::ip::udp::endpoint, Packet&);
};

} // namespace gh
