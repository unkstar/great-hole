#include "EndpointTcpPool.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <format>
#include <linux/sockios.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <boost/log/trivial.hpp>

#include "Asio.hpp"
#include "GetCurrentFiber.hpp"
#include "Select.hpp"

#ifndef SIOCOUTQNSD
#define SIOCOUTQNSD 0x894B
#endif

namespace gh {

namespace {

constexpr std::size_t kWireOutBufCap = 524288;
constexpr std::size_t kWireInBufCap = 262144;
constexpr std::size_t kMaxRxQueuePackets = 4096;
constexpr std::size_t kIoctlSampleBytes = 32768;

constexpr std::string_view kLabelC2S = "GH-TCP-POOL-v1-C2S";
constexpr std::string_view kLabelS2C = "GH-TCP-POOL-v1-S2C";
constexpr std::string_view kLabelKeys = "GH-TCP-POOL-v1-KEYS";

inline std::span<const uint8_t> AsBytes(std::string_view sv) noexcept {
  return {reinterpret_cast<const uint8_t*>(sv.data()), sv.size()};
}

boost::asio::ip::tcp::endpoint UnwrapMappedTcpEndpoint(const boost::asio::ip::address& addr, uint16_t port) {
  if (addr.is_v6() && addr.to_v6().is_v4_mapped()) {
    return {boost::asio::ip::make_address_v4(boost::asio::ip::v4_mapped, addr.to_v6()), port};
  }
  return {addr, port};
}

void ReapFinishedFibers(Omni::Fiber::Fiber& parent,
                        std::vector<std::shared_ptr<Omni::Fiber::Fiber>>& list) {
  std::erase_if(list, [&](const std::shared_ptr<Omni::Fiber::Fiber>& f) {
    if (f && f->IsFinished()) {
      try {
        parent.TryJoin(f);
      } catch (const std::exception& ex) {
        BOOST_LOG_TRIVIAL(warning) << "TcpPool child fiber exception: " << ex.what();
      }
      return true;
    }
    return false;
  });
}

} // namespace

struct TcpPool::ConnSlot : public std::enable_shared_from_this<ConnSlot> {
  explicit ConnSlot(boost::asio::io_context& io, std::size_t idx)
      : socket(io), slot_idx(idx), stage_buf(1 + TcpPoolProto::kMaxCoalescePlain),
        in_buf(kWireInBufCap) {
    stage_buf[0] = static_cast<uint8_t>(TcpPoolProto::FrameType::kDataBatch);
    tx_inflight.reserve(kWireOutBufCap);
    tx_pending.reserve(kWireOutBufCap);
  }

  boost::asio::ip::tcp::socket socket;
  int raw_fd = -1;
  std::size_t slot_idx = 0;
  Cancel slot_cancel;

  bool ready = false;
  bool draining = false;
  bool stalled = false;
  bool closed = false;
  bool flush_posted = false;
  bool writer_active = false;

  TcpPoolProto::AeadSession tx_aead;
  TcpPoolProto::AeadSession rx_aead;

  // Coalescing plaintext staging buffer: stage_buf[0] == FrameType::kDataBatch
  std::vector<uint8_t> stage_buf;
  std::size_t stage_len = 1;
  std::size_t stage_pkts = 0;

  // Double-buffered encrypted wire buffers:
  // - tx_inflight is owned EXCLUSIVELY by SlotDrainWriteLoop while writer_active == true
  // - tx_pending receives newly sealed TLS records without ever invalidating tx_inflight
  std::vector<uint8_t> tx_inflight;
  std::size_t inflight_off = 0;
  std::vector<uint8_t> tx_pending;

  // Incoming wire byte stream buffer
  std::vector<uint8_t> in_buf;
  std::size_t in_off = 0;
  std::size_t in_len = 0;

  // Health & kernel queue tracking
  int cached_unsent = 0;
  std::size_t bytes_since_ioctl = 0;
  int last_maint_unsent = 0;
  uint64_t unsent_stuck_since_ms = 0;

  uint64_t rtt_us = 0;
  uint64_t created_ms = 0;
  uint64_t last_rx_ms = 0;
  uint64_t last_tx_ms = 0;

  std::size_t inflight_avail() const noexcept { return tx_inflight.size() - inflight_off; }
  std::size_t pending_user_bytes() const noexcept {
    return tx_pending.size() + (stage_pkts > 0 ? (stage_len + 24) : 0);
  }
  std::size_t out_avail() const noexcept { return inflight_avail() + tx_pending.size(); }
  std::size_t in_avail() const noexcept { return in_len - in_off; }

  int RefreshUnsent() noexcept {
    if (raw_fd < 0) return 0;
    int u = 0;
    if (::ioctl(raw_fd, SIOCOUTQNSD, &u) < 0) u = 0;
    cached_unsent = u;
    bytes_since_ioctl = 0;
    return u;
  }

  int EstimateUnsent() noexcept {
    if (bytes_since_ioctl >= kIoctlSampleBytes) {
      return RefreshUnsent();
    }
    return cached_unsent;
  }
};

// ==================== TcpPool ====================

TcpPool::TcpPool(boost::asio::io_context& io, TcpPoolConfig cfg)
    : _Io(io), _Cfg(cfg), _HasListener(false), _Acceptor(io), _Rng(std::random_device{}()) {}

TcpPool::TcpPool(boost::asio::io_context& io, boost::asio::ip::tcp::endpoint bind, TcpPoolConfig cfg)
    : _Io(io), _Cfg(cfg), _HasListener(true), _BindEp(std::move(bind)), _Acceptor(io), _Rng(std::random_device{}()) {}

TcpPool::~TcpPool() = default;

std::string TcpPool::GetName() const {
  if (_HasListener && _Acceptor.is_open()) {
    boost::system::error_code ec;
    auto ep = _Acceptor.local_endpoint(ec);
    if (!ec) return std::format("TcpPool:[{}]:{}", ep.address().to_string(), ep.port());
  }
  return "TcpPool:client";
}

boost::asio::ip::tcp::endpoint TcpPool::LocalEndpoint() const {
  return _Acceptor.local_endpoint();
}

void TcpPool::TuneTcpSocket(int fd, bool enable_bbr, int recv_buf, int send_buf) {
  if (fd < 0) return;
  int one = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  ::setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof(one));
  ::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
  int idle = 15, intvl = 5, cnt = 3, uto = 12000;
  ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
  ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
  ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
  ::setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &uto, sizeof(uto));

  if (enable_bbr) {
    const char* cc = "bbr";
    if (::setsockopt(fd, IPPROTO_TCP, TCP_CONGESTION, cc, std::strlen(cc)) != 0) {
      static bool warned = false;
      if (!warned) {
        warned = true;
        BOOST_LOG_TRIVIAL(warning) << "TcpPool: kernel does not support BBR (errno=" << errno
                                   << "), falling back to default TCP congestion control";
      }
    }
  }
  // Only set explicit SO_RCVBUF / SO_SNDBUF when requested (preserves Linux tcp_moderate_rcvbuf autotuning!)
  if (recv_buf > 0) {
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &recv_buf, sizeof(recv_buf));
  }
  if (send_buf > 0) {
    ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &send_buf, sizeof(send_buf));
  }
}

bool TcpPool::CheckAndRecordNonce(const uint8_t nonce[TcpPoolProto::kHandshakeNonceSize], uint64_t now_sec) {
  const uint64_t win = _Cfg.replay_window_sec;
  for (const auto& e : _ReplayRing) {
    if (e.ts_sec != 0 && now_sec <= e.ts_sec + win && e.ts_sec <= now_sec + win) {
      if (CRYPTO_memcmp(e.nonce.data(), nonce, TcpPoolProto::kHandshakeNonceSize) == 0) {
        return false; // Replay detected!
      }
    }
  }
  auto& slot = _ReplayRing[_ReplayCursor];
  std::memcpy(slot.nonce.data(), nonce, TcpPoolProto::kHandshakeNonceSize);
  slot.ts_sec = now_sec;
  _ReplayCursor = (_ReplayCursor + 1) % _ReplayRing.size();
  return true;
}

Omni::Fiber::Coroutine<ErrorCode> TcpPool::DoStart() {
  if (!_HasListener) {
    co_return ErrorCode{};
  }
  boost::system::error_code ec;
  _Acceptor.open(_BindEp.protocol(), ec);
  if (ec) co_return ec;

  if (_BindEp.protocol() == boost::asio::ip::tcp::v6()) {
    boost::system::error_code v6ec;
    _Acceptor.set_option(boost::asio::ip::v6_only(false), v6ec);
  }
  _Acceptor.set_option(boost::asio::socket_base::reuse_address(true), ec);
  int one = 1;
  ::setsockopt(_Acceptor.native_handle(), SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));

  _Acceptor.bind(_BindEp, ec);
  if (ec) {
    _Acceptor.close();
    co_return ec;
  }
  _Acceptor.listen(128, ec);
  if (ec) {
    _Acceptor.close();
    co_return ec;
  }
  co_return ErrorCode{};
}

Omni::Fiber::Coroutine<void> TcpPool::DoWork() {
  auto& fiber = co_await Omni::Fiber::GetCurrentFiber();
  if (_HasListener) {
    fiber.Spawn("TcpPool:AcceptLoop", [this]() -> Omni::Fiber::Coroutine<void> {
      co_await AcceptLoop();
    });
  }
  co_await _Service.value()._Stop.GetFiberCancelEvent();

  if (_Acceptor.is_open()) {
    boost::system::error_code ec;
    _Acceptor.close(ec);
  }
  for (auto& hc : _HandshakeCancels) {
    if (hc) hc->Trigger();
  }
  _HandshakeCancels.clear();
  for (auto& tp : _Tarpits) {
    tp.cancel->Trigger();
    if (tp.sock && tp.sock->is_open()) {
      boost::system::error_code ec;
      tp.sock->close(ec);
    }
  }
  _Tarpits.clear();

  for (auto& ch : _Channels) {
    if (ch->GetState() == ServiceBase::State::kRunning || ch->GetState() == ServiceBase::State::kStarting) {
      co_await ch->Stop();
    }
  }
  co_await fiber.WaitAll();
}

Omni::Fiber::Coroutine<ErrorCode> TcpPool::DoGracefulStop() {
  _Channels.clear();
  co_return ErrorCode{};
}

Omni::Fiber::Coroutine<std::shared_ptr<TcpPool::Channel>> TcpPool::CreateChannel(std::vector<uint8_t> psk,
                                                                                 TcpPoolChannelConfig chCfg) {
  if (psk.size() < 16) {
    throw std::invalid_argument("TcpPool::CreateChannel: PSK must be at least 16 bytes");
  }
  auto ch = std::make_shared<Channel>(*this, std::move(psk), nullptr, chCfg);
  auto err = co_await ch->Start();
  if (err) {
    throw boost::system::system_error(err, "TcpPool::Channel start failed");
  }
  _Channels.push_back(ch);
  co_return ch;
}

Omni::Fiber::Coroutine<std::shared_ptr<TcpPool::Channel>> TcpPool::CreateChannel(
    std::vector<uint8_t> psk, std::shared_ptr<ResolverEndpoint> resolver, TcpPoolChannelConfig chCfg) {
  if (psk.size() < 16) {
    throw std::invalid_argument("TcpPool::CreateChannel: PSK must be at least 16 bytes");
  }
  auto ch = std::make_shared<Channel>(*this, std::move(psk), std::move(resolver), chCfg);
  auto err = co_await ch->Start();
  if (err) {
    throw boost::system::system_error(err, "TcpPool::Channel start failed");
  }
  _Channels.push_back(ch);
  co_return ch;
}

Omni::Fiber::Coroutine<void> TcpPool::AcceptLoop() {
  auto& fiber = co_await Omni::Fiber::GetCurrentFiber();
  std::vector<std::shared_ptr<Omni::Fiber::Fiber>> hs_fibers;
  while (!_Service.value()._Stop.IsTriggered() && _Acceptor.is_open()) {
    ReapFinishedFibers(fiber, hs_fibers);
    auto [ec, sock] = co_await _Acceptor.async_accept(
        boost::asio::bind_cancellation_slot(_Service.value()._Stop.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
    if (ec) {
      if (ec == boost::asio::error::operation_aborted || !_Acceptor.is_open()) break;
      continue;
    }
    sock.non_blocking(true);
    TuneTcpSocket(sock.native_handle(), _Cfg.bbr, 0, 0);
    hs_fibers.push_back(fiber.Spawn(
        std::format("TcpPool:Handshake:{}", ++_AcceptFiberSeq),
        [this, s = std::move(sock)]() mutable -> Omni::Fiber::Coroutine<void> {
          co_await HandleAcceptedSocket(std::move(s));
        }));
  }
  co_await fiber.WaitAll();
}

Omni::Fiber::Coroutine<void> TcpPool::RunTarpit(boost::asio::ip::tcp::socket sock) {
  ++_TarpitActivations;
  if (_Cfg.max_tarpit_conns == 0 || _Service.value()._Stop.IsTriggered()) {
    boost::system::error_code ec;
    sock.close(ec);
    co_return;
  }
  while (_Tarpits.size() >= _Cfg.max_tarpit_conns) {
    auto oldest = std::move(_Tarpits.front());
    _Tarpits.pop_front();
    oldest.cancel->Trigger();
    if (oldest.sock && oldest.sock->is_open()) {
      boost::system::error_code ec;
      oldest.sock->close(ec);
    }
  }

  auto entry_sock = std::make_shared<boost::asio::ip::tcp::socket>(std::move(sock));
  auto entry_cancel = std::make_shared<Cancel>();
  _Tarpits.push_back({entry_sock, entry_cancel});

  uint32_t lo = _Cfg.tarpit_min_ms;
  uint32_t hi = std::max(lo, _Cfg.tarpit_max_ms);
  std::uniform_int_distribution<uint32_t> dist(lo, hi);
  uint32_t wait_ms = dist(_Rng);

  auto& fiber = co_await Omni::Fiber::GetCurrentFiber();
  auto timer_fiber = fiber.Spawn("TcpPool:TarpitTimer", [this, entry_sock, entry_cancel, wait_ms]() -> Omni::Fiber::Coroutine<void> {
    boost::asio::steady_timer timer(_Io);
    timer.expires_after(std::chrono::milliseconds(wait_ms));
    co_await timer.async_wait(boost::asio::bind_cancellation_slot(entry_cancel->AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
    entry_cancel->Trigger();
    if (entry_sock->is_open()) {
      boost::system::error_code ec;
      entry_sock->close(ec);
    }
  });

  // Silently drain up to 64 KB from probe client without replying
  std::array<uint8_t, 2048> discard{};
  std::size_t drained = 0;
  while (!entry_cancel->IsTriggered() && !_Service.value()._Stop.IsTriggered() &&
         entry_sock->is_open() && drained < 65536) {
    auto [ec, n] = co_await entry_sock->async_read_some(
        boost::asio::buffer(discard),
        boost::asio::bind_cancellation_slot(entry_cancel->AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
    if (ec || n == 0) break;
    drained += n;
  }

  entry_cancel->Trigger();
  if (entry_sock->is_open()) {
    boost::system::error_code ec;
    entry_sock->close(ec);
  }
  co_await fiber.Join(timer_fiber);

  std::erase_if(_Tarpits, [&](const TarpitEntry& e) { return e.sock == entry_sock; });
}

Omni::Fiber::Coroutine<void> TcpPool::HandleAcceptedSocket(boost::asio::ip::tcp::socket sock) {
  using namespace TcpPoolProto;

  auto hs_cancel = std::make_shared<Cancel>();
  _HandshakeCancels.push_back(hs_cancel);
  auto& fiber = co_await Omni::Fiber::GetCurrentFiber();
  auto t_fib = fiber.Spawn("TcpPool:HsTimeout", [this, hs_cancel]() -> Omni::Fiber::Coroutine<void> {
    boost::asio::steady_timer timer(_Io);
    timer.expires_after(std::chrono::seconds(6));
    co_await timer.async_wait(boost::asio::bind_cancellation_slot(hs_cancel->AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
    hs_cancel->Trigger();
  });

  std::array<uint8_t, 256> buf{};
  std::size_t got = 0;
  bool bad_probe = false;
  bool io_failed = false;

  while (got < kTlsHeaderSize) {
    if (_Service.value()._Stop.IsTriggered() || hs_cancel->IsTriggered()) {
      io_failed = true;
      break;
    }
    auto [ec, n] = co_await sock.async_read_some(
        boost::asio::buffer(buf.data() + got, buf.size() - got),
        boost::asio::bind_cancellation_slot(hs_cancel->AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
    if (ec || n == 0) {
      io_failed = true;
      break;
    }
    got += n;
  }

  std::size_t rec_len = 0;
  if (!io_failed) {
    if (buf[0] != kTlsContentTypeAppData || buf[1] != kTlsVersionMajor || buf[2] != kTlsVersionMinor) {
      bad_probe = true;
    } else {
      rec_len = ReadU16BE(buf.data() + 3);
      if (rec_len < kClientHelloMinLen || rec_len > kClientHelloMaxLen) {
        bad_probe = true;
      }
    }
  }

  while (!io_failed && !bad_probe && got < kTlsHeaderSize + rec_len) {
    auto [ec, n] = co_await sock.async_read_some(
        boost::asio::buffer(buf.data() + got, (kTlsHeaderSize + rec_len) - got),
        boost::asio::bind_cancellation_slot(hs_cancel->AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
    if (ec || n == 0) {
      io_failed = true;
      break;
    }
    got += n;
  }

  hs_cancel->Trigger();
  co_await fiber.Join(t_fib);
  std::erase(_HandshakeCancels, hs_cancel);

  if (io_failed) {
    boost::system::error_code ec;
    sock.close(ec);
    co_return;
  }
  if (bad_probe) {
    ++_AuthFailures;
    co_await RunTarpit(std::move(sock));
    co_return;
  }

  const uint8_t* body = buf.data() + kTlsHeaderSize;
  const uint8_t ver = body[0];
  const uint8_t cipher_id = body[1];
  const uint16_t remote_slot_idx = ReadU16BE(body + 2);
  const uint64_t client_ts = ReadU64BE(body + 4);
  const uint8_t* c_nonce = body + 12;
  const uint8_t pad_len = body[36];

  if (ver != kProtoVersion || cipher_id != static_cast<uint8_t>(_Cfg.cipher) ||
      pad_len > kMaxHandshakePad || rec_len != kClientHelloMinLen + pad_len) {
    ++_AuthFailures;
    co_await RunTarpit(std::move(sock));
    co_return;
  }

  const uint64_t now_s = UnixSeconds();
  const uint64_t diff_s = (now_s > client_ts) ? (now_s - client_ts) : (client_ts - now_s);
  if (diff_s > _Cfg.replay_window_sec) {
    ++_AuthFailures;
    co_await RunTarpit(std::move(sock));
    co_return;
  }

  const std::size_t signed_len = 37 + pad_len;
  const uint8_t* recv_mac = body + signed_len;

  std::shared_ptr<Channel> matched_ch;
  for (const auto& ch : _Channels) {
    uint8_t expected[kHmacSize];
    HmacSha256(ch->_Psk, {AsBytes(kLabelC2S), std::span<const uint8_t>(body, signed_len)}, expected);
    if (ConstantTimeEq32(expected, recv_mac)) {
      matched_ch = ch;
      break;
    }
  }

  if (!matched_ch || !CheckAndRecordNonce(c_nonce, now_s)) {
    ++_AuthFailures;
    co_await RunTarpit(std::move(sock));
    co_return;
  }

  // Construct ServerAccept with random padding
  uint8_t s_nonce[kHandshakeNonceSize];
  RandomBytes(s_nonce, sizeof(s_nonce));
  uint8_t s_pad_byte = 0;
  RandomBytes(&s_pad_byte, 1);
  const uint8_t s_pad_len = s_pad_byte & 0x3Fu; // 0..63

  std::array<uint8_t, kTlsHeaderSize + kServerAcceptMaxLen> resp{};
  const std::size_t resp_body_len = kServerAcceptMinLen + s_pad_len;
  resp[0] = kTlsContentTypeAppData;
  resp[1] = kTlsVersionMajor;
  resp[2] = kTlsVersionMinor;
  WriteU16BE(resp.data() + 3, static_cast<uint16_t>(resp_body_len));

  uint8_t* rb = resp.data() + kTlsHeaderSize;
  rb[0] = kProtoVersion;
  rb[1] = static_cast<uint8_t>(_Cfg.cipher);
  std::memcpy(rb + 2, s_nonce, kHandshakeNonceSize);
  rb[26] = s_pad_len;
  if (s_pad_len > 0) RandomBytes(rb + 27, s_pad_len);

  const std::size_t resp_signed_len = 27 + s_pad_len;
  HmacSha256(matched_ch->_Psk,
             {AsBytes(kLabelS2C), std::span<const uint8_t>(c_nonce, kHandshakeNonceSize),
              std::span<const uint8_t>(rb, resp_signed_len)},
             rb + resp_signed_len);

  // Derive directional AEAD keys via HKDF-SHA256
  uint8_t salt[kHandshakeNonceSize * 2];
  std::memcpy(salt, c_nonce, kHandshakeNonceSize);
  std::memcpy(salt + kHandshakeNonceSize, s_nonce, kHandshakeNonceSize);
  uint8_t key_mat[88];
  HkdfSha256(matched_ch->_Psk, salt, kLabelKeys, key_mat, sizeof(key_mat));

  auto slot = std::make_shared<ConnSlot>(_Io, remote_slot_idx);
  slot->tx_aead.Init(_Cfg.cipher, true, key_mat + 44, key_mat + 76);  // S2C
  slot->rx_aead.Init(_Cfg.cipher, false, key_mat + 0, key_mat + 32);  // C2S
  OPENSSL_cleanse(key_mat, sizeof(key_mat));

  // Send ServerAccept synchronously or via async_write
  std::size_t total_resp = kTlsHeaderSize + resp_body_len;
  std::size_t sent = 0;
  while (sent < total_resp) {
    auto [ec, wn] = co_await sock.async_write_some(
        boost::asio::buffer(resp.data() + sent, total_resp - sent),
        boost::asio::bind_cancellation_slot(_Service.value()._Stop.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
    if (ec || wn == 0) {
      boost::system::error_code cec;
      sock.close(cec);
      co_return;
    }
    sent += wn;
  }

  TuneTcpSocket(sock.native_handle(), _Cfg.bbr, matched_ch->_Cfg.recv_buf, matched_ch->_Cfg.send_buf);
  slot->raw_fd = sock.native_handle();
  slot->socket = std::move(sock);
  const uint64_t now_ms = MonoMillis();
  slot->created_ms = slot->last_rx_ms = slot->last_tx_ms = now_ms;
  slot->ready = true;

  // Preserve leftover pipelined bytes after ClientHello if client sent early data
  const std::size_t consumed = kTlsHeaderSize + rec_len;
  if (got > consumed) {
    const std::size_t extra = got - consumed;
    std::memcpy(slot->in_buf.data(), buf.data() + consumed, extra);
    slot->in_len = extra;
  }

  matched_ch->AttachServerSlot(std::move(slot));
}

// ==================== TcpPool::Channel ====================

TcpPool::Channel::Channel(TcpPool& parent, std::vector<uint8_t> psk, std::shared_ptr<ResolverEndpoint> resolver,
                          TcpPoolChannelConfig cfg)
    : _Parent(parent), _Psk(std::move(psk)), _PeerResolver(std::move(resolver)), _Cfg(cfg) {
  if (_Cfg.conns < 1) _Cfg.conns = 1;
  if (_Cfg.conns > 32) _Cfg.conns = 32;
}

TcpPool::Channel::~Channel() = default;

std::string TcpPool::Channel::GetName() const {
  return std::format("TcpPoolChannel:{}:[psk0:{:02x}]", _Parent.GetName(), _Psk.empty() ? 0 : _Psk[0]);
}

Omni::Fiber::Coroutine<ErrorCode> TcpPool::Channel::DoStart() {
  _WorkFiber = &(co_await Omni::Fiber::GetCurrentFiber());
  co_return ErrorCode{};
}

Omni::Fiber::Coroutine<void> TcpPool::Channel::DoWork() {
  auto& fiber = co_await Omni::Fiber::GetCurrentFiber();
  _WorkFiber = &fiber;

  fiber.Spawn("TcpPoolChannel:Maint", [this]() -> Omni::Fiber::Coroutine<void> {
    co_await MaintenanceLoop();
  });

  if (_PeerResolver) {
    _Slots.resize(_Cfg.conns);
    for (std::size_t i = 0; i < _Cfg.conns; ++i) {
      fiber.Spawn(std::format("TcpPoolChannel:ClientSlot:{}", i), [this, i]() -> Omni::Fiber::Coroutine<void> {
        co_await ClientSlotLoop(i);
      });
    }
  }

  co_await _Service.value()._Stop.GetFiberCancelEvent();

  // Tear down all active slots & wake up any blocked reader
  auto slots_copy = _Slots;
  for (const auto& s : slots_copy) {
    if (s) CloseSlot(s);
  }
  if (_RxWaiter) {
    auto w = std::exchange(_RxWaiter, nullptr);
    w->Fire();
  }

  co_await fiber.WaitAll();
  _DynamicFibers.clear();
  _WorkFiber = nullptr;
}

Omni::Fiber::Coroutine<ErrorCode> TcpPool::Channel::DoGracefulStop() {
  co_await _PipielineUsageCounter.WaitAll();
  _Slots.clear();
  _RxQueue.clear();
  co_return ErrorCode{};
}

void TcpPool::Channel::AttachServerSlot(std::shared_ptr<ConnSlot> slot) {
  if (!_WorkFiber || !_Service.has_value() || _Service.value()._Stop.IsTriggered()) {
    CloseSlot(slot);
    return;
  }
  // Evict closed slots; cap server slots to max_server_conns
  std::erase_if(_Slots, [](const std::shared_ptr<ConnSlot>& s) { return !s || s->closed; });
  while (_Slots.size() >= _Parent._Cfg.max_server_conns) {
    auto oldest_it = std::min_element(_Slots.begin(), _Slots.end(), [](const auto& a, const auto& b) {
      return a->last_rx_ms < b->last_rx_ms;
    });
    if (oldest_it != _Slots.end()) {
      CloseSlot(*oldest_it);
      _Slots.erase(oldest_it);
    } else {
      break;
    }
  }
  _Slots.push_back(slot);
  ReapFinishedFibers(*_WorkFiber, _DynamicFibers);
  _DynamicFibers.push_back(_WorkFiber->Spawn(
      std::format("TcpPoolChannel:ServerSlotRead:{}", ++_FiberSeq),
      [this, s = std::move(slot)]() mutable -> Omni::Fiber::Coroutine<void> {
        co_await SlotReadLoop(std::move(s));
      }));
}

void TcpPool::Channel::CloseSlot(const std::shared_ptr<ConnSlot>& slot) {
  if (!slot || slot->closed) return;
  slot->closed = true;
  slot->ready = false;
  slot->draining = true;
  slot->raw_fd = -1;
  slot->slot_cancel.Trigger();
  if (slot->socket.is_open()) {
    boost::system::error_code ec;
    slot->socket.close(ec);
  }
}

Omni::Fiber::Coroutine<std::optional<boost::asio::ip::tcp::endpoint>> TcpPool::Channel::ResolvePeerEndpoint(
    bool force_refresh) {
  const uint64_t now = TcpPoolProto::MonoMillis();
  if (_CachedPeerEp.has_value() && (!force_refresh || (now - _CachedPeerMs < 3000))) {
    co_return _CachedPeerEp;
  }
  while (_ResolvingWaiter != nullptr) {
    auto w = _ResolvingWaiter;
    co_await Omni::Fiber::Select(
        Omni::Fiber::SelectPair(_Service.value()._Stop.GetFiberCancelEvent(), []() {}),
        Omni::Fiber::SelectPair(*w, []() {}));
    if (_Service.value()._Stop.IsTriggered()) co_return std::nullopt;
    if (_CachedPeerEp.has_value() && (TcpPoolProto::MonoMillis() - _CachedPeerMs < 3000)) {
      co_return _CachedPeerEp;
    }
  }
  auto waiter = std::make_shared<Omni::Fiber::Event<>>();
  _ResolvingWaiter = waiter;
  auto res = co_await _PeerResolver->Resolve();
  if (res.has_value()) {
    _CachedPeerEp = UnwrapMappedTcpEndpoint(res.value().address(), res.value().port());
    _CachedPeerMs = TcpPoolProto::MonoMillis();
  }
  _ResolvingWaiter.reset();
  waiter->Fire();
  co_return res.has_value() ? _CachedPeerEp : std::nullopt;
}

Omni::Fiber::Coroutine<void> TcpPool::Channel::ClientSlotLoop(std::size_t slot_idx) {
  using namespace TcpPoolProto;

  const uint32_t init_ms = static_cast<uint32_t>(200 + slot_idx * 35);
  uint32_t cur_backoff_ms = init_ms;
  std::mt19937 backoff_rng(static_cast<uint32_t>(MonoNanos() ^ (slot_idx * 0x9e3779b9ULL)));
  auto next_backoff = [&]() -> std::chrono::milliseconds {
    std::uniform_int_distribution<uint32_t> dist(cur_backoff_ms, cur_backoff_ms * 130u / 100u);
    const uint32_t wait_ms = dist(backoff_rng);
    cur_backoff_ms = std::min<uint32_t>(8000u, cur_backoff_ms + 500u);
    return std::chrono::milliseconds(wait_ms);
  };
  bool force_re_resolve = false;

  while (!_Service.value()._Stop.IsTriggered()) {
    auto ep_opt = co_await ResolvePeerEndpoint(force_re_resolve);
    force_re_resolve = false;
    if (!ep_opt.has_value()) {
      force_re_resolve = true;
      boost::asio::steady_timer t(_Parent._Io);
      t.expires_after(next_backoff());
      co_await t.async_wait(
          boost::asio::bind_cancellation_slot(_Service.value()._Stop.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
      continue;
    }

    auto tcp_ep = ep_opt.value();
    auto slot = std::make_shared<ConnSlot>(_Parent._Io, slot_idx);
    _Slots[slot_idx] = slot;

    boost::system::error_code ec;
    slot->socket.open(tcp_ep.protocol(), ec);
    if (ec) {
      CloseSlot(slot);
      continue;
    }
    slot->socket.non_blocking(true);
    TcpPool::TuneTcpSocket(slot->socket.native_handle(), _Parent._Cfg.bbr, _Cfg.recv_buf, _Cfg.send_buf);

    // Connect with 6s timeout
    bool conn_ok = false;
    {
      auto conn_cancel = std::make_shared<Cancel>();
      auto& fiber = co_await Omni::Fiber::GetCurrentFiber();
      auto t_fib = fiber.Spawn("TcpPool:ConnTimeout", [this, conn_cancel]() -> Omni::Fiber::Coroutine<void> {
        boost::asio::steady_timer timer(_Parent._Io);
        timer.expires_after(std::chrono::seconds(6));
        co_await timer.async_wait(
            boost::asio::bind_cancellation_slot(conn_cancel->AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
        conn_cancel->Trigger();
      });

      auto [cec] = co_await slot->socket.async_connect(
          tcp_ep, boost::asio::bind_cancellation_slot(conn_cancel->AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
      conn_ok = !cec && !_Service.value()._Stop.IsTriggered();
      conn_cancel->Trigger();
      co_await fiber.Join(t_fib);
    }

    if (!conn_ok) {
      CloseSlot(slot);
      force_re_resolve = true;
      ++_Reconnects;
      boost::asio::steady_timer t(_Parent._Io);
      t.expires_after(next_backoff());
      co_await t.async_wait(
          boost::asio::bind_cancellation_slot(_Service.value()._Stop.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
      continue;
    }

    // Build & send ClientHello with random padding
    uint8_t c_nonce[kHandshakeNonceSize];
    RandomBytes(c_nonce, sizeof(c_nonce));
    uint8_t pad_byte = 0;
    RandomBytes(&pad_byte, 1);
    const uint8_t pad_len = pad_byte & 0x3Fu;

    std::array<uint8_t, kTlsHeaderSize + kClientHelloMaxLen> hello{};
    const std::size_t hello_body_len = kClientHelloMinLen + pad_len;
    hello[0] = kTlsContentTypeAppData;
    hello[1] = kTlsVersionMajor;
    hello[2] = kTlsVersionMinor;
    WriteU16BE(hello.data() + 3, static_cast<uint16_t>(hello_body_len));

    uint8_t* hb = hello.data() + kTlsHeaderSize;
    hb[0] = kProtoVersion;
    hb[1] = static_cast<uint8_t>(_Parent._Cfg.cipher);
    WriteU16BE(hb + 2, static_cast<uint16_t>(slot_idx));
    WriteU64BE(hb + 4, UnixSeconds());
    std::memcpy(hb + 12, c_nonce, kHandshakeNonceSize);
    hb[36] = pad_len;
    if (pad_len > 0) RandomBytes(hb + 37, pad_len);

    const std::size_t signed_len = 37 + pad_len;
    HmacSha256(_Psk, {AsBytes(kLabelC2S), std::span<const uint8_t>(hb, signed_len)}, hb + signed_len);

    bool hs_ok = false;
    {
      auto hs_cancel = std::make_shared<Cancel>();
      auto& fiber = co_await Omni::Fiber::GetCurrentFiber();
      auto t_fib = fiber.Spawn("TcpPool:CliHsTimeout", [this, hs_cancel]() -> Omni::Fiber::Coroutine<void> {
        boost::asio::steady_timer timer(_Parent._Io);
        timer.expires_after(std::chrono::seconds(6));
        co_await timer.async_wait(
            boost::asio::bind_cancellation_slot(hs_cancel->AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
        hs_cancel->Trigger();
      });

      std::size_t total_hello = kTlsHeaderSize + hello_body_len;
      std::size_t sent = 0;
      bool write_ok = true;
      while (sent < total_hello) {
        auto [wec, wn] = co_await slot->socket.async_write_some(
            boost::asio::buffer(hello.data() + sent, total_hello - sent),
            boost::asio::bind_cancellation_slot(hs_cancel->AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
        if (wec || wn == 0) {
          write_ok = false;
          break;
        }
        sent += wn;
      }

      std::array<uint8_t, 256> rbuf{};
      std::size_t got = 0;
      std::size_t resp_len = 0;
      while (write_ok && got < kTlsHeaderSize) {
        auto [rec, rn] = co_await slot->socket.async_read_some(
            boost::asio::buffer(rbuf.data() + got, rbuf.size() - got),
            boost::asio::bind_cancellation_slot(hs_cancel->AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
        if (rec || rn == 0) {
          write_ok = false;
          break;
        }
        got += rn;
      }
      if (write_ok) {
        if (rbuf[0] != kTlsContentTypeAppData || rbuf[1] != kTlsVersionMajor || rbuf[2] != kTlsVersionMinor) {
          write_ok = false;
        } else {
          resp_len = ReadU16BE(rbuf.data() + 3);
          if (resp_len < kServerAcceptMinLen || resp_len > kServerAcceptMaxLen) write_ok = false;
        }
      }
      while (write_ok && got < kTlsHeaderSize + resp_len) {
        auto [rec, rn] = co_await slot->socket.async_read_some(
            boost::asio::buffer(rbuf.data() + got, (kTlsHeaderSize + resp_len) - got),
            boost::asio::bind_cancellation_slot(hs_cancel->AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
        if (rec || rn == 0) {
          write_ok = false;
          break;
        }
        got += rn;
      }

      if (write_ok) {
        const uint8_t* sb = rbuf.data() + kTlsHeaderSize;
        const uint8_t s_ver = sb[0];
        const uint8_t s_cip = sb[1];
        const uint8_t* s_nonce = sb + 2;
        const uint8_t s_pad = sb[26];
        if (s_ver == kProtoVersion && s_cip == static_cast<uint8_t>(_Parent._Cfg.cipher) &&
            s_pad <= kMaxHandshakePad && resp_len == kServerAcceptMinLen + s_pad) {
          const std::size_t s_signed = 27 + s_pad;
          uint8_t expected[kHmacSize];
          HmacSha256(_Psk,
                     {AsBytes(kLabelS2C), std::span<const uint8_t>(c_nonce, kHandshakeNonceSize),
                      std::span<const uint8_t>(sb, s_signed)},
                     expected);
          if (ConstantTimeEq32(expected, sb + s_signed)) {
            uint8_t salt[kHandshakeNonceSize * 2];
            std::memcpy(salt, c_nonce, kHandshakeNonceSize);
            std::memcpy(salt + kHandshakeNonceSize, s_nonce, kHandshakeNonceSize);
            uint8_t key_mat[88];
            HkdfSha256(_Psk, salt, kLabelKeys, key_mat, sizeof(key_mat));
            slot->tx_aead.Init(_Parent._Cfg.cipher, true, key_mat + 0, key_mat + 32);   // C2S
            slot->rx_aead.Init(_Parent._Cfg.cipher, false, key_mat + 44, key_mat + 76); // S2C
            OPENSSL_cleanse(key_mat, sizeof(key_mat));

            const std::size_t consumed = kTlsHeaderSize + resp_len;
            if (got > consumed) {
              const std::size_t extra = got - consumed;
              std::memcpy(slot->in_buf.data(), rbuf.data() + consumed, extra);
              slot->in_len = extra;
            }
            hs_ok = true;
          }
        }
      }

      hs_cancel->Trigger();
      co_await fiber.Join(t_fib);
    }

    if (!hs_ok || _Service.value()._Stop.IsTriggered()) {
      CloseSlot(slot);
      ++_Reconnects;
      boost::asio::steady_timer t(_Parent._Io);
      t.expires_after(next_backoff());
      co_await t.async_wait(
          boost::asio::bind_cancellation_slot(_Service.value()._Stop.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
      continue;
    }

    // Connected & authenticated! Reset backoff and send immediate initial Ping for RTT baseline
    cur_backoff_ms = init_ms;
    slot->raw_fd = slot->socket.native_handle();
    const uint64_t now_ms = MonoMillis();
    slot->created_ms = slot->last_rx_ms = slot->last_tx_ms = now_ms;
    slot->ready = true;

    uint8_t ping_ts[8];
    WriteU64BE(ping_ts, MonoNanos());
    EnqueueControlFrame(slot, FrameType::kPing, ping_ts);

    co_await SlotReadLoop(slot);
    CloseSlot(slot);

    if (!_Service.value()._Stop.IsTriggered()) {
      ++_Reconnects;
      boost::asio::steady_timer t(_Parent._Io);
      t.expires_after(std::chrono::milliseconds(220 + slot_idx * 35));
      co_await t.async_wait(
          boost::asio::bind_cancellation_slot(_Service.value()._Stop.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
    }
  }
}

void TcpPool::Channel::SealStagedToPending(ConnSlot& slot) {
  if (slot.stage_pkts == 0 || slot.stage_len <= 1) return;
  const std::size_t wire_need = TcpPoolProto::kTlsHeaderSize + slot.stage_len + slot.tx_aead.Overhead();
  const std::size_t old_sz = slot.tx_pending.size();
  slot.tx_pending.resize(old_sz + wire_need);
  const std::size_t written = slot.tx_aead.SealRecord(slot.stage_buf.data(), slot.stage_len,
                                                      slot.tx_pending.data() + old_sz);
  slot.tx_pending.resize(old_sz + written);
  slot.stage_len = 1;
  slot.stage_pkts = 0;
  ++_TxRecords;
}

void TcpPool::Channel::FlushSlotNow(const std::shared_ptr<ConnSlot>& slot) {
  if (!slot || slot->closed || slot->raw_fd < 0) return;
  SealStagedToPending(*slot);

  // Strict single-writer invariant: while SlotDrainWriteLoop is active, it exclusively
  // owns socket writes and tx_inflight; newly sealed records stay in tx_pending!
  if (slot->writer_active || slot->tx_pending.empty()) {
    return;
  }

  std::size_t off = 0;
  const std::size_t total = slot->tx_pending.size();
  while (off < total) {
    ssize_t w = ::send(slot->raw_fd, slot->tx_pending.data() + off, total - off,
                       MSG_NOSIGNAL | MSG_DONTWAIT);
    if (w > 0) {
      const auto wz = static_cast<std::size_t>(w);
      off += wz;
      slot->cached_unsent += static_cast<int>(wz);
      slot->bytes_since_ioctl += wz;
      slot->last_tx_ms = TcpPoolProto::MonoMillis();
    } else if (w < 0 && errno == EINTR) {
      continue;
    } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (_WorkFiber && _Service.has_value() && !_Service.value()._Stop.IsTriggered()) {
        std::swap(slot->tx_inflight, slot->tx_pending);
        slot->inflight_off = off;
        slot->tx_pending.clear();
        slot->writer_active = true;
        ReapFinishedFibers(*_WorkFiber, _DynamicFibers);
        _DynamicFibers.push_back(_WorkFiber->Spawn(
            std::format("TcpPool:SlotDrainWrite:{}", ++_FiberSeq),
            [this, slot]() -> Omni::Fiber::Coroutine<void> {
              co_await SlotDrainWriteLoop(slot);
            }));
      } else {
        CloseSlot(slot);
      }
      return;
    } else {
      CloseSlot(slot);
      return;
    }
  }
  slot->tx_pending.clear();
}

Omni::Fiber::Coroutine<void> TcpPool::Channel::SlotDrainWriteLoop(std::shared_ptr<ConnSlot> slot) {
  while (!slot->closed && !_Service.value()._Stop.IsTriggered()) {
    while (slot->inflight_off < slot->tx_inflight.size()) {
      auto [ec, wn] = co_await slot->socket.async_write_some(
          boost::asio::buffer(slot->tx_inflight.data() + slot->inflight_off,
                              slot->tx_inflight.size() - slot->inflight_off),
          boost::asio::bind_cancellation_slot(slot->slot_cancel.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
      if (ec) {
        if (ec == boost::asio::error::would_block || ec == boost::asio::error::try_again) continue;
        slot->writer_active = false;
        CloseSlot(slot);
        co_return;
      }
      if (wn == 0) {
        slot->writer_active = false;
        CloseSlot(slot);
        co_return;
      }
      slot->inflight_off += wn;
      slot->cached_unsent += static_cast<int>(wn);
      slot->bytes_since_ioctl += wn;
      slot->last_tx_ms = TcpPoolProto::MonoMillis();
    }

    slot->tx_inflight.clear();
    slot->inflight_off = 0;
    SealStagedToPending(*slot);
    if (slot->tx_pending.empty()) {
      slot->writer_active = false;
      co_return;
    }
    std::swap(slot->tx_inflight, slot->tx_pending);
  }
  slot->writer_active = false;
}

void TcpPool::Channel::ScheduleSlotFlush(const std::shared_ptr<ConnSlot>& slot) {
  if (slot->flush_posted || slot->closed) return;
  slot->flush_posted = true;
  std::weak_ptr<ServiceBase> weak_self = this->weak_from_this();
  boost::asio::post(_Parent._Io, [weak_self, this, slot]() {
    slot->flush_posted = false;
    auto locked = weak_self.lock();
    if (!locked || slot->closed) return;
    FlushSlotNow(slot);
  });
}

void TcpPool::Channel::EnqueueControlFrame(const std::shared_ptr<ConnSlot>& slot, TcpPoolProto::FrameType type,
                                           std::span<const uint8_t> body) {
  if (!slot || slot->closed || !slot->ready) return;
  SealStagedToPending(*slot);

  std::array<uint8_t, 64> plain{};
  if (1 + body.size() > plain.size()) return;
  plain[0] = static_cast<uint8_t>(type);
  if (!body.empty()) std::memcpy(plain.data() + 1, body.data(), body.size());

  const std::size_t wire_need = TcpPoolProto::kTlsHeaderSize + 1 + body.size() + slot->tx_aead.Overhead();
  if (slot->tx_pending.size() + wire_need <= kWireOutBufCap) {
    const std::size_t old_sz = slot->tx_pending.size();
    slot->tx_pending.resize(old_sz + wire_need);
    const std::size_t written = slot->tx_aead.SealRecord(plain.data(), 1 + body.size(),
                                                         slot->tx_pending.data() + old_sz);
    slot->tx_pending.resize(old_sz + written);
    ++_TxRecords;
    FlushSlotNow(slot);
  }
}

bool TcpPool::Channel::EnqueuePacketInternal(std::span<const uint8_t> payload) {
  using namespace TcpPoolProto;
  if (payload.empty() || payload.size() > 65535) return true;

  // Gather active healthy slots
  std::array<ConnSlot*, 64> ready_ptrs{};
  std::array<std::size_t, 64> ready_indices{};
  std::size_t ready_cnt = 0;
  for (std::size_t i = 0; i < _Slots.size() && ready_cnt < ready_ptrs.size(); ++i) {
    auto& s = _Slots[i];
    if (s && s->ready && !s->closed && !s->draining && !s->stalled) {
      ready_ptrs[ready_cnt] = s.get();
      ready_indices[ready_cnt] = i;
      ++ready_cnt;
    }
  }
  // Fallback: if all slots marked stalled, consider any ready non-closed slot
  if (ready_cnt == 0) {
    for (std::size_t i = 0; i < _Slots.size() && ready_cnt < ready_ptrs.size(); ++i) {
      auto& s = _Slots[i];
      if (s && s->ready && !s->closed && !s->draining) {
        ready_ptrs[ready_cnt] = s.get();
        ready_indices[ready_cnt] = i;
        ++ready_cnt;
      }
    }
  }
  if (ready_cnt == 0) {
    return true; // Drop silently while disconnected so TUN never blocks
  }

  const auto fc = ClassifyIpPacket(payload.data(), payload.size());
  const int max_unsent = fc.is_priority
                             ? _Cfg.prio_max_unsent
                             : ((fc.l4_proto == 6) ? _Cfg.tcp_max_unsent : _Cfg.udp_max_unsent);
  const std::size_t max_ubuf = fc.is_priority ? (kWireOutBufCap - 8192) : (kWireOutBufCap - 32768);

  std::shared_ptr<ConnSlot> chosen;

  if (_Cfg.affinity == TcpPoolAffinity::kFiveTuple) {
    const std::size_t p_ord = fc.hash % ready_cnt;
    ConnSlot* pc = ready_ptrs[p_ord];
    const int p_unsent = pc->EstimateUnsent();
    const int p_cap = (fc.l4_proto == 17 && !fc.is_priority) ? _Cfg.udp_spillover : max_unsent;
    if (pc->pending_user_bytes() + 32 + payload.size() <= max_ubuf && p_unsent <= p_cap) {
      chosen = _Slots[ready_indices[p_ord]];
    } else if (fc.l4_proto != 6) {
      // Spillover for non-TCP (e.g. heavy single-flow UDP)
      uint64_t best_score = UINT64_MAX;
      for (std::size_t r = 0; r < ready_cnt; ++r) {
        const std::size_t ord = (_RrCursor + r) % ready_cnt;
        ConnSlot* c = ready_ptrs[ord];
        const int u = c->EstimateUnsent();
        if (c->pending_user_bytes() + 32 + payload.size() > max_ubuf || u > max_unsent) continue;
        const uint64_t score = static_cast<uint64_t>(c->out_avail()) * 8ULL +
                               static_cast<uint64_t>(u) + (c->rtt_us / 4ULL);
        if (score < best_score) {
          best_score = score;
          chosen = _Slots[ready_indices[ord]];
        }
      }
      _RrCursor = (_RrCursor + 1) % ready_cnt;
    }
  } else if (_Cfg.affinity == TcpPoolAffinity::kLeastUnsent) {
    uint64_t best_score = UINT64_MAX;
    for (std::size_t r = 0; r < ready_cnt; ++r) {
      const std::size_t ord = (_RrCursor + r) % ready_cnt;
      ConnSlot* c = ready_ptrs[ord];
      const int u = c->EstimateUnsent();
      if (c->pending_user_bytes() + 32 + payload.size() > max_ubuf || u > max_unsent) continue;
      const uint64_t score = static_cast<uint64_t>(c->out_avail()) * 8ULL + static_cast<uint64_t>(u);
      if (score < best_score) {
        best_score = score;
        chosen = _Slots[ready_indices[ord]];
      }
    }
    _RrCursor = (_RrCursor + 1) % ready_cnt;
  } else {
    for (std::size_t r = 0; r < ready_cnt; ++r) {
      const std::size_t ord = (_RrCursor + r) % ready_cnt;
      ConnSlot* c = ready_ptrs[ord];
      if (c->pending_user_bytes() + 32 + payload.size() <= max_ubuf && c->EstimateUnsent() <= max_unsent) {
        chosen = _Slots[ready_indices[ord]];
        _RrCursor = (ord + 1) % ready_cnt;
        break;
      }
    }
  }

  if (!chosen) {
    if (fc.l4_proto == 6) ++_AqmDropsTcp;
    else ++_AqmDropsUdp;
    return true; // Clean AQM tail-drop; outer TCP socket stays healthy
  }

  // Coalesce into chosen slot's plaintext staging buffer (Super-Record)
  if (chosen->stage_len + 2 + payload.size() > 1 + kMaxCoalescePlain) {
    FlushSlotNow(chosen);
    if (chosen->closed) return true;
  }

  WriteU16BE(chosen->stage_buf.data() + chosen->stage_len, static_cast<uint16_t>(payload.size()));
  std::memcpy(chosen->stage_buf.data() + chosen->stage_len + 2, payload.data(), payload.size());
  chosen->stage_len += 2 + payload.size();
  ++chosen->stage_pkts;

  ++_TxPackets;
  _TxBytes += payload.size();

  if (chosen->stage_len >= 10800 || chosen->stage_pkts >= 8) {
    FlushSlotNow(chosen);
  } else {
    ScheduleSlotFlush(chosen);
  }
  return true;
}

bool TcpPool::Channel::TryWriteSync(Packet& p, ErrorCode& ec) {
  EnqueuePacketInternal(p.Data());
  ec = ErrorCode{};
  return true;
}

Omni::Fiber::Coroutine<ErrorCode> TcpPool::Channel::Write(Packet& p, Cancel& c) {
  if (c.IsTriggered()) {
    co_return ErrorCode{AppErrorCategory::kOperationAborted, kAppError};
  }
  EnqueuePacketInternal(p.Data());
  co_return ErrorCode{};
}

Omni::Fiber::Coroutine<ErrorCode> TcpPool::Channel::WriteBatch(std::vector<Packet>& pkts, Cancel& c) {
  if (c.IsTriggered()) {
    co_return ErrorCode{AppErrorCategory::kOperationAborted, kAppError};
  }
  for (auto& p : pkts) {
    EnqueuePacketInternal(p.Data());
  }
  for (const auto& s : _Slots) {
    if (s && s->ready && !s->closed && s->stage_pkts > 0) {
      FlushSlotNow(s);
    }
  }
  co_return ErrorCode{};
}

void TcpPool::Channel::DeliverRxPacket(uint8_t* data, std::size_t len) {
  ++_RxPackets;
  _RxBytes += len;

  if (_DirectRawRx) {
    _DirectRawRx(data, len);
    return;
  }

  if (_RxQueue.size() >= kMaxRxQueuePackets) {
    _RxQueue.pop_front();
  }
  Packet pkt(len);
  std::memcpy(pkt.Data().data(), data, len);
  _RxQueue.push_back(std::move(pkt));

  if (_RxWaiter) {
    auto w = std::exchange(_RxWaiter, nullptr);
    w->Fire();
  }
}

ErrorCode TcpPool::Channel::TryRead(Packet& p) {
  if (_RxQueue.empty()) {
    return ErrorCode{AppErrorCategory::kOperationAborted, kAppError};
  }
  p = std::move(_RxQueue.front());
  _RxQueue.pop_front();
  return ErrorCode{};
}

Omni::Fiber::Coroutine<ErrorCode> TcpPool::Channel::Read(Packet& p, Cancel& c) {
  while (_RxQueue.empty()) {
    if (c.IsTriggered() || _Service.value()._Stop.IsTriggered()) {
      co_return ErrorCode{AppErrorCategory::kOperationAborted, kAppError};
    }
    auto waiter = std::make_shared<Omni::Fiber::Event<>>();
    _RxWaiter = waiter;
    co_await Omni::Fiber::Select(
        Omni::Fiber::SelectPair(c.GetFiberCancelEvent(), []() {}),
        Omni::Fiber::SelectPair(_Service.value()._Stop.GetFiberCancelEvent(), []() {}),
        Omni::Fiber::SelectPair(*waiter, []() {}));
    if (_RxWaiter == waiter) {
      _RxWaiter.reset();
    }
  }
  p = std::move(_RxQueue.front());
  _RxQueue.pop_front();
  co_return ErrorCode{};
}

Omni::Fiber::Coroutine<void> TcpPool::Channel::SlotReadLoop(std::shared_ptr<ConnSlot> slot) {
  using namespace TcpPoolProto;
  std::vector<uint8_t> plain_buf(kMaxTlsRecordPayload);

  auto parse_records = [&]() -> bool {
    while (slot->in_avail() >= kTlsHeaderSize) {
      const uint8_t* hdr = slot->in_buf.data() + slot->in_off;
      if (hdr[0] != kTlsContentTypeAppData || hdr[1] != kTlsVersionMajor || hdr[2] != kTlsVersionMinor) {
        return false;
      }
      const std::size_t rlen = ReadU16BE(hdr + 3);
      if (rlen > kMaxTlsRecordPayload) {
        return false;
      }
      if (slot->in_avail() < kTlsHeaderSize + rlen) {
        break;
      }
      const uint8_t* body = hdr + kTlsHeaderSize;
      if (rlen > 0) {
        std::size_t plen = 0;
        if (!slot->rx_aead.OpenRecord(hdr, body, rlen, plain_buf.data(), plen) || plen == 0) {
          BOOST_LOG_TRIVIAL(warning) << GetName() << " AEAD authentication failed on slot " << slot->slot_idx;
          return false;
        }
        ++_RxRecords;
        const auto ftype = static_cast<FrameType>(plain_buf[0]);
        if (ftype == FrameType::kDataBatch) {
          std::size_t off = 1;
          while (off + 2 <= plen) {
            const uint16_t sub_len = ReadU16BE(plain_buf.data() + off);
            off += 2;
            if (off + sub_len > plen) return false;
            if (sub_len > 0) {
              DeliverRxPacket(plain_buf.data() + off, sub_len);
            }
            off += sub_len;
          }
          if (off != plen) return false;
        } else if (ftype == FrameType::kPing && plen >= 9) {
          EnqueueControlFrame(slot, FrameType::kPong, std::span<const uint8_t>(plain_buf.data() + 1, 8));
        } else if (ftype == FrameType::kPong && plen >= 9) {
          const uint64_t sent_ns = ReadU64BE(plain_buf.data() + 1);
          const uint64_t now_ns = MonoNanos();
          if (now_ns >= sent_ns) {
            slot->rtt_us = (now_ns - sent_ns) / 1000ULL;
            slot->stalled = false;
          }
        } else if (ftype == FrameType::kGoAway) {
          slot->draining = true;
        }
      }
      slot->in_off += kTlsHeaderSize + rlen;
    }
    if (slot->in_off == slot->in_len) {
      slot->in_off = slot->in_len = 0;
    }
    return true;
  };

  // Parse any pipelined bytes already present from handshake
  if (slot->in_avail() > 0 && !parse_records()) {
    CloseSlot(slot);
    co_return;
  }

  while (!slot->closed && !_Service.value()._Stop.IsTriggered()) {
    if (slot->in_off > 0 && (slot->in_buf.size() - slot->in_len < 32768)) {
      const std::size_t av = slot->in_avail();
      if (av > 0) std::memmove(slot->in_buf.data(), slot->in_buf.data() + slot->in_off, av);
      slot->in_off = 0;
      slot->in_len = av;
    }
    if (slot->in_len == slot->in_buf.size()) {
      break;
    }

    auto [ec, rn] = co_await slot->socket.async_read_some(
        boost::asio::buffer(slot->in_buf.data() + slot->in_len, slot->in_buf.size() - slot->in_len),
        boost::asio::bind_cancellation_slot(slot->slot_cancel.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
    if (ec || rn == 0) {
      break;
    }
    slot->in_len += rn;
    slot->last_rx_ms = MonoMillis();
    if (!parse_records()) {
      break;
    }
  }
  CloseSlot(slot);
}

Omni::Fiber::Coroutine<void> TcpPool::Channel::MaintenanceLoop() {
  using namespace TcpPoolProto;
  boost::asio::steady_timer timer(_Parent._Io);

  while (!_Service.value()._Stop.IsTriggered()) {
    timer.expires_after(std::chrono::milliseconds(1000));
    auto [ec] = co_await timer.async_wait(
        boost::asio::bind_cancellation_slot(_Service.value()._Stop.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
    if (ec || _Service.value()._Stop.IsTriggered()) break;

    const uint64_t now = MonoMillis();
    uint64_t min_rtt = UINT64_MAX;
    std::size_t ready_count = 0;
    for (const auto& s : _Slots) {
      if (s && s->ready && !s->closed) {
        ++ready_count;
        if (s->rtt_us > 0 && s->rtt_us < min_rtt) min_rtt = s->rtt_us;
      }
    }

    for (const auto& s : _Slots) {
      if (!s || s->closed || !s->ready) continue;

      // Dead connection timeout
      if (now - s->last_rx_ms > _Cfg.timeout_ms) {
        BOOST_LOG_TRIVIAL(warning) << GetName() << " slot " << s->slot_idx << " rx timeout ("
                                   << (now - s->last_rx_ms) << "ms), closing";
        CloseSlot(s);
        continue;
      }

      // Optional staggered zero-downtime connection rotation
      if (_Cfg.rotate_sec > 0 && _PeerResolver && ready_count >= 2) {
        const uint64_t max_age_ms = static_cast<uint64_t>(_Cfg.rotate_sec) * 1000ULL + s->slot_idx * 17000ULL;
        if (!s->draining && now - s->created_ms > max_age_ms) {
          EnqueueControlFrame(s, FrameType::kGoAway);
          s->draining = true;
        }
        if (s->draining && s->RefreshUnsent() == 0 && s->out_avail() == 0) {
          CloseSlot(s);
          continue;
        }
      }

      // Refresh kernel SIOCOUTQNSD and detect single-path RTO stall
      const int u = s->RefreshUnsent();
      if (u > 65536 && u >= s->last_maint_unsent && (now - s->last_rx_ms > _Cfg.stall_min_ms)) {
        if (s->unsent_stuck_since_ms == 0) s->unsent_stuck_since_ms = now;
        if (ready_count >= 2 && (now - s->unsent_stuck_since_ms >= _Cfg.stall_min_ms)) {
          s->stalled = true;
        }
      } else {
        s->unsent_stuck_since_ms = 0;
        if (min_rtt < UINT64_MAX && s->rtt_us > min_rtt * 4ULL && s->rtt_us > 250000ULL && ready_count >= 2) {
          s->stalled = true;
        } else {
          s->stalled = false;
        }
      }
      s->last_maint_unsent = u;

      // Periodic encrypted Ping for keepalive + live per-socket RTT telemetry
      if (now - s->last_tx_ms >= _Cfg.keepalive_ms || now - s->last_rx_ms >= _Cfg.keepalive_ms) {
        uint8_t ts[8];
        WriteU64BE(ts, MonoNanos());
        EnqueueControlFrame(s, FrameType::kPing, ts);
      }
    }

    if (!_PeerResolver) {
      std::erase_if(_Slots, [](const std::shared_ptr<ConnSlot>& s) { return !s || s->closed; });
    }
    if (_WorkFiber) {
      ReapFinishedFibers(*_WorkFiber, _DynamicFibers);
    }
  }
}

TcpPoolStatsSnapshot TcpPool::Channel::GetStatsSnapshot() const noexcept {
  TcpPoolStatsSnapshot st;
  st.tx_packets = _TxPackets;
  st.rx_packets = _RxPackets;
  st.tx_bytes = _TxBytes;
  st.rx_bytes = _RxBytes;
  st.tx_records = _TxRecords;
  st.rx_records = _RxRecords;
  st.aqm_drops_tcp = _AqmDropsTcp;
  st.aqm_drops_udp = _AqmDropsUdp;
  st.auth_failures = _Parent.AuthFailures();
  st.tarpit_activations = _Parent.TarpitActivations();
  st.reconnects = _Reconnects;

  uint64_t min_r = UINT64_MAX, max_r = 0;
  for (const auto& s : _Slots) {
    if (s && s->ready && !s->closed && !s->draining) {
      ++st.ready_conns;
      if (s->rtt_us > 0) {
        min_r = std::min(min_r, s->rtt_us);
        max_r = std::max(max_r, s->rtt_us);
      }
    }
  }
  st.min_rtt_us = (min_r == UINT64_MAX) ? 0 : min_r;
  st.max_rtt_us = max_r;
  return st;
}

} // namespace gh
