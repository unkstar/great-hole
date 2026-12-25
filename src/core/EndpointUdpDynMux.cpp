#include "EndpointUdpDynMux.hpp"

#include "FecStats.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <expected>
#include <format>
#include <map>
#include <memory>
#include <random>
#include <ranges>
#include <utility>

#include <array>
#include <cerrno>
#include <netinet/in.h>

#include <boost/asio/buffer.hpp>
#include <boost/lexical_cast.hpp>
#include <boost/log/trivial.hpp>

#include "Asio.hpp"
#include "BackoffTimer.hpp"
#include "Cancel.hpp"
#include "Coroutine.hpp"
#include "ErrorCode.hpp"
#include "GetCurrentFiber.hpp"
#include "Select.hpp"
#include "ServiceBase.hpp"

namespace gh {

// ==================== UdpDynMux::Channel ====================

UdpDynMux::Channel::Channel(UdpDynMux& parent, const UdpDynMux::PskType& psk, uint16_t rxId,
                            std::shared_ptr<ResolverEndpoint> resolver)
    : _Parent(parent), _Psk(psk), _LocalRxId(rxId), _PeerResolver(resolver) {}

UdpDynMux::Channel::~Channel() {}

std::string UdpDynMux::Channel::GetName() const {
  return std::format("UdpDynMuxChannel:{}:[psk_hash:{:02x}]", _Parent.GetName(), _Psk[0]);
}

Omni::Fiber::Coroutine<ErrorCode> UdpDynMux::Channel::DoStart() { co_return ErrorCode{}; }

void UdpDynMux::Channel::UpdateFastTxTarget() noexcept {
  uint32_t seq = _FastTxSeq.load(std::memory_order_relaxed);
  _FastTxSeq.store(seq + 1, std::memory_order_release);
  if (_State == State::kRunning && _Peer.has_value() && _RemoteRxId != 0) {
    _FastTxTarget.running = true;
    _FastTxTarget.remote_rx_id = _RemoteRxId;
    if (_Peer->address().is_v4()) {
      auto v6 = boost::asio::ip::make_address_v6(boost::asio::ip::v4_mapped, _Peer->address().to_v4());
      boost::asio::ip::udp::endpoint ep6(v6, _Peer->port());
      std::memcpy(&_FastTxTarget.addr, ep6.data(), ep6.size());
      _FastTxTarget.addr_len = static_cast<socklen_t>(ep6.size());
    } else {
      std::memcpy(&_FastTxTarget.addr, _Peer->data(), _Peer->size());
      _FastTxTarget.addr_len = static_cast<socklen_t>(_Peer->size());
    }
  } else {
    _FastTxTarget.running = false;
    _FastTxTarget.remote_rx_id = 0;
    _FastTxTarget.addr_len = 0;
  }
  _FastTxSeq.store(seq + 2, std::memory_order_release);
}

bool UdpDynMux::Channel::ReadFastTxTarget(FastTxTarget& out) const noexcept {
  for (;;) {
    uint32_t s1 = _FastTxSeq.load(std::memory_order_acquire);
    if (s1 & 1u) {
      continue;
    }
    out = _FastTxTarget;
    std::atomic_thread_fence(std::memory_order_acquire);
    uint32_t s2 = _FastTxSeq.load(std::memory_order_relaxed);
    if (s1 == s2) {
      return out.running;
    }
  }
}

Omni::Fiber::Coroutine<void> UdpDynMux::Channel::DoWork() {
  UpdateFastTxTarget();
  while (!_Service.value()._Stop.IsTriggered()) {
    switch (_State) {
    case State::kNegotiating: {
      _State = co_await DoWorkNegotiating();
      UpdateFastTxTarget();
      break;
    }
    case State::kRunning: {
      _State = co_await DoWorkRunning();
      UpdateFastTxTarget();
      break;
    }
    case State::kStopping: {
      UpdateFastTxTarget();
      co_return;
    }
    default: {
      assert(false && "should not reach here");
      co_return;
    }
    }
  }
  _State = State::kStopping;
  UpdateFastTxTarget();
}

Omni::Fiber::Coroutine<UdpDynMux::Channel::State> UdpDynMux::Channel::DoWorkNegotiating() {
  auto duration = BackoffTimerDuration(50, std::chrono::milliseconds(1000), std::chrono::milliseconds(2000),
                                       std::chrono::milliseconds(30000));
  bool skipNextSend = false;
  while (!_Service.value()._Stop.IsTriggered()) {
    if (_Peer.has_value()) {
      if (!skipNextSend) {
        BOOST_LOG_TRIVIAL(info) << GetName() << " negotiating sending initiate to " << *_Peer;
        // Announce PeerRxId=0 while still negotiating: an INITIATE carrying our cached
        // _RemoteRxId makes a kRunning peer see both ids matched and — per the
        // "reply only while converging" rule — stay silent, deadlocking us.
        co_await _Parent.SendControlInitiate(_Peer.value(), _Psk, _LocalRxId, 0);
      }
      skipNextSend = false;
      boost::asio::steady_timer timer(_Parent._Socket.get_executor());
      timer.expires_after(duration());
      auto [stopped, state, ec] = co_await Omni::Fiber::Select(
          Omni::Fiber::SelectPair(_Service.value()._Stop.GetFiberCancelEvent(),
                                  [&]() { return ErrorCode{AppErrorCategory::kOperationAborted, kAppError}; }),
          Omni::Fiber::SelectPair(_ControlPacket.GetConsumer(),
                                  [&](auto info) -> Omni::Fiber::Coroutine<UdpDynMux::Channel::State> {
                                    assert(info.has_value() && "Pipe should never ends");
                                    auto [peer, packet] = std::move(info.value());
                                    // FIXME: there are gcc bugs which causes packet object leaks
                                    co_return co_await HandleControlPacket(peer, packet);
                                  }),
          Omni::Fiber::SelectPair(timer.async_wait(boost::asio::bind_cancellation_slot(
                                      _Service.value()._Stop.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber)),
                                  Omni::Fiber::AsioApply([](auto ec) { return ec; })));
      if (state.has_value()) {
        if (state.value() != State::kNegotiating) {
          co_return state.value();
        }
        if (_Peer.has_value()) {
          skipNextSend = true;
        }
      }
    } else if (_PeerResolver) {
      // TODO: resolver need to be cancellable
      BOOST_LOG_TRIVIAL(info) << GetName() << " resolving peer";
      auto res = co_await _PeerResolver->Resolve();
      if (res.has_value()) {
        BOOST_LOG_TRIVIAL(info) << GetName() << " resolved peer endpoint: " << res.value();
        _Peer = res.value();
      } else {
        BOOST_LOG_TRIVIAL(warning) << GetName() << " peer resolution failed: " << res.error().message();
      }
    } else {
      BOOST_LOG_TRIVIAL(info) << GetName() << " negotiating waiting for peer endpoint initiate";
      auto [stopped, state] = co_await Omni::Fiber::Select(
          Omni::Fiber::SelectPair(_Service.value()._Stop.GetFiberCancelEvent(),
                                  [&]() { return ErrorCode{AppErrorCategory::kOperationAborted, kAppError}; }),
          Omni::Fiber::SelectPair(_ControlPacket.GetConsumer(),
                                  [&](auto info) -> Omni::Fiber::Coroutine<UdpDynMux::Channel::State> {
                                    assert(info.has_value() && "Pipe should never ends");
                                    auto [peer, packet] = std::move(info.value());
                                    // FIXME: there are gcc bugs which causes packet object leaks
                                    co_return co_await HandleControlPacket(peer, packet);
                                  }));
      if (state.has_value()) {
        if (state.value() != State::kNegotiating) {
          co_return state.value();
        }
        if (_Peer.has_value()) {
          skipNextSend = true;
        }
      }
    }
  }
  co_return State::kStopping;
}

Omni::Fiber::Coroutine<UdpDynMux::Channel::State> UdpDynMux::Channel::DoWorkRunning() {
  while (!_Service.value()._Stop.IsTriggered()) {
    auto now = std::chrono::steady_clock::now();
    if (now - _LastSeen > std::chrono::seconds(180)) {
      if (_Stats) { _Stats->MuxSessionTimeout(); _Stats->MuxStateChange(); }
BOOST_LOG_TRIVIAL(warning) << GetName() << " session timeout, resetting to negotiating";
      _Peer = std::nullopt;
      _RemoteRxId = 0;
      co_return State::kNegotiating;
    }

    if (now >= _NextKeepaliveTime) {
      co_await _Parent.SendControlKeepalive(_Peer.value(), _Psk);
      std::uniform_int_distribution<int> dist(30, 60);
      _NextKeepaliveTime = now + std::chrono::seconds(dist(_Parent._Prng));
    }

    boost::asio::steady_timer timer(_Parent._Socket.get_executor());
    timer.expires_at(_NextKeepaliveTime);

    auto [stopped, state, ec] = co_await Omni::Fiber::Select(
        Omni::Fiber::SelectPair(_Service.value()._Stop.GetFiberCancelEvent(),
                                [&]() { return ErrorCode{AppErrorCategory::kOperationAborted, kAppError}; }),
        Omni::Fiber::SelectPair(_ControlPacket.GetConsumer(),
                                [&](auto info) -> Omni::Fiber::Coroutine<UdpDynMux::Channel::State> {
                                  assert(info.has_value() && "Pipe should never ends");
                                  auto [peer, packet] = std::move(info.value());
                                  // FIXME: there are gcc bugs which causes packet object leaks
                                  co_return co_await HandleControlPacket(peer, packet);
                                }),
        Omni::Fiber::SelectPair(timer.async_wait(boost::asio::bind_cancellation_slot(
                                    _Service.value()._Stop.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber)),
                                Omni::Fiber::AsioApply([](auto ec) { return ec; })));
    if (state.has_value() && state.value() != State::kRunning) {
      co_return state.value();
    }
  }

  co_return State::kStopping;
}

Omni::Fiber::Coroutine<ErrorCode> UdpDynMux::Channel::DoGracefulStop() {
  _State = State::kStopping;
  UpdateFastTxTarget();
  _DirectRawRx = nullptr;
  co_await _PipielineUsageCounter.WaitAll();
  co_return ErrorCode{};
}

Omni::Fiber::Coroutine<ErrorCode> UdpDynMux::Channel::Read(Packet& p, Cancel& c) {
  auto [stopped, err] =
      co_await Omni::Fiber::Select(Omni::Fiber::SelectPair(c.GetFiberCancelEvent(), [] {}),
                                   Omni::Fiber::SelectPair(_DataPacket.GetConsumer(), [&](auto data) -> ErrorCode {
                                     if (data.has_value()) {
                                       _LastSeen = std::chrono::steady_clock::now();
                                       p = std::move(data.value());
                                       p.PopFront(2);
                                       return ErrorCode{};
                                     } else {
                                       p._Length = 0;
                                       return ErrorCode{AppErrorCategory::kEndOfStream, kAppError};
                                     }
                                   }));
  if (err.has_value()) {
    co_return err.value();
  }
  if (stopped) {
    co_return ErrorCode{AppErrorCategory::kOperationAborted, kAppError};
  }
  assert(false && "should not reach here");
  co_return ErrorCode{};
}

bool UdpDynMux::Channel::TryWriteSync(Packet& p, ErrorCode& ec) {
  if (ServiceBase::_State != ServiceBase::State::kRunning) {
    ec = ErrorCode{AppErrorCategory::kOperationAborted, kAppError};
    return true;
  }
  if (_State != State::kRunning) {
    ec = ErrorCode{AppErrorCategory::kInvalidPacketSession, kAppError};
    return true;
  }
  if (!_Peer.has_value() || _RemoteRxId == 0) {
    ec = ErrorCode{AppErrorCategory::kInvalidPacketSession, kAppError};
    return true;
  }
  if (p._Offset < 2) {
    ec = ErrorCode{AppErrorCategory::kInvalidPacketReserved, kAppError};
    return true;
  }
  p.PushFront(_RemoteRxId);
  boost::system::error_code raw_ec;
  _Parent._Socket.send_to(boost::asio::const_buffer(p), _Peer.value(), 0, raw_ec);
  if (!raw_ec) {
    ec = ErrorCode{};
    return true;
  }
  if (raw_ec == boost::asio::error::would_block || raw_ec == boost::asio::error::try_again) {
    p.PopFront(2);
    return false;
  }
  ec = raw_ec;
  return true;
}

Omni::Fiber::Coroutine<ErrorCode> UdpDynMux::Channel::Write(Packet& p, Cancel& c) {
  if (c.IsTriggered() || ServiceBase::_State != ServiceBase::State::kRunning) {
    co_return ErrorCode{AppErrorCategory::kOperationAborted, kAppError};
  }

  if (_State != State::kRunning) {
    co_return ErrorCode{AppErrorCategory::kInvalidPacketSession, kAppError};
  }

  if (!_Peer.has_value() || _RemoteRxId == 0) {
    co_return ErrorCode{AppErrorCategory::kInvalidPacketSession, kAppError};
  }

  if (p._Offset < 2) {
    co_return ErrorCode{AppErrorCategory::kInvalidPacketReserved, kAppError};
  }

  p.PushFront(_RemoteRxId);

  co_return co_await _Parent.WriteTo(_Peer.value(), p, c);
}
Omni::Fiber::Coroutine<ErrorCode> UdpDynMux::Channel::WriteBatch(std::vector<Packet>& pkts, Cancel& c) {
  if (c.IsTriggered() || ServiceBase::_State != ServiceBase::State::kRunning)
    co_return ErrorCode{AppErrorCategory::kOperationAborted, kAppError};
  if (_State != State::kRunning)
    co_return ErrorCode{AppErrorCategory::kInvalidPacketSession, kAppError};
  if (!_Peer.has_value() || _RemoteRxId == 0)
    co_return ErrorCode{AppErrorCategory::kInvalidPacketSession, kAppError};
  if (pkts.empty()) co_return ErrorCode{};
  // Send pacing: optional minimum inter-datagram gap in µs (0 = off).
  // Pacing flattens transient bursts (UDPspeeder -j spirit) that trigger
  // drops in intermediate devices. Costs one timer await per packet; keep
  // 0 unless burst loss is actually observed on the path.
  static constexpr uint32_t kSendPacingUs = 0;
  for (auto& p : pkts) {
    if (p._Offset < 2) continue;
    p.PushFront(_RemoteRxId);
    auto [err, n] = co_await _Parent._Socket.async_send_to(
        boost::asio::const_buffer(p), _Peer.value(),
        boost::asio::bind_cancellation_slot(c.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
    if (err) {
      if (err == boost::asio::error::operation_aborted)
        co_return ErrorCode{AppErrorCategory::kOperationAborted, kAppError};
      co_return ErrorCode(err.value(), system_category());
    }
    if (kSendPacingUs > 0) {
      boost::asio::steady_timer timer(_Parent._Socket.get_executor());
      timer.expires_after(std::chrono::microseconds(kSendPacingUs));
      co_await timer.async_wait(boost::asio::bind_cancellation_slot(
          c.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
    }
  }
  co_return ErrorCode{};
}

Omni::Fiber::Coroutine<UdpDynMux::Channel::State>
UdpDynMux::Channel::HandleControlPacket(boost::asio::ip::udp::endpoint peer, Packet& packet) {
  uint16_t channelId = UdpDynMuxProto::ReadUint16Be(packet._Data.data() + packet._Offset);
  UdpDynMuxProto::MsgType msgType(UdpDynMuxProto::MsgType(packet._Data[packet._Offset + 2]));
  auto now = std::chrono::steady_clock::now();

  if (msgType == static_cast<uint8_t>(UdpDynMuxProto::MsgType::kInitiate)) {
    if (auto init = UdpDynMuxProto::Initiate::Deserialize(packet.Data())) {
      bool myRxMatches = (init->PeerRxId == _LocalRxId);
      bool peerRxMatches = (init->RxId == _RemoteRxId && _Peer == peer);
      _LastSeen = now;
      if (!peerRxMatches) {
        if (_Stats) _Stats->MuxStateChange();
BOOST_LOG_TRIVIAL(info) << GetName() << " received initiate (tx mismatch) from " << peer;
        _RemoteRxId = init->RxId;
        _Peer = peer; // peer address is strictly updated only on receiving INITIATE
        UpdateFastTxTarget();
      } else {
        BOOST_LOG_TRIVIAL(info) << GetName() << " received initiate (tx matched) from " << peer;
      }

      // Reply only while still converging. PeerRxId propagation is one-way:
      // only the sender of an initiate carries its view of the peer's RxId, so
      // the side whose PeerRxId is stale must reply to converge. But replying
      // UNCONDITIONALLY (even once fully matched) feeds a self-sustaining
      // initiate ping-pong between the two sides — each reply triggers the
      // peer's reply forever (~34 pkt/s observed). Once both PeerRxIds match,
      // neither side needs to send; a later mismatch (peer restart) sets
      // peerRxMatches false and resumes replying.
      BOOST_LOG_TRIVIAL(info) << GetName() << " received initiate (my rx " << (myRxMatches ? "matched" : "mismatch") << ") from " << peer;
      if (!myRxMatches || !peerRxMatches) {
        co_await _Parent.SendControlInitiate(peer, init->Psk, _LocalRxId, _RemoteRxId);
      }
      co_return (myRxMatches || (_State == State::kRunning && peerRxMatches)) ? State::kRunning : State::kNegotiating;
    }
  } else if (msgType == static_cast<uint8_t>(UdpDynMuxProto::MsgType::kKeepalive)) {
    if (auto ping = UdpDynMuxProto::Keepalive::Deserialize(packet.Data())) {
      if (_Peer == peer) {
        _LastSeen = now;
        co_await _Parent.SendControlKeepaliveAck(peer, _Psk);
      } else {
        co_await _Parent.SendControlInvalidChannel(peer, _LocalRxId);
      }
    }
  } else if (msgType == static_cast<uint8_t>(UdpDynMuxProto::MsgType::kKeepaliveAck)) {
    if (auto ack = UdpDynMuxProto::KeepaliveAck::Deserialize(packet.Data())) {
      if (_Peer == peer) {
        _LastSeen = now;
      } else {
        co_await _Parent.SendControlInvalidChannel(peer, _LocalRxId);
      }
    }
  } else if (msgType == static_cast<uint8_t>(UdpDynMuxProto::MsgType::kInvalidChannel)) {
    if (auto err = UdpDynMuxProto::InvalidChannel::Deserialize(packet.Data())) {
      if (_Peer == peer) {
        // upon receiving INVALID_CHANNEL, if peer id and address matches, re kResolving, if not match silent drop
        if (_Stats) { _Stats->MuxInvalidChannel(); _Stats->MuxStateChange(); }
BOOST_LOG_TRIVIAL(warning) << GetName() << " received INVALID_CHANNEL, resetting state to negotiating";
        _Peer = std::nullopt;
        _RemoteRxId = 0;
        UpdateFastTxTarget();
        co_return State::kNegotiating;
      }
    }
  }
  co_return _State;
}

// ==================== UdpDynMux ====================

UdpDynMux::UdpDynMux(boost::asio::io_context& ioContext) : _Socket(ioContext), _Local(boost::asio::ip::udp::v6(), 0) {
  std::random_device rd;
  _Prng.seed(rd());
}

UdpDynMux::UdpDynMux(boost::asio::io_context& ioContext, boost::asio::ip::udp::endpoint bind)
    : _Socket(ioContext), _Local(bind) {
  std::random_device rd;
  _Prng.seed(rd());
}

UdpDynMux::~UdpDynMux() { assert(_Channels.empty()); }

std::string UdpDynMux::GetName() const { return "UdpDynMux:" + boost::lexical_cast<std::string>(_Local); }

Omni::Fiber::Coroutine<ErrorCode> UdpDynMux::DoStart() {
  try {
    _Socket.open(boost::asio::ip::udp::v6());
    _Socket.set_option(boost::asio::ip::v6_only(false));
    _Socket.bind(_Local);
    _Socket.non_blocking(true);
    _RawFd = _Socket.native_handle();
  _Socket.set_option(boost::asio::socket_base::send_buffer_size(4 * 1024 * 1024));
  _Socket.set_option(boost::asio::socket_base::receive_buffer_size(4 * 1024 * 1024));
    _Local = _Socket.local_endpoint();
    BOOST_LOG_TRIVIAL(info) << GetName() << " bound at " << _Local;
  } catch (const SystemError& e) {
    BOOST_LOG_TRIVIAL(info) << GetName() << " start failed: " << e.what();
    co_return e.code();
  }
  co_return ErrorCode{};
}

Omni::Fiber::Coroutine<void> UdpDynMux::DoWork() {
  auto& currentFiber = co_await Omni::Fiber::GetCurrentFiber();
  currentFiber.Spawn(GetName() + " ReadLoop", [this]() -> Omni::Fiber::Coroutine<void> {
    co_await ReadLoop();
    co_return;
  });

  bool stopped = false;
  while (!stopped) {
    co_await Omni::Fiber::Select(
        Omni::Fiber::SelectPair(_Service.value()._Stop.GetFiberCancelEvent(), [&]() { stopped = true; }),
        Omni::Fiber::SelectPair(_ChannelRpc.GetServiceAwaitor(), [](auto req) -> Omni::Fiber::Coroutine<void> {
          bool ok = co_await Omni::Fiber::RemoteCall::HandleRequest(std::move(req));
          assert(ok);
          co_return;
        }));
  }
}

Omni::Fiber::Coroutine<ErrorCode> UdpDynMux::DoGracefulStop() {
  for (auto& [psk, channel] : std::exchange(_Channels, {})) {
    co_await channel->Stop();
    co_await channel->WaitService();
  }
  _RxIdToChannel.clear();
  co_await (co_await Omni::Fiber::GetCurrentFiber()).WaitAll();
  _RawFd = -1;
  _Socket.close();
  co_return ErrorCode{};
}

Omni::Fiber::Coroutine<std::shared_ptr<UdpDynMux::Channel>> UdpDynMux::CreateChannel(const UdpDynMux::PskType& psk) {
  co_return co_await CreateChannel(psk, nullptr);
}

Omni::Fiber::Coroutine<std::shared_ptr<UdpDynMux::Channel>>
UdpDynMux::CreateChannel(const UdpDynMux::PskType& psk, std::shared_ptr<ResolverEndpoint> resolver) {
  co_return co_await _ChannelRpc.Call(
      [&udp = *this, psk, resolver](this auto self) -> Omni::Fiber::Coroutine<std::shared_ptr<Channel>> {
        auto channel = std::make_shared<Channel>(udp, psk, udp.AllocateUniqueRxId(), resolver);
        channel->_LastSeen = std::chrono::steady_clock::now();
        channel->_NextKeepaliveTime = std::chrono::steady_clock::now() + std::chrono::seconds(5);

        auto [it, inserted] = udp._Channels.try_emplace(psk, channel);
        assert(inserted);
        auto [it2, inserted2] = udp._RxIdToChannel.try_emplace(channel->_LocalRxId, channel);
        assert(inserted2);

        auto err = co_await channel->Start();
        if (err) {
          udp._RxIdToChannel.erase(channel->_LocalRxId);
          udp._Channels.erase(psk);
          co_await channel->WaitService();
          co_return nullptr;
        }

        co_return channel;
      });
}

Omni::Fiber::Coroutine<void> UdpDynMux::RemoveChannel(const UdpDynMux::PskType& psk) {
  co_await _ChannelRpc.Call([this, psk]() -> Omni::Fiber::Coroutine<void> {
    auto it = _Channels.find(psk);
    if (it != _Channels.end()) {
      auto channel = std::move(it->second);
      _RxIdToChannel.erase(channel->_LocalRxId);
      _Channels.erase(it);
      co_await channel->Stop();
      co_await channel->WaitService();
    }
  });
}

static bool SameSockAddr(const struct sockaddr_storage& a, const struct sockaddr_storage& b) noexcept {
  if (a.ss_family != b.ss_family) {
    return false;
  }
  if (a.ss_family == AF_INET6) {
    const auto* x = reinterpret_cast<const struct sockaddr_in6*>(&a);
    const auto* y = reinterpret_cast<const struct sockaddr_in6*>(&b);
    return x->sin6_port == y->sin6_port &&
           std::memcmp(&x->sin6_addr, &y->sin6_addr, sizeof(x->sin6_addr)) == 0;
  }
  if (a.ss_family == AF_INET) {
    const auto* x = reinterpret_cast<const struct sockaddr_in*>(&a);
    const auto* y = reinterpret_cast<const struct sockaddr_in*>(&b);
    return x->sin_port == y->sin_port && x->sin_addr.s_addr == y->sin_addr.s_addr;
  }
  return false;
}

static boost::asio::ip::udp::endpoint SockAddrToEndpoint(const struct sockaddr_storage& ss, socklen_t len) {
  boost::asio::ip::udp::endpoint ep;
  if (len <= sizeof(struct sockaddr_storage)) {
    std::memcpy(ep.data(), &ss, len);
    ep.resize(len);
  }
  return ep;
}

static void EndpointToSockAddr(const boost::asio::ip::udp::endpoint& ep, struct sockaddr_storage& ss,
                               socklen_t& len) noexcept {
  std::memset(&ss, 0, sizeof(ss));
  std::memcpy(&ss, ep.data(), ep.size());
  len = static_cast<socklen_t>(ep.size());
}

Omni::Fiber::Coroutine<void> UdpDynMux::ReadLoop() {
  auto slotTracker = _Service.value()._Stop.AsioSlot();
  static constexpr std::size_t kRxBatch = 32;
  struct alignas(8) RxSlot {
    uint8_t buf[2080];
  };
  std::vector<RxSlot> slots(kRxBatch);
  std::vector<struct iovec> iovs(kRxBatch);
  std::vector<struct mmsghdr> msgs(kRxBatch);
  std::vector<struct sockaddr_storage> peers(kRxBatch);

  for (std::size_t i = 0; i < kRxBatch; ++i) {
    iovs[i].iov_base = slots[i].buf + 2;
    iovs[i].iov_len = 2048;
    std::memset(&msgs[i], 0, sizeof(struct mmsghdr));
    msgs[i].msg_hdr.msg_name = &peers[i];
    msgs[i].msg_hdr.msg_namelen = sizeof(struct sockaddr_storage);
    msgs[i].msg_hdr.msg_iov = &iovs[i];
    msgs[i].msg_hdr.msg_iovlen = 1;
  }

  uint16_t cached_id = 0;
  Channel* cached_ch = nullptr;
  struct sockaddr_storage cached_peer {};
  std::size_t sync_batch_streak = 0;

  while (!_Service.value()._Stop.IsTriggered()) {
    if (sync_batch_streak >= 8) {
      sync_batch_streak = 0;
      cached_ch = nullptr;
      auto [wait_ec] = co_await _Socket.async_wait(
          boost::asio::ip::udp::socket::wait_read,
          boost::asio::bind_cancellation_slot(slotTracker.Slot(), Omni::Fiber::AsioUseFiber));
      if (wait_ec) {
        if (wait_ec == boost::asio::error::operation_aborted) {
          BOOST_LOG_TRIVIAL(info) << GetName() << ": read loop cancelled";
        } else {
          BOOST_LOG_TRIVIAL(error) << GetName() << ": read error: " << wait_ec.message();
        }
        break;
      }
      continue;
    }

    for (std::size_t i = 0; i < kRxBatch; ++i) {
      msgs[i].msg_hdr.msg_namelen = sizeof(struct sockaddr_storage);
      msgs[i].msg_hdr.msg_flags = 0;
      msgs[i].msg_len = 0;
    }

    int n = ::recvmmsg(_RawFd, msgs.data(), kRxBatch, MSG_DONTWAIT, nullptr);
    if (n < 0) {
      int e = errno;
      if (e == EINTR) {
        continue;
      }
      if (e == EAGAIN || e == EWOULDBLOCK) {
        sync_batch_streak = 0;
        cached_ch = nullptr;
        auto [wait_ec] = co_await _Socket.async_wait(
            boost::asio::ip::udp::socket::wait_read,
            boost::asio::bind_cancellation_slot(slotTracker.Slot(), Omni::Fiber::AsioUseFiber));
        if (wait_ec) {
          if (wait_ec == boost::asio::error::operation_aborted) {
            BOOST_LOG_TRIVIAL(info) << GetName() << ": read loop cancelled";
          } else {
            BOOST_LOG_TRIVIAL(error) << GetName() << ": read error: " << wait_ec.message();
          }
          break;
        }
        continue;
      }
      BOOST_LOG_TRIVIAL(error) << GetName() << ": recvmmsg error: " << std::strerror(e);
      break;
    }

    if (n == 0) {
      sync_batch_streak = 0;
      continue;
    }
    ++sync_batch_streak;

    bool cached_touched = false;
    for (int i = 0; i < n; ++i) {
      std::size_t bytes_transferred = msgs[i].msg_len;
      if (bytes_transferred < 2) {
        BOOST_LOG_TRIVIAL(info) << GetName() << ": ignored empty/short packet";
        continue;
      }

      uint16_t channelId = UdpDynMuxProto::ReadUint16Be(slots[i].buf + 2);
      if (channelId != 0 && channelId == cached_id && cached_ch != nullptr &&
          cached_ch->_State == Channel::State::kRunning && cached_ch->_DirectRawRx &&
          SameSockAddr(peers[i], cached_peer)) {
        if (cached_ch->_DirectRawRx(slots[i].buf + 4, bytes_transferred - 2)) {
          cached_touched = true;
          continue;
        }
      }

      auto peer = SockAddrToEndpoint(peers[i], msgs[i].msg_hdr.msg_namelen);
      if (channelId == 0) {
        if (bytes_transferred >= 3) {
          Packet packet(bytes_transferred);
          std::memcpy(packet._Data.data() + packet._Offset, slots[i].buf + 2, bytes_transferred);
          UdpDynMuxProto::MsgType msgType(UdpDynMuxProto::MsgType(packet._Data[packet._Offset + 2]));
          switch (msgType) {
          case UdpDynMuxProto::MsgType::kInitiate:
          case UdpDynMuxProto::MsgType::kKeepalive:
          case UdpDynMuxProto::MsgType::kKeepaliveAck:
          case UdpDynMuxProto::MsgType::kInvalidPsk: {
            if (bytes_transferred < 19) {
              break;
            }
            auto psk = UdpDynMuxProto::ReadPsk(packet._Data.data() + packet._Offset + 3);
            auto it = _Channels.find(psk);
            if (it == _Channels.end()) {
              break;
            }
            auto channel = it->second;
            cached_ch = nullptr;
            cached_touched = false;
            co_await channel->_ControlPacket.GetProducer().Put(std::make_tuple(peer, std::move(packet)));
            break;
          }
          case UdpDynMuxProto::MsgType::kInvalidChannel: {
            if (auto err = UdpDynMuxProto::InvalidChannel::Deserialize(packet.Data())) {
              for (auto& [psk, channel] : _Channels) {
                if (channel->_RemoteRxId == err->ChannelId && channel->_Peer == peer) {
                  cached_ch = nullptr;
                  cached_touched = false;
                  co_await channel->_ControlPacket.GetProducer().Put(std::make_tuple(peer, std::move(packet)));
                }
              }
            }
            break;
          }
          default:
            assert(false);
          }
        }
      } else {
        if (auto it = _RxIdToChannel.find(channelId); it != _RxIdToChannel.end()) {
          auto channel = it->second;
          if (channel->_State == Channel::State::kRunning && channel->_Peer == peer) {
            if (channel->_DirectRawRx) {
              cached_id = channelId;
              cached_ch = channel.get();
              socklen_t tmp_len = 0;
              EndpointToSockAddr(peer, cached_peer, tmp_len);
              if (channel->_DirectRawRx(slots[i].buf + 4, bytes_transferred - 2)) {
                cached_touched = true;
                continue;
              }
            }
            Packet packet(bytes_transferred);
            std::memcpy(packet._Data.data() + packet._Offset, slots[i].buf + 2, bytes_transferred);
            cached_ch = nullptr;
            cached_touched = false;
            co_await channel->_DataPacket.GetProducer().Put(std::move(packet));
          } else {
            cached_ch = nullptr;
            cached_touched = false;
            co_await SendControlInvalidChannel(peer, channelId);
          }
        } else {
          cached_ch = nullptr;
          cached_touched = false;
          co_await SendControlInvalidChannel(peer, channelId);
        }
      }
    }

    if (cached_touched && cached_ch != nullptr) {
      cached_ch->_LastSeen = std::chrono::steady_clock::now();
    }
  }
}

Omni::Fiber::Coroutine<ErrorCode> UdpDynMux::WriteTo(boost::asio::ip::udp::endpoint peer, Packet& p, Cancel& c) {
  auto [err, bytes_transferred] = co_await _Socket.async_send_to(
      boost::asio::const_buffer(p), peer,
      boost::asio::bind_cancellation_slot(c.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
  assert(err || bytes_transferred == p._Length);
  co_return err;
}

bool UdpDynMux::CheckRateLimit(const boost::asio::ip::udp::endpoint& peer) {
  auto now = std::chrono::steady_clock::now();
  std::erase_if(_LastErrorSent, [&](const auto& entry) { return now - entry.second > std::chrono::seconds(10); });
  if (auto it = _LastErrorSent.find(peer); it != _LastErrorSent.end() && now - it->second < std::chrono::seconds(1)) {
    return false;
  }
  _LastErrorSent[peer] = now;
  return true;
}

template <typename T>
static Omni::Fiber::Coroutine<void> SendControlPacket(boost::asio::ip::udp::socket& socket,
                                                      const boost::asio::ip::udp::endpoint& peer, const T& msg) {
  auto buf = std::make_shared<std::array<uint8_t, T::kSize>>();
  msg.Serialize(*buf);
  co_await socket.async_send_to(boost::asio::buffer(*buf), peer, Omni::Fiber::AsioUseFiber);
}

Omni::Fiber::Coroutine<void> UdpDynMux::SendControlInitiate(const boost::asio::ip::udp::endpoint& peer,
                                                            const UdpDynMux::PskType& psk, uint16_t rxId,
                                                            uint16_t peerRxId) {
  co_await SendControlPacket(_Socket, peer, UdpDynMuxProto::Initiate{psk, rxId, peerRxId});
}

Omni::Fiber::Coroutine<void> UdpDynMux::SendControlKeepalive(const boost::asio::ip::udp::endpoint& peer,
                                                             const UdpDynMux::PskType& psk) {
  co_await SendControlPacket(_Socket, peer, UdpDynMuxProto::Keepalive{psk});
}

Omni::Fiber::Coroutine<void> UdpDynMux::SendControlKeepaliveAck(const boost::asio::ip::udp::endpoint& peer,
                                                                const UdpDynMux::PskType& psk) {
  co_await SendControlPacket(_Socket, peer, UdpDynMuxProto::KeepaliveAck{psk});
}

Omni::Fiber::Coroutine<void> UdpDynMux::SendControlInvalidPsk(const boost::asio::ip::udp::endpoint& peer,
                                                              const UdpDynMux::PskType& psk) {
  if (!CheckRateLimit(peer)) {
    co_return;
  }
  co_await SendControlPacket(_Socket, peer, UdpDynMuxProto::InvalidPsk{psk});
}

Omni::Fiber::Coroutine<void> UdpDynMux::SendControlInvalidChannel(const boost::asio::ip::udp::endpoint& peer,
                                                                  uint16_t channelId) {
  if (!CheckRateLimit(peer)) {
    co_return;
  }
  co_await SendControlPacket(_Socket, peer, UdpDynMuxProto::InvalidChannel{channelId});
}

uint16_t UdpDynMux::AllocateUniqueRxId() {
  std::uniform_int_distribution<uint16_t> dist(1, 65535);
  while (true) {
    uint16_t candidate = dist(_Prng);
    if (candidate != 0 && _RxIdToChannel.find(candidate) == _RxIdToChannel.end()) {
      return candidate;
    }
  }
}

} // namespace gh
