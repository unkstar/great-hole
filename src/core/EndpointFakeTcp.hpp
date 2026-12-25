#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include <boost/asio.hpp>
#include <boost/asio/posix/stream_descriptor.hpp>

#include "Cancel.hpp"
#include "Coroutine.hpp"
#include "Endpoint.hpp"
#include "EndpointTcpPoolProtocol.hpp"
#include "ErrorCode.hpp"
#include "Event.hpp"
#include "IPv4TcpPacket.hpp"
#include "Packet.hpp"
#include "Resolver.hpp"
#include "ServiceBase.hpp"

namespace gh {

struct FakeTcpConfig {
  std::string tun_name;              // L3 carrier TUN name (e.g. "utcp0"); empty => virtual wire mode for unit tests
  std::string local_ip = "198.51.100.2";
  uint16_t local_port = 0;           // >0 enables server passive listener on local_ip:local_port
  TcpPoolCipher cipher = TcpPoolCipher::kAes256Gcm;
  bool verify_checksum = true;
  uint32_t tarpit_min_ms = 3000;
  uint32_t tarpit_max_ms = 10000;
  std::size_t max_tarpit_conns = 16;
  uint32_t replay_window_sec = 300;
  std::size_t max_server_conns = 32;
};

struct FakeTcpChannelConfig {
  std::size_t conns = 2;                     // Parallel stateful TCP connections per channel (1..8)
  TcpPoolAffinity affinity = TcpPoolAffinity::kFiveTuple; // 5-tuple pinning for inner IP; 32-pkt burst stripe for FEC
  double max_tx_mbps = 225.0;                // Token-bucket pacing ceiling (Mbps)
  double min_tx_mbps = 30.0;                 // Floor rate under RTT inflation backoff (Mbps)
  uint32_t inflight_cap_bytes = 8u * 1024u * 1024u; // 8 MB (< 16 MB advertised rwnd)
  uint32_t rtt_inflate_ms = 80;              // Backoff threshold above min_rtt_ms
  uint32_t keepalive_ms = 5000;
  uint32_t timeout_ms = 18000;
};

struct FakeTcpStatsSnapshot {
  std::size_t ready_conns = 0;
  uint64_t tx_packets = 0;
  uint64_t rx_packets = 0;
  uint64_t tx_bytes = 0;
  uint64_t rx_bytes = 0;
  uint64_t ooo_direct_deliveries = 0;
  uint64_t hole_patch_retransmits = 0;
  uint64_t rto_retransmits = 0;
  uint64_t sack_acks_sent = 0;
  uint64_t aqm_drops = 0;
  uint64_t auth_failures = 0;
  uint64_t reconnects = 0;
  uint64_t srtt_ms = 0;
  uint64_t min_rtt_ms = 0;
  double cur_pacing_mbps = 0.0;
};

class FakeTcp : public ServiceBase, public ResolveFor {
public:
  class Channel;
  struct ConnState;

  using VirtualWireFn = std::function<void(std::span<const uint8_t>)>;

  explicit FakeTcp(boost::asio::io_context& io, FakeTcpConfig cfg = {});
  ~FakeTcp() override;

  FakeTcp(const FakeTcp&) = delete;
  FakeTcp& operator=(const FakeTcp&) = delete;

  ResolveFor& GetResolveFor() { return *this; }
  boost::asio::any_io_executor GetExecutor() override { return _Io.get_executor(); }
  std::string GetService() override { return "great_hole_fake_tcp"; }
  Protocol GetProtocol() override { return Protocol::Tcp; }

  const FakeTcpConfig& GetConfig() const noexcept { return _Cfg; }
  uint32_t LocalIpHostOrder() const noexcept { return _LocalIp; }
  uint16_t LocalPort() const noexcept { return _Cfg.local_port; }

  // Virtual wire hooks for rootless GoogleTest + ASAN unit tests
  void SetVirtualWireOutput(VirtualWireFn fn) { _VirtualWireOut = std::move(fn); }
  void InjectVirtualWirePacket(std::span<const uint8_t> raw_ipv4_pkt);

  Omni::Fiber::Coroutine<std::shared_ptr<Channel>> CreateChannel(std::vector<uint8_t> psk,
                                                                 FakeTcpChannelConfig chCfg = {});
  Omni::Fiber::Coroutine<std::shared_ptr<Channel>> CreateChannel(std::vector<uint8_t> psk,
                                                                 std::shared_ptr<ResolverEndpoint> resolver,
                                                                 FakeTcpChannelConfig chCfg = {});

  uint64_t AuthFailures() const noexcept { return _AuthFailures; }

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

  // Key: (peer_ip << 32) | (uint32_t(peer_port) << 16) | uint32_t(local_port)
  static uint64_t MakeFlowKey(uint32_t peer_ip, uint16_t peer_port, uint16_t local_port) noexcept {
    return (static_cast<uint64_t>(peer_ip) << 32) |
           (static_cast<uint64_t>(peer_port) << 16) |
           static_cast<uint64_t>(local_port);
  }

  bool CheckAndRecordNonce(const uint8_t nonce[TcpPoolProto::kHandshakeNonceSize], uint64_t now_sec);
  uint16_t AllocateClientPort();
  void RegisterConn(uint64_t key, const std::shared_ptr<ConnState>& conn);
  void UnregisterConn(uint64_t key, const ConnState* expected);

  void HandleIncomingWirePacket(std::span<const uint8_t> raw);
  void HandleServerSyn(const FakeTcpWire::ParsedTcpPacket& pkt);
  void ProcessConnSegment(const std::shared_ptr<ConnState>& conn, const FakeTcpWire::ParsedTcpPacket& pkt);
  void SendWirePacket(std::span<const uint8_t> raw);
  void SendTcpSegment(ConnState& conn, uint8_t flags, uint32_t seq, std::span<const uint8_t> payload,
                      bool include_sacks = true);
  void SendServerRst(const FakeTcpWire::ParsedTcpPacket& pkt);

  Omni::Fiber::Coroutine<void> TunReadLoop();
  Omni::Fiber::Coroutine<void> TunWriteDrainLoop();
  Omni::Fiber::Coroutine<void> TickLoop();

  boost::asio::io_context& _Io;
  FakeTcpConfig _Cfg;
  uint32_t _LocalIp = 0;
  uint16_t _NextIpId = 1;

  boost::asio::posix::stream_descriptor _TunDesc;
  int _TunFd = -1;
  bool _TunWriteActive = false;
  std::deque<std::vector<uint8_t>> _WireTxQueue;
  VirtualWireFn _VirtualWireOut;

  std::unordered_map<uint64_t, std::shared_ptr<ConnState>> _ConnMap;
  std::vector<std::shared_ptr<Channel>> _Channels;

  std::array<ReplayEntry, 512> _ReplayRing{};
  std::size_t _ReplayCursor = 0;
  std::size_t _ActiveTarpits = 0;
  uint64_t _AuthFailures = 0;
  uint64_t _FiberSeq = 0;
  std::vector<std::shared_ptr<Omni::Fiber::Fiber>> _DynamicFibers;
  Omni::Fiber::Fiber* _WorkFiber = nullptr;

  std::mt19937 _Rng;
};

class FakeTcp::Channel : public Endpoint {
  friend class FakeTcp;

public:
  Channel(FakeTcp& parent, std::vector<uint8_t> psk, std::shared_ptr<ResolverEndpoint> resolver,
          FakeTcpChannelConfig cfg);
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

  FakeTcpStatsSnapshot GetStatsSnapshot() const noexcept;

protected:
  std::string GetName() const override;
  Omni::Fiber::Coroutine<ErrorCode> DoStart() override;
  Omni::Fiber::Coroutine<void> DoWork() override;
  Omni::Fiber::Coroutine<ErrorCode> DoGracefulStop() override;

private:
  std::size_t GatherReadyConns(std::array<ConnState*, 16>& ready) const noexcept;
  ConnState* SelectTxConn(std::span<const uint8_t> payload, std::span<ConnState*> ready) noexcept;
  bool TryTransmitOne(std::span<const uint8_t> pkt, std::span<ConnState*> ready, uint64_t now_ms,
                      bool& blocked_by_tokens, double& deficit_out);
  void ArmPacingTimer(double deficit_bytes);
  bool EnqueueAppPacket(std::span<const uint8_t> payload);
  void DrainChannelTx(uint64_t now_ms);
  void RefillTokens(uint64_t now_ns);
  void AttachServerConn(const std::shared_ptr<ConnState>& conn);
  void DeliverInnerRx(uint8_t* data, std::size_t len, bool was_ooo);
  void OnConnTick(uint64_t now_ms);

  Omni::Fiber::Coroutine<std::optional<std::pair<uint32_t, uint16_t>>> ResolvePeerSerialized();
  Omni::Fiber::Coroutine<void> ClientSlotResolveAndConnect(std::size_t slot_idx);

  FakeTcp& _Parent;
  std::vector<uint8_t> _Psk;
  std::shared_ptr<ResolverEndpoint> _PeerResolver;
  FakeTcpChannelConfig _Cfg;

  std::optional<std::pair<uint32_t, uint16_t>> _CachedPeer;
  uint64_t _CachedPeerMs = 0;
  std::shared_ptr<Omni::Fiber::Event<>> _ResolvingWaiter;

  std::vector<std::shared_ptr<ConnState>> _Conns;
  std::size_t _TxRrCursor = 0;
  std::size_t _FecPrimaryCursor = 0;
  uint32_t _FecStripePkts = 0;

  // Outbound inner packets waiting for token-bucket pacing or inflight_cap headroom
  std::deque<std::vector<uint8_t>> _AppTxQueue;
  double _CurRateMbps = 225.0;
  double _TokensBytes = 262144.0;
  uint64_t _LastTokenNs = 0;
  uint64_t _LastRateAdjustMs = 0;
  boost::asio::steady_timer _PacingTimer;
  bool _PacingArmed = false;

  // Inbound inner packet queue (fallback when _DirectRawRx is not attached)
  std::deque<Packet> _RxQueue;
  std::shared_ptr<Omni::Fiber::Event<>> _RxWaiter;
  RawRxFn _DirectRawRx;

  // Telemetry
  uint64_t _TxPackets = 0;
  uint64_t _RxPackets = 0;
  uint64_t _TxBytes = 0;
  uint64_t _RxBytes = 0;
  uint64_t _OooDirectDeliveries = 0;
  uint64_t _HolePatchRetransmits = 0;
  uint64_t _RtoRetransmits = 0;
  uint64_t _SackAcksSent = 0;
  uint64_t _AqmDrops = 0;
  uint64_t _Reconnects = 0;
};

} // namespace gh
