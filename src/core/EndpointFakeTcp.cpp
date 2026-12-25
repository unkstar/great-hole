#include "EndpointFakeTcp.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <boost/log/trivial.hpp>

#include "Asio.hpp"
#include "GetCurrentFiber.hpp"
#include "Select.hpp"

namespace gh {

namespace {

constexpr uint16_t kSynUnscaledWindow = 64240;
constexpr uint8_t kOurWindowScale = 10;
constexpr uint16_t kEstScaledWindowField = 16384; // 16384 << 10 = 16,777,216 (16 MB)
constexpr uint32_t kAdvertisedWindowBytes = static_cast<uint32_t>(kEstScaledWindowField) << kOurWindowScale;

constexpr std::size_t kAeadLenFieldSize = 2;
constexpr std::size_t kMaxPlainFrameLen = FakeTcpWire::kMaxTcpSegPayload - kAeadLenFieldSize - TcpPoolProto::kAeadTagSize; // 1382
constexpr std::size_t kMaxInnerPayloadLen = kMaxPlainFrameLen - 1; // 1381

constexpr std::size_t kMaxAppTxQueuePkts = 6144; // ~7.5 MB headroom for 2.89x BBR Startup @ 230M/62ms
constexpr std::size_t kMaxUdpTxQueuePkts = 1536; // ~1.9 MB AQM tail-drop ceiling for raw inner UDP
constexpr std::size_t kMaxRxQueuePkts = 4096;
constexpr std::size_t kMaxFreeSegPool = 2048;
constexpr double kMaxPacingBurstBytes = 262144.0;
constexpr uint32_t kUdpSpilloverBytes = 1310720u;
constexpr uint32_t kFecSpilloverBytes = 3u * 1024u * 1024u;

constexpr uint8_t kFrameData = 0x01;
constexpr uint8_t kFramePing = 0x02;
constexpr uint8_t kFramePong = 0x03;

constexpr std::string_view kLabelC2S = "GH-FAKETCP-v1-C2S";
constexpr std::string_view kLabelS2C = "GH-FAKETCP-v1-S2C";
constexpr std::string_view kLabelKeys = "GH-FAKETCP-v1-KEYS";

inline std::span<const uint8_t> AsBytes(std::string_view sv) noexcept {
  return {reinterpret_cast<const uint8_t*>(sv.data()), sv.size()};
}

uint32_t ParseIpv4HostOrder(const std::string& ip_str) {
  auto addr = boost::asio::ip::make_address_v4(ip_str);
  return addr.to_uint();
}

std::string FormatIpv4HostOrder(uint32_t ip) {
  return boost::asio::ip::address_v4(ip).to_string();
}

void ReapFinishedFibers(Omni::Fiber::Fiber& parent,
                        std::vector<std::shared_ptr<Omni::Fiber::Fiber>>& list) {
  std::erase_if(list, [&](const std::shared_ptr<Omni::Fiber::Fiber>& f) {
    if (f && f->IsFinished()) {
      try {
        parent.TryJoin(f);
      } catch (const std::exception& ex) {
        BOOST_LOG_TRIVIAL(warning) << "FakeTcp child fiber exception: " << ex.what();
      }
      return true;
    }
    return false;
  });
}

// Pre-keyed deterministic-offset AEAD session using only @OPENSSL_3.0.0 EVP symbols.
// Nonce = base_iv XOR uint64_be(rel_seq64); AAD = [uint16_be plain_len, uint64_be rel_seq64].
class OffsetAeadSession {
public:
  OffsetAeadSession() = default;
  ~OffsetAeadSession() { Reset(); }

  OffsetAeadSession(const OffsetAeadSession&) = delete;
  OffsetAeadSession& operator=(const OffsetAeadSession&) = delete;

  void Reset() noexcept {
    if (_Ctx) {
      EVP_CIPHER_CTX_free(_Ctx);
      _Ctx = nullptr;
    }
    OPENSSL_cleanse(_Iv.data(), _Iv.size());
    _Cipher = TcpPoolCipher::kNone;
  }

  void Init(TcpPoolCipher cipher, bool encrypt, const uint8_t key[TcpPoolProto::kAeadKeySize],
            const uint8_t iv[TcpPoolProto::kAeadIvSize]) {
    Reset();
    _Cipher = cipher;
    _Encrypt = encrypt;
    std::memcpy(_Iv.data(), iv, TcpPoolProto::kAeadIvSize);
    if (_Cipher == TcpPoolCipher::kNone) {
      return;
    }
    _Ctx = EVP_CIPHER_CTX_new();
    if (!_Ctx) {
      throw std::runtime_error("EVP_CIPHER_CTX_new failed");
    }
    const EVP_CIPHER* evp = (_Cipher == TcpPoolCipher::kAes256Gcm)
                                ? EVP_aes_256_gcm()
                                : EVP_chacha20_poly1305();
    int ok = _Encrypt ? EVP_EncryptInit_ex(_Ctx, evp, nullptr, nullptr, nullptr)
                      : EVP_DecryptInit_ex(_Ctx, evp, nullptr, nullptr, nullptr);
    if (ok != 1) {
      throw std::runtime_error("EVP_Init cipher failed");
    }
    if (EVP_CIPHER_CTX_ctrl(_Ctx, EVP_CTRL_AEAD_SET_IVLEN,
                            static_cast<int>(TcpPoolProto::kAeadIvSize), nullptr) != 1) {
      throw std::runtime_error("EVP_CTRL_AEAD_SET_IVLEN failed");
    }
    ok = _Encrypt ? EVP_EncryptInit_ex(_Ctx, nullptr, nullptr, key, nullptr)
                  : EVP_DecryptInit_ex(_Ctx, nullptr, nullptr, key, nullptr);
    if (ok != 1) {
      throw std::runtime_error("EVP_Init key failed");
    }
  }

  std::size_t Overhead() const noexcept {
    return (_Cipher == TcpPoolCipher::kNone) ? 0 : TcpPoolProto::kAeadTagSize;
  }

  // Writes [uint16_be plain_len][ciphertext][tag16] into dst. Returns total bytes written.
  std::size_t SealFrame(uint64_t rel_seq64, uint8_t frame_type, std::span<const uint8_t> inner, uint8_t* dst) {
    const std::size_t plain_len = 1 + inner.size();
    TcpPoolProto::WriteU16BE(dst, static_cast<uint16_t>(plain_len));

    if (_Cipher == TcpPoolCipher::kNone) {
      dst[2] = frame_type;
      if (!inner.empty()) {
        std::memcpy(dst + 3, inner.data(), inner.size());
      }
      return kAeadLenFieldSize + plain_len;
    }

    uint8_t nonce[TcpPoolProto::kAeadIvSize];
    uint8_t aad[10];
    MakeNonceAndAad(rel_seq64, static_cast<uint16_t>(plain_len), nonce, aad);

    if (EVP_EncryptInit_ex(_Ctx, nullptr, nullptr, nullptr, nonce) != 1) {
      throw std::runtime_error("EVP_EncryptInit nonce failed");
    }
    int len = 0;
    if (EVP_EncryptUpdate(_Ctx, nullptr, &len, aad, sizeof(aad)) != 1) {
      throw std::runtime_error("EVP_EncryptUpdate AAD failed");
    }
    int out1 = 0;
    if (EVP_EncryptUpdate(_Ctx, dst + kAeadLenFieldSize, &out1, &frame_type, 1) != 1) {
      throw std::runtime_error("EVP_EncryptUpdate type failed");
    }
    int out2 = 0;
    if (!inner.empty()) {
      if (EVP_EncryptUpdate(_Ctx, dst + kAeadLenFieldSize + out1, &out2,
                            inner.data(), static_cast<int>(inner.size())) != 1) {
        throw std::runtime_error("EVP_EncryptUpdate payload failed");
      }
    }
    int fin = 0;
    if (EVP_EncryptFinal_ex(_Ctx, dst + kAeadLenFieldSize + out1 + out2, &fin) != 1) {
      throw std::runtime_error("EVP_EncryptFinal failed");
    }
    if (EVP_CIPHER_CTX_ctrl(_Ctx, EVP_CTRL_AEAD_GET_TAG,
                            static_cast<int>(TcpPoolProto::kAeadTagSize),
                            dst + kAeadLenFieldSize + plain_len) != 1) {
      throw std::runtime_error("EVP_CTRL_AEAD_GET_TAG failed");
    }
    return kAeadLenFieldSize + plain_len + TcpPoolProto::kAeadTagSize;
  }

  bool OpenFrame(uint64_t rel_seq64, const uint8_t* src, std::size_t avail,
                 uint8_t& frame_type_out, uint8_t* plain_out, std::size_t& inner_len_out,
                 std::size_t& wire_consumed_out) noexcept {
    const std::size_t tag_len = Overhead();
    if (avail < kAeadLenFieldSize + 1 + tag_len) {
      return false;
    }
    const uint16_t plain_len = TcpPoolProto::ReadU16BE(src);
    if (plain_len < 1 || plain_len > kMaxPlainFrameLen) {
      return false;
    }
    const std::size_t wire_total = kAeadLenFieldSize + plain_len + tag_len;
    if (wire_total > avail) {
      return false;
    }

    if (_Cipher == TcpPoolCipher::kNone) {
      frame_type_out = src[2];
      inner_len_out = plain_len - 1;
      if (inner_len_out > 0) {
        std::memcpy(plain_out, src + 3, inner_len_out);
      }
      wire_consumed_out = wire_total;
      return true;
    }

    uint8_t nonce[TcpPoolProto::kAeadIvSize];
    uint8_t aad[10];
    MakeNonceAndAad(rel_seq64, plain_len, nonce, aad);

    if (EVP_DecryptInit_ex(_Ctx, nullptr, nullptr, nullptr, nonce) != 1) {
      return false;
    }
    int aad_out = 0;
    if (EVP_DecryptUpdate(_Ctx, nullptr, &aad_out, aad, sizeof(aad)) != 1) {
      return false;
    }
    std::array<uint8_t, kMaxPlainFrameLen> tmp{};
    int out_len = 0;
    if (EVP_DecryptUpdate(_Ctx, tmp.data(), &out_len, src + kAeadLenFieldSize,
                          static_cast<int>(plain_len)) != 1) {
      return false;
    }
    uint8_t tag_copy[TcpPoolProto::kAeadTagSize];
    std::memcpy(tag_copy, src + kAeadLenFieldSize + plain_len, TcpPoolProto::kAeadTagSize);
    if (EVP_CIPHER_CTX_ctrl(_Ctx, EVP_CTRL_AEAD_SET_TAG,
                            static_cast<int>(TcpPoolProto::kAeadTagSize), tag_copy) != 1) {
      return false;
    }
    int fin_len = 0;
    if (EVP_DecryptFinal_ex(_Ctx, tmp.data() + out_len, &fin_len) != 1) {
      return false;
    }
    frame_type_out = tmp[0];
    inner_len_out = plain_len - 1;
    if (inner_len_out > 0) {
      std::memcpy(plain_out, tmp.data() + 1, inner_len_out);
    }
    wire_consumed_out = wire_total;
    return true;
  }

private:
  void MakeNonceAndAad(uint64_t rel_seq64, uint16_t plain_len, uint8_t nonce[TcpPoolProto::kAeadIvSize],
                       uint8_t aad[10]) const noexcept {
    std::memcpy(nonce, _Iv.data(), TcpPoolProto::kAeadIvSize);
    uint8_t seq_be[8];
    TcpPoolProto::WriteU64BE(seq_be, rel_seq64);
    for (int i = 0; i < 8; ++i) {
      nonce[4 + i] ^= seq_be[i];
    }
    TcpPoolProto::WriteU16BE(aad, plain_len);
    std::memcpy(aad + 2, seq_be, 8);
  }

  EVP_CIPHER_CTX* _Ctx = nullptr;
  TcpPoolCipher _Cipher = TcpPoolCipher::kNone;
  bool _Encrypt = true;
  std::array<uint8_t, TcpPoolProto::kAeadIvSize> _Iv{};
};

enum class TcpPhase : uint8_t {
  kIdle = 0,
  kSynSent = 1,
  kSynRecv = 2,
  kEstablished = 3,
  kTarpit = 4,
  kClosed = 5,
};

struct TxSeg {
  uint32_t seq = 0;
  uint16_t len = 0;
  uint8_t flags = FakeTcpWire::kTcpPsh | FakeTcpWire::kTcpAck;
  uint8_t retx_count = 0;
  bool sacked = false;
  bool retx_queued = false;
  uint64_t first_tx_ms = 0;
  uint64_t last_tx_ms = 0;
  std::array<uint8_t, FakeTcpWire::kMaxTcpSegPayload> payload{};
};

} // namespace

struct FakeTcp::ConnState : public std::enable_shared_from_this<ConnState> {
  uint64_t flow_key = 0;
  bool is_server = false;
  std::size_t slot_idx = 0;
  uint16_t local_port = 0;
  uint32_t peer_ip = 0;
  uint16_t peer_port = 0;

  TcpPhase phase = TcpPhase::kIdle;
  bool auth_done = false;
  bool data_tx_ready = false;

  uint32_t iss = 0;
  uint32_t irs = 0;
  uint32_t snd_una = 0;
  uint32_t snd_nxt = 0;
  uint32_t rcv_nxt = 0;
  uint8_t peer_wscale = 10;

  uint32_t tx_data_base_seq32 = 0;
  uint64_t tx_rel_seq64 = 0;
  uint32_t rx_data_base_seq32 = 0;
  uint64_t rx_contig_rel64 = 0;

  uint32_t ts_recent = 0;
  uint64_t srtt_ms = 60;
  uint64_t min_rtt_ms = UINT64_MAX;
  uint64_t min_rtt_window_ms = 0;

  uint64_t created_ms = 0;
  uint64_t last_rx_ms = 0;
  uint64_t last_tx_ms = 0;
  uint64_t last_progress_ms = 0;
  uint64_t last_syn_tx_ms = 0;
  uint8_t syn_retries = 0;
  uint8_t rto_backoff = 0;
  uint64_t next_rto_deadline_ms = 0;
  uint64_t tarpit_deadline_ms = 0;
  uint64_t reconnect_after_ms = 0;

  // Handshake scratch state
  std::array<uint8_t, TcpPoolProto::kHandshakeNonceSize> client_nonce{};
  std::array<uint8_t, 256> hs_rx_buf{};
  std::size_t hs_rx_len = 0;

  OffsetAeadSession tx_aead;
  OffsetAeadSession rx_aead;

  // 8 MB unacknowledged TX history & prioritized hole-patching retransmission queue
  uint32_t inflight_bytes = 0;
  std::deque<std::unique_ptr<TxSeg>> unacked;
  std::deque<TxSeg*> retx_queue;
  std::vector<std::unique_ptr<TxSeg>> free_pool;

  // Out-of-order RX tracking & RFC 2018 SACK blocks
  std::vector<FakeTcpWire::SeqRange> ooo_ranges;
  std::array<FakeTcpWire::SeqRange, 3> recent_sacks{};
  std::size_t recent_sack_cnt = 0;

  bool ack_immediate = false;
  uint32_t rx_segs_since_ack = 0;
  uint64_t ack_deadline_ms = UINT64_MAX;

  std::weak_ptr<Channel> owner_channel;

  std::unique_ptr<TxSeg> AllocSeg() {
    if (!free_pool.empty()) {
      auto ptr = std::move(free_pool.back());
      free_pool.pop_back();
      *ptr = TxSeg{};
      return ptr;
    }
    return std::make_unique<TxSeg>();
  }

  void FreeSeg(std::unique_ptr<TxSeg> seg) {
    if (free_pool.size() < kMaxFreeSegPool) {
      free_pool.push_back(std::move(seg));
    }
  }

  void UpdateRttSample(uint64_t sample_ms, uint64_t now_ms) noexcept {
    if (sample_ms == 0) {
      sample_ms = 1;
    }
    if (sample_ms > 5000) {
      return;
    }
    if (min_rtt_ms == UINT64_MAX || sample_ms <= min_rtt_ms || (now_ms - min_rtt_window_ms > 60000)) {
      min_rtt_ms = sample_ms;
      min_rtt_window_ms = now_ms;
    }
    if (srtt_ms == 0) {
      srtt_ms = sample_ms;
    } else {
      srtt_ms = (srtt_ms * 7ULL + sample_ms) / 8ULL;
    }
  }

  uint64_t CurrentRtoMs() const noexcept {
    const uint64_t base = std::max<uint64_t>(110, (srtt_ms * 9ULL) / 5ULL);
    const uint64_t mult = 1ULL << std::min<uint8_t>(rto_backoff, 4);
    return std::min<uint64_t>(1500, base * mult);
  }
};

// ==================== FakeTcp ====================

FakeTcp::FakeTcp(boost::asio::io_context& io, FakeTcpConfig cfg)
    : _Io(io), _Cfg(std::move(cfg)), _LocalIp(ParseIpv4HostOrder(_Cfg.local_ip)),
      _TunDesc(io), _Rng(std::random_device{}()) {
  uint16_t rand_id = 0;
  TcpPoolProto::RandomBytes(reinterpret_cast<uint8_t*>(&rand_id), sizeof(rand_id));
  _NextIpId = rand_id;
}

FakeTcp::~FakeTcp() = default;

std::string FakeTcp::GetName() const {
  return std::format("FakeTcp:{}:{}:{}", _Cfg.tun_name.empty() ? "virt" : _Cfg.tun_name,
                     FormatIpv4HostOrder(_LocalIp), _Cfg.local_port);
}

bool FakeTcp::CheckAndRecordNonce(const uint8_t nonce[TcpPoolProto::kHandshakeNonceSize], uint64_t now_sec) {
  const uint64_t win = _Cfg.replay_window_sec;
  for (const auto& e : _ReplayRing) {
    if (e.ts_sec != 0 && now_sec <= e.ts_sec + win && e.ts_sec <= now_sec + win) {
      if (CRYPTO_memcmp(e.nonce.data(), nonce, TcpPoolProto::kHandshakeNonceSize) == 0) {
        return false;
      }
    }
  }
  auto& slot = _ReplayRing[_ReplayCursor];
  std::memcpy(slot.nonce.data(), nonce, TcpPoolProto::kHandshakeNonceSize);
  slot.ts_sec = now_sec;
  _ReplayCursor = (_ReplayCursor + 1) % _ReplayRing.size();
  return true;
}

uint16_t FakeTcp::AllocateClientPort() {
  std::uniform_int_distribution<uint16_t> dist(32768, 60999);
  for (int attempt = 0; attempt < 128; ++attempt) {
    const uint16_t p = dist(_Rng);
    if (p == _Cfg.local_port) {
      continue;
    }
    bool clash = false;
    for (const auto& [k, c] : _ConnMap) {
      if (c && c->local_port == p) {
        clash = true;
        break;
      }
    }
    if (!clash) {
      return p;
    }
  }
  return dist(_Rng);
}

void FakeTcp::RegisterConn(uint64_t key, const std::shared_ptr<ConnState>& conn) {
  conn->flow_key = key;
  _ConnMap[key] = conn;
}

void FakeTcp::UnregisterConn(uint64_t key, const ConnState* expected) {
  auto it = _ConnMap.find(key);
  if (it != _ConnMap.end() && (expected == nullptr || it->second.get() == expected)) {
    if (it->second && it->second->phase == TcpPhase::kTarpit && _ActiveTarpits > 0) {
      --_ActiveTarpits;
    }
    _ConnMap.erase(it);
  }
}

Omni::Fiber::Coroutine<ErrorCode> FakeTcp::DoStart() {
  if (_Cfg.tun_name.empty()) {
    co_return ErrorCode{};
  }
  int fd = ::open("/dev/net/tun", O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    co_return ErrorCode(errno, boost::system::system_category());
  }
  struct ifreq ifr{};
  std::strncpy(ifr.ifr_name, _Cfg.tun_name.c_str(), IFNAMSIZ - 1);
  ifr.ifr_flags = IFF_TUN | IFF_NO_PI;
  if (::ioctl(fd, TUNSETIFF, static_cast<void*>(&ifr)) < 0) {
    const int err = errno;
    ::close(fd);
    co_return ErrorCode(err, boost::system::system_category());
  }
  int sndbuf = 8 * 1024 * 1024;
  (void)::ioctl(fd, TUNSETSNDBUF, &sndbuf);
  _TunDesc.assign(fd);
  _TunDesc.non_blocking(true);
  _TunFd = fd;
  co_return ErrorCode{};
}

Omni::Fiber::Coroutine<void> FakeTcp::DoWork() {
  auto& fiber = co_await Omni::Fiber::GetCurrentFiber();
  _WorkFiber = &fiber;

  if (_TunFd >= 0) {
    fiber.Spawn("FakeTcp:TunReadLoop", [this]() -> Omni::Fiber::Coroutine<void> {
      co_await TunReadLoop();
    });
  }
  fiber.Spawn("FakeTcp:TickLoop", [this]() -> Omni::Fiber::Coroutine<void> {
    co_await TickLoop();
  });

  co_await _Service.value()._Stop.GetFiberCancelEvent();

  for (auto& ch : _Channels) {
    if (ch->GetState() == ServiceBase::State::kRunning || ch->GetState() == ServiceBase::State::kStarting) {
      co_await ch->Stop();
    }
  }
  _ConnMap.clear();
  _WireTxQueue.clear();

  if (_TunDesc.is_open()) {
    boost::system::error_code ec;
    _TunDesc.close(ec);
  }
  _TunFd = -1;

  co_await fiber.WaitAll();
  _DynamicFibers.clear();
  _WorkFiber = nullptr;
}

Omni::Fiber::Coroutine<ErrorCode> FakeTcp::DoGracefulStop() {
  _Channels.clear();
  co_return ErrorCode{};
}

Omni::Fiber::Coroutine<std::shared_ptr<FakeTcp::Channel>> FakeTcp::CreateChannel(
    std::vector<uint8_t> psk, FakeTcpChannelConfig chCfg) {
  if (psk.size() < 16) {
    throw std::invalid_argument("FakeTcp::CreateChannel: PSK must be at least 16 bytes");
  }
  auto ch = std::make_shared<Channel>(*this, std::move(psk), nullptr, chCfg);
  auto err = co_await ch->Start();
  if (err) {
    throw boost::system::system_error(err, "FakeTcp::Channel start failed");
  }
  _Channels.push_back(ch);
  co_return ch;
}

Omni::Fiber::Coroutine<std::shared_ptr<FakeTcp::Channel>> FakeTcp::CreateChannel(
    std::vector<uint8_t> psk, std::shared_ptr<ResolverEndpoint> resolver, FakeTcpChannelConfig chCfg) {
  if (psk.size() < 16) {
    throw std::invalid_argument("FakeTcp::CreateChannel: PSK must be at least 16 bytes");
  }
  auto ch = std::make_shared<Channel>(*this, std::move(psk), std::move(resolver), chCfg);
  auto err = co_await ch->Start();
  if (err) {
    throw boost::system::system_error(err, "FakeTcp::Channel start failed");
  }
  _Channels.push_back(ch);
  co_return ch;
}

void FakeTcp::InjectVirtualWirePacket(std::span<const uint8_t> raw_ipv4_pkt) {
  if (!_Service.has_value() || _Service.value()._Stop.IsTriggered()) {
    return;
  }
  HandleIncomingWirePacket(raw_ipv4_pkt);
}

void FakeTcp::SendWirePacket(std::span<const uint8_t> raw) {
  if (raw.empty()) {
    return;
  }
  if (_VirtualWireOut) {
    _VirtualWireOut(raw);
    return;
  }
  if (_TunFd < 0 || !_TunDesc.is_open()) {
    return;
  }
  if (_WireTxQueue.empty()) {
    ssize_t wn = ::write(_TunFd, raw.data(), raw.size());
    if (wn >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
      return;
    }
  }
  if (_WireTxQueue.size() < 2048) {
    _WireTxQueue.emplace_back(raw.begin(), raw.end());
    if (!_TunWriteActive && _WorkFiber && _Service.has_value() && !_Service.value()._Stop.IsTriggered()) {
      _TunWriteActive = true;
      ReapFinishedFibers(*_WorkFiber, _DynamicFibers);
      _DynamicFibers.push_back(_WorkFiber->Spawn(
          std::format("FakeTcp:TunWriteDrain:{}", ++_FiberSeq),
          [this]() -> Omni::Fiber::Coroutine<void> {
            co_await TunWriteDrainLoop();
          }));
    }
  }
}

Omni::Fiber::Coroutine<void> FakeTcp::TunWriteDrainLoop() {
  while (!_WireTxQueue.empty() && _TunFd >= 0 && _TunDesc.is_open() && !_Service.value()._Stop.IsTriggered()) {
    const auto& front = _WireTxQueue.front();
    ssize_t wn = ::write(_TunFd, front.data(), front.size());
    if (wn >= 0) {
      _WireTxQueue.pop_front();
      continue;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      auto [ec] = co_await _TunDesc.async_wait(
          boost::asio::posix::stream_descriptor::wait_write,
          boost::asio::bind_cancellation_slot(_Service.value()._Stop.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
      if (ec) {
        break;
      }
      continue;
    }
    _WireTxQueue.pop_front();
  }
  _TunWriteActive = false;
}

Omni::Fiber::Coroutine<void> FakeTcp::TunReadLoop() {
  std::array<uint8_t, 2048> buf{};
  boost::asio::steady_timer yield_timer(_Io);
  while (!_Service.value()._Stop.IsTriggered() && _TunFd >= 0 && _TunDesc.is_open()) {
    std::size_t batch = 0;
    while (batch < 256) {
      ssize_t n = ::read(_TunFd, buf.data(), buf.size());
      if (n > 0) {
        HandleIncomingWirePacket(std::span<const uint8_t>(buf.data(), static_cast<std::size_t>(n)));
        ++batch;
      } else if (n < 0 && errno == EINTR) {
        continue;
      } else {
        break;
      }
    }
    if (batch == 256) {
      // Yield briefly to io_context so microsecond pacing timers and inner TUN reads stay interleaved
      yield_timer.expires_after(std::chrono::microseconds(0));
      co_await yield_timer.async_wait(Omni::Fiber::AsioUseFiber);
      continue;
    }
    auto [ec] = co_await _TunDesc.async_wait(
        boost::asio::posix::stream_descriptor::wait_read,
        boost::asio::bind_cancellation_slot(_Service.value()._Stop.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
    if (ec) {
      if (ec == boost::asio::error::operation_aborted) {
        break;
      }
      continue;
    }
  }
}

void FakeTcp::SendTcpSegment(ConnState& conn, uint8_t flags, uint32_t seq, std::span<const uint8_t> payload,
                             bool include_sacks) {
  using namespace FakeTcpWire;
  const uint64_t now_ms = TcpPoolProto::MonoMillis();

  TcpBuildParams p;
  p.src_ip = _LocalIp;
  p.dst_ip = conn.peer_ip;
  p.src_port = conn.local_port;
  p.dst_port = conn.peer_port;
  p.seq = seq;
  p.ack = (flags & kTcpAck) ? conn.rcv_nxt : 0;
  p.flags = flags;
  p.ip_id = _NextIpId++;

  if (flags & kTcpSyn) {
    p.syn_opts = true;
    p.window = kSynUnscaledWindow;
    p.mss = 1460;
    p.wscale = kOurWindowScale;
    p.sack_perm = true;
  } else {
    p.syn_opts = false;
    p.window = kEstScaledWindowField;
    if (include_sacks && conn.recent_sack_cnt > 0) {
      p.sacks = std::span<const SeqRange>(conn.recent_sacks.data(), conn.recent_sack_cnt);
      if (auto ch = conn.owner_channel.lock()) {
        if (payload.empty()) {
          ++ch->_SackAcksSent;
        }
      }
    }
  }

  p.has_ts = true;
  p.ts_val = static_cast<uint32_t>(now_ms);
  p.ts_ecr = (flags & kTcpAck) ? conn.ts_recent : 0;
  p.payload = payload;

  std::array<uint8_t, kMaxWirePacketLen> wire{};
  const std::size_t wire_len = BuildIpv4TcpPacket(p, wire.data(), wire.size());
  if (wire_len > 0) {
    conn.last_tx_ms = now_ms;
    if (flags & kTcpAck) {
      conn.ack_immediate = false;
      conn.rx_segs_since_ack = 0;
      conn.ack_deadline_ms = UINT64_MAX;
    }
    SendWirePacket(std::span<const uint8_t>(wire.data(), wire_len));
  }
}

void FakeTcp::SendServerRst(const FakeTcpWire::ParsedTcpPacket& pkt) {
  using namespace FakeTcpWire;
  if (pkt.flags & kTcpRst) {
    return;
  }
  TcpBuildParams p;
  p.src_ip = _LocalIp;
  p.dst_ip = pkt.src_ip;
  p.src_port = pkt.dst_port;
  p.dst_port = pkt.src_port;
  p.window = 0;
  p.ip_id = _NextIpId++;
  p.has_ts = false;
  if (pkt.flags & kTcpAck) {
    p.seq = pkt.ack;
    p.ack = 0;
    p.flags = kTcpRst;
  } else {
    p.seq = 0;
    p.ack = pkt.seq + static_cast<uint32_t>(pkt.payload.size()) + ((pkt.flags & kTcpSyn) ? 1u : 0u);
    p.flags = kTcpRst | kTcpAck;
  }
  std::array<uint8_t, 128> wire{};
  const std::size_t wire_len = BuildIpv4TcpPacket(p, wire.data(), wire.size());
  if (wire_len > 0) {
    SendWirePacket(std::span<const uint8_t>(wire.data(), wire_len));
  }
}

void FakeTcp::HandleIncomingWirePacket(std::span<const uint8_t> raw) {
  using namespace FakeTcpWire;
  ParsedTcpPacket pkt;
  if (!ParseIpv4TcpPacket(raw, pkt, _Cfg.verify_checksum)) {
    return;
  }
  if (pkt.dst_ip != _LocalIp) {
    return;
  }

  const uint64_t key = MakeFlowKey(pkt.src_ip, pkt.src_port, pkt.dst_port);
  auto it = _ConnMap.find(key);
  if (it != _ConnMap.end() && it->second) {
    ProcessConnSegment(it->second, pkt);
    return;
  }

  // Server passive listener check
  if (_Cfg.local_port > 0 && pkt.dst_port == _Cfg.local_port) {
    if ((pkt.flags & (kTcpSyn | kTcpAck | kTcpRst)) == kTcpSyn) {
      HandleServerSyn(pkt);
    }
    // Silently ignore stray packets to unknown flow on server port (do not emit fingerprint RST)
  }
}

void FakeTcp::HandleServerSyn(const FakeTcpWire::ParsedTcpPacket& pkt) {
  using namespace FakeTcpWire;
  const uint64_t now_ms = TcpPoolProto::MonoMillis();

  // Bound total half-open / active server entries
  if (_ConnMap.size() >= _Cfg.max_server_conns * 2) {
    uint64_t oldest_key = 0;
    uint64_t oldest_rx = UINT64_MAX;
    for (const auto& [k, c] : _ConnMap) {
      if (c && c->is_server && (!c->auth_done || c->last_rx_ms < oldest_rx)) {
        oldest_rx = c->last_rx_ms;
        oldest_key = k;
        if (!c->auth_done) {
          break;
        }
      }
    }
    if (oldest_key != 0) {
      UnregisterConn(oldest_key, nullptr);
    }
  }

  auto conn = std::make_shared<ConnState>();
  conn->is_server = true;
  conn->local_port = _Cfg.local_port;
  conn->peer_ip = pkt.src_ip;
  conn->peer_port = pkt.src_port;
  conn->irs = pkt.seq;
  conn->rcv_nxt = pkt.seq + 1;
  TcpPoolProto::RandomBytes(reinterpret_cast<uint8_t*>(&conn->iss), sizeof(conn->iss));
  conn->snd_una = conn->iss;
  conn->snd_nxt = conn->iss + 1;
  conn->peer_wscale = pkt.has_wscale ? pkt.wscale : 0;
  if (pkt.has_ts) {
    conn->ts_recent = pkt.ts_val;
  }
  conn->created_ms = conn->last_rx_ms = conn->last_progress_ms = conn->last_syn_tx_ms = now_ms;
  conn->phase = TcpPhase::kSynRecv;

  RegisterConn(MakeFlowKey(pkt.src_ip, pkt.src_port, _Cfg.local_port), conn);
  SendTcpSegment(*conn, kTcpSyn | kTcpAck, conn->iss, {}, false);
}

void FakeTcp::ProcessConnSegment(const std::shared_ptr<ConnState>& conn,
                                 const FakeTcpWire::ParsedTcpPacket& pkt) {
  using namespace FakeTcpWire;
  const uint64_t now_ms = TcpPoolProto::MonoMillis();

  // Server receiving retransmitted SYN while in kSynRecv
  if (conn->is_server && conn->phase == TcpPhase::kSynRecv &&
      (pkt.flags & (kTcpSyn | kTcpAck | kTcpRst)) == kTcpSyn) {
    if (pkt.seq == conn->irs) {
      if (pkt.has_ts) {
        conn->ts_recent = pkt.ts_val;
      }
      conn->last_rx_ms = now_ms;
      SendTcpSegment(*conn, kTcpSyn | kTcpAck, conn->iss, {}, false);
    }
    return;
  }

  // Handle incoming RST (validate sequence is near rcv_nxt per RFC 5961 to defeat blind RST)
  if (pkt.flags & kTcpRst) {
    if (conn->phase == TcpPhase::kSynSent) {
      if ((pkt.flags & kTcpAck) && pkt.ack == conn->snd_nxt) {
        conn->phase = TcpPhase::kClosed;
        conn->reconnect_after_ms = now_ms + 300;
        UnregisterConn(conn->flow_key, conn.get());
      }
    } else if (SeqGe(pkt.seq, conn->rcv_nxt - 16384) && SeqLe(pkt.seq, conn->rcv_nxt + kAdvertisedWindowBytes)) {
      conn->phase = TcpPhase::kClosed;
      conn->reconnect_after_ms = now_ms + 250;
      UnregisterConn(conn->flow_key, conn.get());
    }
    return;
  }

  // Client waiting for SYN+ACK
  if (conn->phase == TcpPhase::kSynSent) {
    if ((pkt.flags & (kTcpSyn | kTcpAck)) == (kTcpSyn | kTcpAck) && pkt.ack == conn->iss + 1) {
      conn->irs = pkt.seq;
      conn->rcv_nxt = pkt.seq + 1;
      conn->snd_una = pkt.ack;
      conn->peer_wscale = pkt.has_wscale ? pkt.wscale : 0;
      if (pkt.has_ts) {
        conn->ts_recent = pkt.ts_val;
      }
      if (conn->syn_retries == 0 && now_ms >= conn->last_syn_tx_ms) {
        conn->UpdateRttSample(now_ms - conn->last_syn_tx_ms, now_ms);
      }
      conn->last_rx_ms = conn->last_progress_ms = now_ms;
      conn->phase = TcpPhase::kEstablished;

      // 1) Complete 3-way handshake with pure ACK
      SendTcpSegment(*conn, kTcpAck, conn->snd_nxt, {}, false);

      // 2) Immediately send mutual HMAC-SHA256 ClientHello as first reliable TCP data segment
      auto ch = conn->owner_channel.lock();
      if (!ch) {
        conn->phase = TcpPhase::kClosed;
        UnregisterConn(conn->flow_key, conn.get());
        return;
      }

      TcpPoolProto::RandomBytes(conn->client_nonce.data(), conn->client_nonce.size());
      uint8_t pad_byte = 0;
      TcpPoolProto::RandomBytes(&pad_byte, 1);
      const uint8_t pad_len = pad_byte & 0x3Fu;

      std::array<uint8_t, TcpPoolProto::kTlsHeaderSize + TcpPoolProto::kClientHelloMaxLen> hello{};
      const std::size_t body_len = TcpPoolProto::kClientHelloMinLen + pad_len;
      hello[0] = TcpPoolProto::kTlsContentTypeAppData;
      hello[1] = TcpPoolProto::kTlsVersionMajor;
      hello[2] = TcpPoolProto::kTlsVersionMinor;
      TcpPoolProto::WriteU16BE(hello.data() + 3, static_cast<uint16_t>(body_len));

      uint8_t* hb = hello.data() + TcpPoolProto::kTlsHeaderSize;
      hb[0] = TcpPoolProto::kProtoVersion;
      hb[1] = static_cast<uint8_t>(_Cfg.cipher);
      TcpPoolProto::WriteU16BE(hb + 2, static_cast<uint16_t>(conn->slot_idx));
      TcpPoolProto::WriteU64BE(hb + 4, TcpPoolProto::UnixSeconds());
      std::memcpy(hb + 12, conn->client_nonce.data(), conn->client_nonce.size());
      hb[36] = pad_len;
      if (pad_len > 0) {
        TcpPoolProto::RandomBytes(hb + 37, pad_len);
      }
      const std::size_t signed_len = 37 + pad_len;
      TcpPoolProto::HmacSha256(ch->_Psk, {AsBytes(kLabelC2S), std::span<const uint8_t>(hb, signed_len)},
                               hb + signed_len);

      const std::size_t total_hello = TcpPoolProto::kTlsHeaderSize + body_len;
      auto seg = conn->AllocSeg();
      seg->seq = conn->snd_nxt;
      seg->len = static_cast<uint16_t>(total_hello);
      seg->flags = kTcpPsh | kTcpAck;
      seg->first_tx_ms = seg->last_tx_ms = now_ms;
      std::memcpy(seg->payload.data(), hello.data(), total_hello);

      conn->snd_nxt += static_cast<uint32_t>(total_hello);
      conn->inflight_bytes += static_cast<uint32_t>(total_hello);
      conn->tx_data_base_seq32 = conn->snd_nxt;
      conn->tx_rel_seq64 = 0;
      conn->next_rto_deadline_ms = now_ms + conn->CurrentRtoMs();

      SendTcpSegment(*conn, seg->flags, seg->seq,
                     std::span<const uint8_t>(seg->payload.data(), seg->len), false);
      conn->unacked.push_back(std::move(seg));
    }
    return;
  }

  // Server completing 3-way handshake on 3rd ACK (or PSH+ACK carrying ClientHello!)
  if (conn->phase == TcpPhase::kSynRecv) {
    if ((pkt.flags & kTcpAck) && pkt.ack == conn->iss + 1) {
      conn->snd_una = pkt.ack;
      conn->phase = TcpPhase::kEstablished;
      conn->last_rx_ms = conn->last_progress_ms = now_ms;
      if (pkt.has_ts) {
        conn->ts_recent = pkt.ts_val;
      }
      if (conn->syn_retries == 0 && now_ms >= conn->last_syn_tx_ms) {
        conn->UpdateRttSample(now_ms - conn->last_syn_tx_ms, now_ms);
      }
      // Continue below if this packet also carries ClientHello payload!
    } else {
      return;
    }
  }

  if (conn->phase == TcpPhase::kTarpit) {
    // Drain probe payload quietly while keeping TCP ACK valid until tarpit_deadline_ms
    conn->last_rx_ms = now_ms;
    if (!pkt.payload.empty() && pkt.seq == conn->rcv_nxt && conn->hs_rx_len < 65536) {
      conn->rcv_nxt += static_cast<uint32_t>(pkt.payload.size());
      conn->hs_rx_len += pkt.payload.size();
      SendTcpSegment(*conn, kTcpAck, conn->snd_nxt, {}, false);
    }
    if (pkt.flags & kTcpFin) {
      conn->rcv_nxt += 1;
      SendTcpSegment(*conn, kTcpFin | kTcpAck, conn->snd_nxt, {}, false);
      conn->phase = TcpPhase::kClosed;
      UnregisterConn(conn->flow_key, conn.get());
    }
    return;
  }

  if (conn->phase != TcpPhase::kEstablished) {
    return;
  }

  conn->last_rx_ms = now_ms;
  if (pkt.has_ts && SeqLe(pkt.seq, conn->rcv_nxt + kAdvertisedWindowBytes)) {
    conn->ts_recent = pkt.ts_val;
  }

  // ==================== 1. Process Incoming ACK & SACKs ====================
  if (pkt.flags & kTcpAck) {
    if (SeqGt(pkt.ack, conn->snd_una) && SeqLe(pkt.ack, conn->snd_nxt)) {
      conn->snd_una = pkt.ack;
      conn->rto_backoff = 0;
      conn->last_progress_ms = now_ms;
      bool hole_healed = false;
      uint64_t newest_clean_tx_ms = 0;

      while (!conn->unacked.empty()) {
        auto& front = conn->unacked.front();
        if (SeqLe(front->seq + front->len, conn->snd_una)) {
          if (front->sacked || front->retx_count > 0) {
            hole_healed = true;
          } else {
            newest_clean_tx_ms = front->first_tx_ms;
          }
          if (conn->inflight_bytes >= front->len) {
            conn->inflight_bytes -= front->len;
          } else {
            conn->inflight_bytes = 0;
          }
          std::erase(conn->retx_queue, front.get());
          conn->FreeSeg(std::move(front));
          conn->unacked.pop_front();
        } else {
          break;
        }
      }

      // Sample cumulative-ACK RTT ONLY when no prior SACK/retransmit hole was just healed
      // (segments sitting behind a hole reflect hole recovery latency, not wire RTT!)
      if (!hole_healed && newest_clean_tx_ms > 0 && now_ms >= newest_clean_tx_ms) {
        conn->UpdateRttSample(now_ms - newest_clean_tx_ms, now_ms);
      }

      if (conn->unacked.empty()) {
        conn->next_rto_deadline_ms = 0;
      } else {
        conn->next_rto_deadline_ms = now_ms + conn->CurrentRtoMs();
      }

      if (conn->is_server && conn->auth_done && !conn->data_tx_ready &&
          SeqGe(conn->snd_una, conn->tx_data_base_seq32)) {
        conn->data_tx_ready = true;
      }
    }

    // SACK processing & high-priority exact-byte hole-patching trigger
    if (pkt.sack_count > 0 && !conn->unacked.empty()) {
      uint32_t max_sack_end = conn->snd_una;
      for (std::size_t i = 0; i < pkt.sack_count; ++i) {
        if (SeqGt(pkt.sacks[i].end, max_sack_end) && SeqLe(pkt.sacks[i].end, conn->snd_nxt)) {
          max_sack_end = pkt.sacks[i].end;
        }
      }

      if (SeqGt(max_sack_end, conn->snd_una)) {
        const uint64_t eff_srtt = (conn->min_rtt_ms < UINT64_MAX)
                                      ? std::min<uint64_t>(conn->srtt_ms, conn->min_rtt_ms * 2 + 40)
                                      : conn->srtt_ms;
        for (auto& seg_ptr : conn->unacked) {
          TxSeg& seg = *seg_ptr;
          const uint32_t seg_end = seg.seq + seg.len;
          if (SeqGe(seg.seq, max_sack_end)) {
            break;
          }
          if (!seg.sacked) {
            for (std::size_t i = 0; i < pkt.sack_count; ++i) {
              if (SeqLe(pkt.sacks[i].begin, seg.seq) && SeqGe(pkt.sacks[i].end, seg_end)) {
                // RFC 2018: sacks[0] is the block triggered by the newly arrived segment at the peer
                if (i == 0 && seg.retx_count == 0 && seg_end == pkt.sacks[0].end && now_ms >= seg.first_tx_ms) {
                  conn->UpdateRttSample(now_ms - seg.first_tx_ms, now_ms);
                }
                seg.sacked = true;
                std::erase(conn->retx_queue, &seg);
                seg.retx_queued = false;
                break;
              }
            }
          }
          if (!seg.sacked && !seg.retx_queued && SeqLt(seg_end, max_sack_end)) {
            const uint64_t elapsed = (now_ms >= seg.last_tx_ms) ? (now_ms - seg.last_tx_ms) : 0;
            bool should_patch = false;
            if (seg.retx_count == 0) {
              const uint32_t sack_span = max_sack_end - seg_end;
              const uint64_t min_first_wait = std::max<uint64_t>(12, eff_srtt / 2);
              should_patch = (sack_span >= 2400u) || (elapsed >= min_first_wait);
            } else {
              // RACK-style 1.25*eff_srtt guard prevents duplicate retransmit storms while allowing re-patching if lost!
              const uint64_t rack_wait = std::max<uint64_t>(35, eff_srtt + eff_srtt / 4);
              should_patch = (elapsed >= rack_wait);
            }
            if (should_patch) {
              seg.retx_queued = true;
              conn->retx_queue.push_back(&seg);
            }
          }
        }
      }
    }
  }

  // Flush any newly triggered hole-patching retransmissions immediately!
  while (!conn->retx_queue.empty()) {
    TxSeg* seg = conn->retx_queue.front();
    conn->retx_queue.pop_front();
    seg->retx_queued = false;
    if (seg->sacked || SeqLe(seg->seq + seg->len, conn->snd_una)) {
      continue;
    }
    ++seg->retx_count;
    seg->last_tx_ms = now_ms;
    SendTcpSegment(*conn, seg->flags, seg->seq,
                   std::span<const uint8_t>(seg->payload.data(), seg->len), true);
    if (auto ch = conn->owner_channel.lock()) {
      ++ch->_HolePatchRetransmits;
    }
  }

  // ==================== 2. Process Handshake Payload (Pre-Auth) ====================
  if (!conn->auth_done && !pkt.payload.empty()) {
    const uint32_t hs_base = conn->irs + 1;
    if (SeqLt(pkt.seq, hs_base) || pkt.seq != conn->rcv_nxt) {
      SendTcpSegment(*conn, kTcpAck, conn->snd_nxt, {}, false);
      return;
    }
    if (conn->hs_rx_len + pkt.payload.size() > conn->hs_rx_buf.size()) {
      ++_AuthFailures;
      conn->phase = TcpPhase::kClosed;
      UnregisterConn(conn->flow_key, conn.get());
      return;
    }
    std::memcpy(conn->hs_rx_buf.data() + conn->hs_rx_len, pkt.payload.data(), pkt.payload.size());
    conn->hs_rx_len += pkt.payload.size();
    conn->rcv_nxt += static_cast<uint32_t>(pkt.payload.size());

    if (conn->hs_rx_len < TcpPoolProto::kTlsHeaderSize) {
      SendTcpSegment(*conn, kTcpAck, conn->snd_nxt, {}, false);
      return;
    }

    const uint8_t* hdr = conn->hs_rx_buf.data();
    const uint16_t rec_len = TcpPoolProto::ReadU16BE(hdr + 3);
    const std::size_t min_len = conn->is_server ? TcpPoolProto::kClientHelloMinLen
                                                : TcpPoolProto::kServerAcceptMinLen;
    const std::size_t max_len = conn->is_server ? TcpPoolProto::kClientHelloMaxLen
                                                : TcpPoolProto::kServerAcceptMaxLen;

    bool bad = (hdr[0] != TcpPoolProto::kTlsContentTypeAppData ||
                hdr[1] != TcpPoolProto::kTlsVersionMajor ||
                hdr[2] != TcpPoolProto::kTlsVersionMinor ||
                rec_len < min_len || rec_len > max_len);

    if (!bad && conn->hs_rx_len < TcpPoolProto::kTlsHeaderSize + rec_len) {
      SendTcpSegment(*conn, kTcpAck, conn->snd_nxt, {}, false);
      return;
    }

    if (conn->is_server) {
      // Validate ClientHello & demultiplex to matching Channel
      std::shared_ptr<Channel> matched_ch;
      const uint8_t* body = hdr + TcpPoolProto::kTlsHeaderSize;
      uint16_t remote_slot = 0;
      const uint8_t* c_nonce = nullptr;

      if (!bad) {
        const uint8_t ver = body[0];
        const uint8_t cip = body[1];
        remote_slot = TcpPoolProto::ReadU16BE(body + 2);
        const uint64_t cli_ts = TcpPoolProto::ReadU64BE(body + 4);
        c_nonce = body + 12;
        const uint8_t pad_len = body[36];
        const uint64_t now_s = TcpPoolProto::UnixSeconds();
        const uint64_t diff_s = (now_s > cli_ts) ? (now_s - cli_ts) : (cli_ts - now_s);

        if (ver != TcpPoolProto::kProtoVersion || cip != static_cast<uint8_t>(_Cfg.cipher) ||
            pad_len > TcpPoolProto::kMaxHandshakePad ||
            rec_len != TcpPoolProto::kClientHelloMinLen + pad_len ||
            diff_s > _Cfg.replay_window_sec) {
          bad = true;
        } else {
          const std::size_t signed_len = 37 + pad_len;
          for (const auto& ch : _Channels) {
            uint8_t expected[TcpPoolProto::kHmacSize];
            TcpPoolProto::HmacSha256(ch->_Psk,
                                     {AsBytes(kLabelC2S), std::span<const uint8_t>(body, signed_len)},
                                     expected);
            if (TcpPoolProto::ConstantTimeEq32(expected, body + signed_len)) {
              matched_ch = ch;
              break;
            }
          }
          if (!matched_ch || !CheckAndRecordNonce(c_nonce, now_s)) {
            bad = true;
          }
        }
      }

      if (bad) {
        ++_AuthFailures;
        if (_ActiveTarpits < _Cfg.max_tarpit_conns && _Cfg.tarpit_max_ms > 0) {
          ++_ActiveTarpits;
          conn->phase = TcpPhase::kTarpit;
          std::uniform_int_distribution<uint32_t> dist(_Cfg.tarpit_min_ms,
                                                       std::max(_Cfg.tarpit_min_ms, _Cfg.tarpit_max_ms));
          conn->tarpit_deadline_ms = now_ms + dist(_Rng);
          SendTcpSegment(*conn, kTcpAck, conn->snd_nxt, {}, false);
        } else {
          SendTcpSegment(*conn, kTcpFin | kTcpAck, conn->snd_nxt, {}, false);
          conn->phase = TcpPhase::kClosed;
          UnregisterConn(conn->flow_key, conn.get());
        }
        return;
      }

      // Authenticated! Derive session keys via HKDF-SHA256 & send reliable ServerAccept
      uint8_t s_nonce[TcpPoolProto::kHandshakeNonceSize];
      TcpPoolProto::RandomBytes(s_nonce, sizeof(s_nonce));
      uint8_t s_pad_b = 0;
      TcpPoolProto::RandomBytes(&s_pad_b, 1);
      const uint8_t s_pad_len = s_pad_b & 0x3Fu;

      std::array<uint8_t, TcpPoolProto::kTlsHeaderSize + TcpPoolProto::kServerAcceptMaxLen> resp{};
      const std::size_t resp_body_len = TcpPoolProto::kServerAcceptMinLen + s_pad_len;
      resp[0] = TcpPoolProto::kTlsContentTypeAppData;
      resp[1] = TcpPoolProto::kTlsVersionMajor;
      resp[2] = TcpPoolProto::kTlsVersionMinor;
      TcpPoolProto::WriteU16BE(resp.data() + 3, static_cast<uint16_t>(resp_body_len));

      uint8_t* rb = resp.data() + TcpPoolProto::kTlsHeaderSize;
      rb[0] = TcpPoolProto::kProtoVersion;
      rb[1] = static_cast<uint8_t>(_Cfg.cipher);
      std::memcpy(rb + 2, s_nonce, sizeof(s_nonce));
      rb[26] = s_pad_len;
      if (s_pad_len > 0) {
        TcpPoolProto::RandomBytes(rb + 27, s_pad_len);
      }
      const std::size_t resp_signed_len = 27 + s_pad_len;
      TcpPoolProto::HmacSha256(
          matched_ch->_Psk,
          {AsBytes(kLabelS2C), std::span<const uint8_t>(c_nonce, TcpPoolProto::kHandshakeNonceSize),
           std::span<const uint8_t>(rb, resp_signed_len)},
          rb + resp_signed_len);

      uint8_t salt[TcpPoolProto::kHandshakeNonceSize * 2];
      std::memcpy(salt, c_nonce, TcpPoolProto::kHandshakeNonceSize);
      std::memcpy(salt + TcpPoolProto::kHandshakeNonceSize, s_nonce, TcpPoolProto::kHandshakeNonceSize);
      uint8_t key_mat[88];
      TcpPoolProto::HkdfSha256(matched_ch->_Psk, salt, kLabelKeys, key_mat, sizeof(key_mat));

      conn->slot_idx = remote_slot;
      conn->tx_aead.Init(_Cfg.cipher, true, key_mat + 44, key_mat + 76);  // S2C
      conn->rx_aead.Init(_Cfg.cipher, false, key_mat + 0, key_mat + 32);  // C2S
      OPENSSL_cleanse(key_mat, sizeof(key_mat));

      const uint32_t hello_wire_len = static_cast<uint32_t>(TcpPoolProto::kTlsHeaderSize + rec_len);
      conn->rx_data_base_seq32 = (conn->irs + 1) + hello_wire_len;
      conn->rcv_nxt = conn->rx_data_base_seq32;
      conn->rx_contig_rel64 = 0;

      const std::size_t total_resp = TcpPoolProto::kTlsHeaderSize + resp_body_len;
      auto seg = conn->AllocSeg();
      seg->seq = conn->snd_nxt;
      seg->len = static_cast<uint16_t>(total_resp);
      seg->flags = kTcpPsh | kTcpAck;
      seg->first_tx_ms = seg->last_tx_ms = now_ms;
      std::memcpy(seg->payload.data(), resp.data(), total_resp);

      conn->snd_nxt += static_cast<uint32_t>(total_resp);
      conn->inflight_bytes += static_cast<uint32_t>(total_resp);
      conn->tx_data_base_seq32 = conn->snd_nxt;
      conn->tx_rel_seq64 = 0;
      conn->next_rto_deadline_ms = now_ms + conn->CurrentRtoMs();
      conn->auth_done = true;
      conn->data_tx_ready = false; // Enabled once Client ACKs ServerAccept or sends first AEAD frame

      matched_ch->AttachServerConn(conn);
      SendTcpSegment(*conn, seg->flags, seg->seq,
                     std::span<const uint8_t>(seg->payload.data(), seg->len), false);
      conn->unacked.push_back(std::move(seg));
      return;
    } else {
      // Client validating ServerAccept
      auto ch = conn->owner_channel.lock();
      if (!ch) {
        conn->phase = TcpPhase::kClosed;
        UnregisterConn(conn->flow_key, conn.get());
        return;
      }

      const uint8_t* sb = hdr + TcpPoolProto::kTlsHeaderSize;
      if (!bad) {
        const uint8_t ver = sb[0];
        const uint8_t cip = sb[1];
        const uint8_t* s_nonce = sb + 2;
        const uint8_t s_pad = sb[26];
        if (ver != TcpPoolProto::kProtoVersion || cip != static_cast<uint8_t>(_Cfg.cipher) ||
            s_pad > TcpPoolProto::kMaxHandshakePad ||
            rec_len != TcpPoolProto::kServerAcceptMinLen + s_pad) {
          bad = true;
        } else {
          const std::size_t s_signed = 27 + s_pad;
          uint8_t expected[TcpPoolProto::kHmacSize];
          TcpPoolProto::HmacSha256(
              ch->_Psk,
              {AsBytes(kLabelS2C), conn->client_nonce, std::span<const uint8_t>(sb, s_signed)},
              expected);
          if (!TcpPoolProto::ConstantTimeEq32(expected, sb + s_signed)) {
            bad = true;
          } else {
            uint8_t salt[TcpPoolProto::kHandshakeNonceSize * 2];
            std::memcpy(salt, conn->client_nonce.data(), TcpPoolProto::kHandshakeNonceSize);
            std::memcpy(salt + TcpPoolProto::kHandshakeNonceSize, s_nonce, TcpPoolProto::kHandshakeNonceSize);
            uint8_t key_mat[88];
            TcpPoolProto::HkdfSha256(ch->_Psk, salt, kLabelKeys, key_mat, sizeof(key_mat));
            conn->tx_aead.Init(_Cfg.cipher, true, key_mat + 0, key_mat + 32);   // C2S
            conn->rx_aead.Init(_Cfg.cipher, false, key_mat + 44, key_mat + 76); // S2C
            OPENSSL_cleanse(key_mat, sizeof(key_mat));
          }
        }
      }

      if (bad) {
        ++_AuthFailures;
        conn->phase = TcpPhase::kClosed;
        conn->reconnect_after_ms = now_ms + 1000;
        UnregisterConn(conn->flow_key, conn.get());
        return;
      }

      const uint32_t accept_wire_len = static_cast<uint32_t>(TcpPoolProto::kTlsHeaderSize + rec_len);
      conn->rx_data_base_seq32 = (conn->irs + 1) + accept_wire_len;
      conn->rcv_nxt = conn->rx_data_base_seq32;
      conn->rx_contig_rel64 = 0;
      conn->auth_done = true;
      conn->data_tx_ready = true;

      // Immediately ACK ServerAccept (unblocking Server data_tx_ready) & drain any queued client packets
      conn->ack_immediate = true;
      ch->DrainChannelTx(now_ms);
      if (conn->ack_immediate) {
        SendTcpSegment(*conn, kTcpAck, conn->snd_nxt, {}, false);
      }
      return;
    }
  }

  // ==================== 3. Process Encrypted Data Segment (0-RTT OOO Delivery) ====================
  if (conn->auth_done && !pkt.payload.empty()) {
    auto ch = conn->owner_channel.lock();
    if (!ch) {
      return;
    }
    if (conn->is_server && !conn->data_tx_ready && SeqGe(pkt.seq, conn->rx_data_base_seq32)) {
      conn->data_tx_ready = true;
    }

    uint32_t seg_seq = pkt.seq;
    std::span<const uint8_t> pay = pkt.payload;
    const uint32_t seg_end = seg_seq + static_cast<uint32_t>(pay.size());

    // Case A: 100% duplicate below rcv_nxt
    if (SeqLe(seg_end, conn->rcv_nxt)) {
      SendTcpSegment(*conn, kTcpAck, conn->snd_nxt, {}, true);
      return;
    }
    // Case B: Partial overlap straddling rcv_nxt
    if (SeqLt(seg_seq, conn->rcv_nxt)) {
      const uint32_t trim = conn->rcv_nxt - seg_seq;
      seg_seq = conn->rcv_nxt;
      pay = pay.subspan(trim);
    }
    // Case C: Beyond 16 MB advertised window
    if (SeqGt(seg_end, conn->rcv_nxt + kAdvertisedWindowBytes)) {
      SendTcpSegment(*conn, kTcpAck, conn->snd_nxt, {}, true);
      return;
    }

    // Check if [seg_seq, seg_end) was ALREADY completely received in ooo_ranges
    bool already_covered = false;
    for (const auto& r : conn->ooo_ranges) {
      if (SeqLe(r.begin, seg_seq) && SeqGe(r.end, seg_end)) {
        already_covered = true;
        break;
      }
    }
    if (already_covered) {
      SendTcpSegment(*conn, kTcpAck, conn->snd_nxt, {}, true);
      return;
    }

    // Decrypt all self-contained AEAD frames in this segment using deterministic 64-bit byte offset!
    std::array<uint8_t, kMaxPlainFrameLen> plain_buf{};
    std::size_t off = 0;
    while (off < pay.size()) {
      const uint32_t frame_seq32 = seg_seq + static_cast<uint32_t>(off);
      const int32_t diff_from_rcv = static_cast<int32_t>(frame_seq32 - conn->rcv_nxt);
      if (diff_from_rcv < 0) {
        return;
      }
      const uint64_t frame_rel64 = conn->rx_contig_rel64 + static_cast<uint64_t>(diff_from_rcv);

      uint8_t ftype = 0;
      std::size_t inner_len = 0;
      std::size_t wire_used = 0;
      if (!conn->rx_aead.OpenFrame(frame_rel64, pay.data() + off, pay.size() - off,
                                   ftype, plain_buf.data(), inner_len, wire_used)) {
        BOOST_LOG_TRIVIAL(warning) << GetName() << " AEAD OpenFrame failed at seq=" << frame_seq32;
        return;
      }

      const uint32_t frame_end32 = frame_seq32 + static_cast<uint32_t>(wire_used);
      bool frame_seen = false;
      for (const auto& r : conn->ooo_ranges) {
        if (SeqLe(r.begin, frame_seq32) && SeqGe(r.end, frame_end32)) {
          frame_seen = true;
          break;
        }
      }
      if (!frame_seen) {
        const bool was_ooo = SeqGt(frame_seq32, conn->rcv_nxt);
        if (ftype == kFrameData && inner_len > 0) {
          ch->DeliverInnerRx(plain_buf.data(), inner_len, was_ooo);
        } else if (ftype == kFramePing && inner_len >= 8) {
          // Reply with encrypted Pong segment if inflight allows
          if (conn->data_tx_ready && conn->inflight_bytes < ch->_Cfg.inflight_cap_bytes) {
            auto pseg = conn->AllocSeg();
            const uint64_t rel64 = conn->tx_rel_seq64;
            const std::size_t wlen = conn->tx_aead.SealFrame(
                rel64, kFramePong, std::span<const uint8_t>(plain_buf.data(), 8), pseg->payload.data());
            pseg->seq = conn->snd_nxt;
            pseg->len = static_cast<uint16_t>(wlen);
            pseg->flags = kTcpPsh | kTcpAck;
            pseg->first_tx_ms = pseg->last_tx_ms = now_ms;
            conn->snd_nxt += static_cast<uint32_t>(wlen);
            conn->tx_rel_seq64 += wlen;
            conn->inflight_bytes += static_cast<uint32_t>(wlen);
            if (conn->next_rto_deadline_ms == 0) {
              conn->next_rto_deadline_ms = now_ms + conn->CurrentRtoMs();
            }
            SendTcpSegment(*conn, pseg->flags, pseg->seq,
                           std::span<const uint8_t>(pseg->payload.data(), pseg->len), true);
            conn->unacked.push_back(std::move(pseg));
          }
        } else if (ftype == kFramePong && inner_len >= 8) {
          const uint64_t sent_ns = TcpPoolProto::ReadU64BE(plain_buf.data());
          const uint64_t cur_ns = TcpPoolProto::MonoNanos();
          if (cur_ns >= sent_ns) {
            conn->UpdateRttSample((cur_ns - sent_ns) / 1000000ULL, now_ms);
          }
        }
      }
      off += wire_used;
    }

    // Merge [seg_seq, seg_end) into sorted disjoint ooo_ranges & advance rcv_nxt
    const bool had_ooo_before = !conn->ooo_ranges.empty();
    conn->ooo_ranges.push_back(SeqRange{seg_seq, seg_end});
    std::sort(conn->ooo_ranges.begin(), conn->ooo_ranges.end(),
              [](const SeqRange& a, const SeqRange& b) { return SeqLt(a.begin, b.begin); });

    std::vector<SeqRange> merged;
    merged.reserve(conn->ooo_ranges.size());
    for (const auto& r : conn->ooo_ranges) {
      if (merged.empty() || SeqGt(r.begin, merged.back().end)) {
        merged.push_back(r);
      } else if (SeqGt(r.end, merged.back().end)) {
        merged.back().end = r.end;
      }
    }
    conn->ooo_ranges = std::move(merged);

    // Advance contiguous rcv_nxt & rx_contig_rel64 in strict lockstep
    while (!conn->ooo_ranges.empty() && SeqLe(conn->ooo_ranges.front().begin, conn->rcv_nxt)) {
      if (SeqGt(conn->ooo_ranges.front().end, conn->rcv_nxt)) {
        const uint32_t adv = conn->ooo_ranges.front().end - conn->rcv_nxt;
        conn->rcv_nxt += adv;
        conn->rx_contig_rel64 += adv;
      }
      conn->ooo_ranges.erase(conn->ooo_ranges.begin());
    }

    // Rebuild RFC 2018 recent_sacks (newest arrived block first!)
    conn->recent_sack_cnt = 0;
    if (!conn->ooo_ranges.empty()) {
      std::size_t newest_idx = 0;
      for (std::size_t i = 0; i < conn->ooo_ranges.size(); ++i) {
        if (SeqLe(conn->ooo_ranges[i].begin, seg_seq) && SeqGe(conn->ooo_ranges[i].end, seg_end)) {
          newest_idx = i;
          break;
        }
      }
      conn->recent_sacks[conn->recent_sack_cnt++] = conn->ooo_ranges[newest_idx];
      for (std::size_t i = conn->ooo_ranges.size(); i > 0 && conn->recent_sack_cnt < 3; --i) {
        const std::size_t idx = i - 1;
        if (idx != newest_idx) {
          conn->recent_sacks[conn->recent_sack_cnt++] = conn->ooo_ranges[idx];
        }
      }
      // Out-of-order gap present -> emit ACK+SACK immediately!
      conn->ack_immediate = true;
    } else if (had_ooo_before) {
      // Gap just healed completely -> emit cumulative ACK immediately!
      conn->ack_immediate = true;
    } else {
      ++conn->rx_segs_since_ack;
      if (conn->rx_segs_since_ack >= 2) {
        conn->ack_immediate = true;
      } else {
        conn->ack_deadline_ms = std::min<uint64_t>(conn->ack_deadline_ms, now_ms + 5);
      }
    }
  }

  // Handle peer FIN
  if (pkt.flags & kTcpFin) {
    if (pkt.seq + static_cast<uint32_t>(pkt.payload.size()) == conn->rcv_nxt) {
      conn->rcv_nxt += 1;
    }
    SendTcpSegment(*conn, kTcpFin | kTcpAck, conn->snd_nxt, {}, false);
    conn->phase = TcpPhase::kClosed;
    conn->reconnect_after_ms = now_ms + 250;
    UnregisterConn(conn->flow_key, conn.get());
    return;
  }

  // Drain any newly unblocked outbound application packets (which will piggyback ACK!)
  if (auto ch = conn->owner_channel.lock()) {
    ch->DrainChannelTx(now_ms);
  }
  if (conn->ack_immediate) {
    SendTcpSegment(*conn, kTcpAck, conn->snd_nxt, {}, true);
  }
}

Omni::Fiber::Coroutine<void> FakeTcp::TickLoop() {
  using namespace FakeTcpWire;
  boost::asio::steady_timer timer(_Io);

  while (!_Service.value()._Stop.IsTriggered()) {
    bool has_queued_tx = false;
    for (const auto& ch : _Channels) {
      if (!ch->_AppTxQueue.empty()) {
        has_queued_tx = true;
        break;
      }
    }
    timer.expires_after(std::chrono::milliseconds(has_queued_tx ? 1 : 5));
    auto [ec] = co_await timer.async_wait(
        boost::asio::bind_cancellation_slot(_Service.value()._Stop.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
    if (ec || _Service.value()._Stop.IsTriggered()) {
      break;
    }

    const uint64_t now_ms = TcpPoolProto::MonoMillis();

    // Snapshot connections because iteration may unregister timed-out entries
    std::vector<std::shared_ptr<ConnState>> active;
    active.reserve(_ConnMap.size());
    for (const auto& [k, c] : _ConnMap) {
      if (c) {
        active.push_back(c);
      }
    }

    for (const auto& conn : active) {
      if (conn->phase == TcpPhase::kClosed) {
        UnregisterConn(conn->flow_key, conn.get());
        continue;
      }

      if (conn->phase == TcpPhase::kTarpit) {
        if (now_ms >= conn->tarpit_deadline_ms) {
          SendTcpSegment(*conn, kTcpFin | kTcpAck, conn->snd_nxt, {}, false);
          conn->phase = TcpPhase::kClosed;
          UnregisterConn(conn->flow_key, conn.get());
        }
        continue;
      }

      if (conn->phase == TcpPhase::kSynSent) {
        const uint64_t wait_ms = 250ULL << std::min<uint8_t>(conn->syn_retries, 3);
        if (now_ms - conn->last_syn_tx_ms >= wait_ms) {
          if (conn->syn_retries >= 6) {
            conn->phase = TcpPhase::kClosed;
            conn->reconnect_after_ms = now_ms + 350;
            UnregisterConn(conn->flow_key, conn.get());
          } else {
            ++conn->syn_retries;
            conn->last_syn_tx_ms = now_ms;
            SendTcpSegment(*conn, kTcpSyn, conn->iss, {}, false);
          }
        }
        continue;
      }

      if (conn->phase == TcpPhase::kSynRecv) {
        const uint64_t wait_ms = 250ULL << std::min<uint8_t>(conn->syn_retries, 3);
        if (now_ms - conn->last_syn_tx_ms >= wait_ms) {
          if (conn->syn_retries >= 5) {
            conn->phase = TcpPhase::kClosed;
            UnregisterConn(conn->flow_key, conn.get());
          } else {
            ++conn->syn_retries;
            conn->last_syn_tx_ms = now_ms;
            SendTcpSegment(*conn, kTcpSyn | kTcpAck, conn->iss, {}, false);
          }
        }
        continue;
      }

      if (conn->phase == TcpPhase::kEstablished) {
        auto ch = conn->owner_channel.lock();
        const uint32_t idle_timeout = ch ? ch->_Cfg.timeout_ms : 18000u;

        // Pre-auth handshake timeout (6s) or established dead-peer timeout (timeout_ms)
        const uint64_t max_silence = conn->auth_done ? idle_timeout : 6000ULL;
        if (now_ms - conn->last_rx_ms > max_silence) {
          SendTcpSegment(*conn, kTcpFin | kTcpAck, conn->snd_nxt, {}, false);
          conn->phase = TcpPhase::kClosed;
          conn->reconnect_after_ms = now_ms + 300;
          UnregisterConn(conn->flow_key, conn.get());
          continue;
        }

        // Delayed ACK flush (5ms)
        if (conn->ack_immediate || now_ms >= conn->ack_deadline_ms) {
          SendTcpSegment(*conn, kTcpAck, conn->snd_nxt, {}, true);
        }

        // TLP / RTO tail retransmission of oldest unacknowledged segment (snd_una)
        if (!conn->unacked.empty() && conn->next_rto_deadline_ms > 0 && now_ms >= conn->next_rto_deadline_ms) {
          auto& oldest = conn->unacked.front();
          ++oldest->retx_count;
          oldest->last_tx_ms = now_ms;
          if (conn->rto_backoff < 5) {
            ++conn->rto_backoff;
          }
          conn->next_rto_deadline_ms = now_ms + conn->CurrentRtoMs();
          SendTcpSegment(*conn, oldest->flags, oldest->seq,
                         std::span<const uint8_t>(oldest->payload.data(), oldest->len), true);
          if (ch) {
            ++ch->_RtoRetransmits;
          }
        }
      }
    }

    for (const auto& ch : _Channels) {
      ch->OnConnTick(now_ms);
    }

    if (_WorkFiber) {
      ReapFinishedFibers(*_WorkFiber, _DynamicFibers);
    }
  }
}

// ==================== FakeTcp::Channel ====================

FakeTcp::Channel::Channel(FakeTcp& parent, std::vector<uint8_t> psk, std::shared_ptr<ResolverEndpoint> resolver,
                          FakeTcpChannelConfig cfg)
    : _Parent(parent), _Psk(std::move(psk)), _PeerResolver(std::move(resolver)), _Cfg(cfg),
      _CurRateMbps(std::max(cfg.min_tx_mbps, cfg.max_tx_mbps)),
      _TokensBytes(kMaxPacingBurstBytes),
      _LastTokenNs(TcpPoolProto::MonoNanos()),
      _PacingTimer(parent._Io) {
  if (_Cfg.conns < 1) {
    _Cfg.conns = 1;
  }
  if (_Cfg.conns > 8) {
    _Cfg.conns = 8;
  }
}

FakeTcp::Channel::~Channel() = default;

std::string FakeTcp::Channel::GetName() const {
  return std::format("FakeTcpChannel:{}:[psk0:{:02x}]", _Parent.GetName(), _Psk.empty() ? 0 : _Psk[0]);
}

Omni::Fiber::Coroutine<ErrorCode> FakeTcp::Channel::DoStart() {
  co_return ErrorCode{};
}

Omni::Fiber::Coroutine<void> FakeTcp::Channel::DoWork() {
  auto& fiber = co_await Omni::Fiber::GetCurrentFiber();

  if (_PeerResolver) {
    _Conns.resize(_Cfg.conns);
    for (std::size_t i = 0; i < _Cfg.conns; ++i) {
      fiber.Spawn(std::format("FakeTcp:ClientSlot:{}", i), [this, i]() -> Omni::Fiber::Coroutine<void> {
        co_await ClientSlotResolveAndConnect(i);
      });
    }
  }

  co_await _Service.value()._Stop.GetFiberCancelEvent();

  {
    boost::system::error_code ec;
    _PacingTimer.cancel(ec);
    _PacingArmed = false;
  }

  for (const auto& c : _Conns) {
    if (c) {
      c->phase = TcpPhase::kClosed;
      _Parent.UnregisterConn(c->flow_key, c.get());
    }
  }
  if (_RxWaiter) {
    auto w = std::exchange(_RxWaiter, nullptr);
    w->Fire();
  }

  co_await fiber.WaitAll();
}

Omni::Fiber::Coroutine<ErrorCode> FakeTcp::Channel::DoGracefulStop() {
  co_await _PipielineUsageCounter.WaitAll();
  _Conns.clear();
  _AppTxQueue.clear();
  _RxQueue.clear();
  co_return ErrorCode{};
}

Omni::Fiber::Coroutine<std::optional<std::pair<uint32_t, uint16_t>>> FakeTcp::Channel::ResolvePeerSerialized() {
  const uint64_t now = TcpPoolProto::MonoMillis();
  if (_CachedPeer.has_value() && (now - _CachedPeerMs < 10000)) {
    co_return _CachedPeer;
  }
  while (_ResolvingWaiter != nullptr) {
    auto w = _ResolvingWaiter;
    co_await Omni::Fiber::Select(
        Omni::Fiber::SelectPair(_Service.value()._Stop.GetFiberCancelEvent(), []() {}),
        Omni::Fiber::SelectPair(*w, []() {}));
    if (_Service.value()._Stop.IsTriggered()) {
      co_return std::nullopt;
    }
    if (_CachedPeer.has_value() && (TcpPoolProto::MonoMillis() - _CachedPeerMs < 10000)) {
      co_return _CachedPeer;
    }
  }
  auto waiter = std::make_shared<Omni::Fiber::Event<>>();
  _ResolvingWaiter = waiter;
  auto res = co_await _PeerResolver->Resolve();
  if (res.has_value()) {
    auto addr = res.value().address();
    uint32_t ip_u32 = 0;
    if (addr.is_v4()) {
      ip_u32 = addr.to_v4().to_uint();
    } else if (addr.is_v6() && addr.to_v6().is_v4_mapped()) {
      ip_u32 = boost::asio::ip::make_address_v4(boost::asio::ip::v4_mapped, addr.to_v6()).to_uint();
    }
    if (ip_u32 != 0) {
      _CachedPeer = std::make_pair(ip_u32, res.value().port());
      _CachedPeerMs = TcpPoolProto::MonoMillis();
    }
  }
  _ResolvingWaiter.reset();
  waiter->Fire();
  co_return _CachedPeer;
}

Omni::Fiber::Coroutine<void> FakeTcp::Channel::ClientSlotResolveAndConnect(std::size_t slot_idx) {
  boost::asio::steady_timer timer(_Parent._Io);
  bool first = true;

  while (!_Service.value()._Stop.IsTriggered()) {
    auto cur = _Conns[slot_idx];
    if (cur && cur->phase != TcpPhase::kClosed && cur->phase != TcpPhase::kIdle) {
      timer.expires_after(std::chrono::milliseconds(150));
      auto [ec] = co_await timer.async_wait(
          boost::asio::bind_cancellation_slot(_Service.value()._Stop.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
      if (ec) {
        break;
      }
      continue;
    }

    const uint64_t now_ms = TcpPoolProto::MonoMillis();
    if (cur && now_ms < cur->reconnect_after_ms) {
      timer.expires_after(std::chrono::milliseconds(cur->reconnect_after_ms - now_ms));
      auto [ec] = co_await timer.async_wait(
          boost::asio::bind_cancellation_slot(_Service.value()._Stop.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
      if (ec) {
        break;
      }
    }

    if (!first) {
      ++_Reconnects;
    }
    first = false;

    auto peer_opt = co_await ResolvePeerSerialized();
    if (!peer_opt.has_value()) {
      timer.expires_after(std::chrono::milliseconds(500));
      auto [ec] = co_await timer.async_wait(
          boost::asio::bind_cancellation_slot(_Service.value()._Stop.AsioSlot().Slot(), Omni::Fiber::AsioUseFiber));
      if (ec) {
        break;
      }
      continue;
    }

    const uint64_t cnow = TcpPoolProto::MonoMillis();
    auto conn = std::make_shared<ConnState>();
    conn->is_server = false;
    conn->slot_idx = slot_idx;
    conn->local_port = _Parent.AllocateClientPort();
    conn->peer_ip = _CachedPeer->first;
    conn->peer_port = _CachedPeer->second;
    TcpPoolProto::RandomBytes(reinterpret_cast<uint8_t*>(&conn->iss), sizeof(conn->iss));
    conn->snd_una = conn->iss;
    conn->snd_nxt = conn->iss + 1;
    conn->created_ms = conn->last_rx_ms = conn->last_progress_ms = conn->last_syn_tx_ms = cnow;
    conn->phase = TcpPhase::kSynSent;
    conn->owner_channel = std::dynamic_pointer_cast<Channel>(this->shared_from_this());

    _Conns[slot_idx] = conn;
    _Parent.RegisterConn(FakeTcp::MakeFlowKey(conn->peer_ip, conn->peer_port, conn->local_port), conn);
    _Parent.SendTcpSegment(*conn, FakeTcpWire::kTcpSyn, conn->iss, {}, false);
  }
}

void FakeTcp::Channel::AttachServerConn(const std::shared_ptr<ConnState>& conn) {
  conn->owner_channel = std::dynamic_pointer_cast<Channel>(this->shared_from_this());
  std::erase_if(_Conns, [](const std::shared_ptr<ConnState>& c) {
    return !c || c->phase == TcpPhase::kClosed;
  });
  while (_Conns.size() >= _Parent._Cfg.max_server_conns) {
    auto oldest = _Conns.front();
    _Conns.erase(_Conns.begin());
    if (oldest) {
      oldest->phase = TcpPhase::kClosed;
      _Parent.UnregisterConn(oldest->flow_key, oldest.get());
    }
  }
  _Conns.push_back(conn);
  std::sort(_Conns.begin(), _Conns.end(), [](const std::shared_ptr<ConnState>& a,
                                             const std::shared_ptr<ConnState>& b) {
    return a->slot_idx < b->slot_idx;
  });
}

void FakeTcp::Channel::RefillTokens(uint64_t now_ns) {
  if (now_ns <= _LastTokenNs) {
    return;
  }
  const double dt_sec = static_cast<double>(now_ns - _LastTokenNs) * 1e-9;
  _LastTokenNs = now_ns;
  const double bytes_per_sec = _CurRateMbps * 125000.0; // 1 Mbps = 125,000 B/s
  _TokensBytes = std::min<double>(kMaxPacingBurstBytes, _TokensBytes + dt_sec * bytes_per_sec);
}

std::size_t FakeTcp::Channel::GatherReadyConns(std::array<ConnState*, 16>& ready) const noexcept {
  std::size_t ready_cnt = 0;
  for (const auto& c : _Conns) {
    if (c && c->phase == TcpPhase::kEstablished && c->auth_done && c->data_tx_ready) {
      ready[ready_cnt++] = c.get();
      if (ready_cnt == ready.size()) {
        break;
      }
    }
  }
  return ready_cnt;
}

FakeTcp::ConnState* FakeTcp::Channel::SelectTxConn(std::span<const uint8_t> payload,
                                                   std::span<ConnState*> ready) noexcept {
  if (ready.empty()) {
    return nullptr;
  }
  auto has_headroom = [&](const ConnState* c) noexcept {
    return c->inflight_bytes + payload.size() + 32 <= _Cfg.inflight_cap_bytes;
  };
  if (ready.size() == 1) {
    return has_headroom(ready[0]) ? ready[0] : nullptr;
  }

  auto pick_least_inflight = [&]() noexcept -> ConnState* {
    ConnState* best = nullptr;
    uint32_t best_inflight = UINT32_MAX;
    for (std::size_t i = 0; i < ready.size(); ++i) {
      const std::size_t idx = (_TxRrCursor + i) % ready.size();
      ConnState* cand = ready[idx];
      if (has_headroom(cand) && cand->inflight_bytes < best_inflight) {
        best_inflight = cand->inflight_bytes;
        best = cand;
      }
    }
    if (best) {
      _TxRrCursor = (_TxRrCursor + 1) % ready.size();
    }
    return best;
  };

  if (_Cfg.affinity == TcpPoolAffinity::kRoundRobin) {
    for (std::size_t i = 0; i < ready.size(); ++i) {
      const std::size_t idx = (_TxRrCursor + i) % ready.size();
      if (has_headroom(ready[idx])) {
        _TxRrCursor = (idx + 1) % ready.size();
        return ready[idx];
      }
    }
    return nullptr;
  }

  if (_Cfg.affinity == TcpPoolAffinity::kLeastUnsent) {
    return pick_least_inflight();
  }

  // TcpPoolAffinity::kFiveTuple:
  // Exact IPv4/IPv6 Total-Length validation distinguishes raw L3 TUN packets from FecPipeline frames.
  bool is_raw_ip = false;
  if (payload.size() >= 20) {
    const uint8_t ver = payload[0] >> 4;
    if (ver == 4) {
      const uint8_t ihl = payload[0] & 0x0Fu;
      is_raw_ip = (ihl >= 5) && (TcpPoolProto::ReadU16BE(payload.data() + 2) == payload.size());
    } else if (ver == 6 && payload.size() >= 40) {
      is_raw_ip = (40u + static_cast<std::size_t>(TcpPoolProto::ReadU16BE(payload.data() + 4)) == payload.size());
    }
  }

  if (is_raw_ip) {
    const auto fc = TcpPoolProto::ClassifyIpPacket(payload.data(), payload.size());
    ConnState* primary = ready[fc.hash % ready.size()];
    if (fc.l4_proto == 6) {
      // Strict per-flow ordering for inner TCP: never spray across connections (0 synthetic DupACKs).
      return has_headroom(primary) ? primary : nullptr;
    }
    // Inner UDP / ICMP: use primary flow slot, spilling over only under heavy single-flow load.
    const uint32_t spill_thresh = std::min<uint32_t>(_Cfg.inflight_cap_bytes / 2, kUdpSpilloverBytes);
    if (has_headroom(primary) && primary->inflight_bytes <= spill_thresh) {
      return primary;
    }
    return pick_least_inflight();
  }

  // Non-IP frames (e.g., FecPipeline RS stream with global monotonic _SrcSeq):
  // Rotate active primary connection every 512 packets (~720 KB / ~33 ms @ 175 Mbps) across all ready connections.
  // Within each 512-packet stripe, 99.8% of packets stay strictly FIFO on one 5-tuple (0 ECMP reorder / 0 fake RS loss),
  // and 7 other connections (~230 ms > 3.5x RTT) drain inflight to 0 before the next cycle while spreading 1-sec PPS 1/N.
  if (++_FecStripePkts >= 512) {
    _FecStripePkts = 0;
    _FecPrimaryCursor = (_FecPrimaryCursor + 1) % ready.size();
  }
  const uint32_t fec_spill = std::min<uint32_t>((_Cfg.inflight_cap_bytes * 3u) / 8u, kFecSpilloverBytes);
  ConnState* primary = ready[_FecPrimaryCursor % ready.size()];
  if (has_headroom(primary) && primary->inflight_bytes <= fec_spill) {
    return primary;
  }
  return pick_least_inflight();
}

void FakeTcp::Channel::ArmPacingTimer(double deficit_bytes) {
  if (_PacingArmed || !_Service.has_value() || _Service.value()._Stop.IsTriggered()) {
    return;
  }
  const double bytes_per_us = std::max(1.0, _CurRateMbps) * 0.125; // 1 Mbps = 0.125 B/us
  const int64_t wait_us = std::clamp<int64_t>(
      static_cast<int64_t>(std::ceil(std::max(1.0, deficit_bytes) / bytes_per_us)), 150, 2000);
  _PacingArmed = true;
  _PacingTimer.expires_after(std::chrono::microseconds(wait_us));
  auto weak_self = std::weak_ptr<Channel>(std::dynamic_pointer_cast<Channel>(this->shared_from_this()));
  _PacingTimer.async_wait([weak_self](const boost::system::error_code& ec) {
    auto self = weak_self.lock();
    if (!self) {
      return;
    }
    self->_PacingArmed = false;
    if (ec || !self->_Service.has_value() || self->_Service.value()._Stop.IsTriggered()) {
      return;
    }
    self->DrainChannelTx(TcpPoolProto::MonoMillis());
  });
}

bool FakeTcp::Channel::TryTransmitOne(std::span<const uint8_t> pkt, std::span<ConnState*> ready, uint64_t now_ms,
                                      bool& blocked_by_tokens, double& deficit_out) {
  blocked_by_tokens = false;
  deficit_out = 0.0;
  const std::size_t tag_len = (_Parent._Cfg.cipher == TcpPoolCipher::kNone) ? 0 : TcpPoolProto::kAeadTagSize;
  const std::size_t est_wire = kAeadLenFieldSize + 1 + pkt.size() + tag_len + 52;
  if (_TokensBytes < static_cast<double>(est_wire)) {
    blocked_by_tokens = true;
    deficit_out = static_cast<double>(est_wire) - _TokensBytes;
    return false;
  }

  ConnState* best = SelectTxConn(pkt, ready);
  if (!best) {
    return false;
  }

  auto seg = best->AllocSeg();
  const uint64_t rel64 = best->tx_rel_seq64;
  const std::size_t seg_len = best->tx_aead.SealFrame(rel64, kFrameData, pkt, seg->payload.data());

  seg->seq = best->snd_nxt;
  seg->len = static_cast<uint16_t>(seg_len);
  seg->flags = FakeTcpWire::kTcpPsh | FakeTcpWire::kTcpAck;
  seg->first_tx_ms = seg->last_tx_ms = now_ms;

  best->snd_nxt += static_cast<uint32_t>(seg_len);
  best->tx_rel_seq64 += seg_len;
  best->inflight_bytes += static_cast<uint32_t>(seg_len);
  if (best->next_rto_deadline_ms == 0) {
    best->next_rto_deadline_ms = now_ms + best->CurrentRtoMs();
  }

  _TokensBytes -= static_cast<double>(seg_len + 52);
  ++_TxPackets;
  _TxBytes += pkt.size();

  _Parent.SendTcpSegment(*best, seg->flags, seg->seq,
                         std::span<const uint8_t>(seg->payload.data(), seg->len), true);
  best->unacked.push_back(std::move(seg));
  return true;
}

void FakeTcp::Channel::DrainChannelTx(uint64_t now_ms) {
  if (_AppTxQueue.empty()) {
    return;
  }
  RefillTokens(TcpPoolProto::MonoNanos());

  std::array<ConnState*, 16> ready{};
  const std::size_t ready_cnt = GatherReadyConns(ready);
  if (ready_cnt == 0) {
    return;
  }
  const auto ready_span = std::span<ConnState*>(ready.data(), ready_cnt);

  while (!_AppTxQueue.empty()) {
    const auto& pkt = _AppTxQueue.front();
    bool blocked_by_tokens = false;
    double deficit = 0.0;
    if (!TryTransmitOne(std::span<const uint8_t>(pkt.data(), pkt.size()), ready_span, now_ms,
                        blocked_by_tokens, deficit)) {
      if (blocked_by_tokens) {
        ArmPacingTimer(deficit);
      }
      break;
    }
    _AppTxQueue.pop_front();
  }
}

void FakeTcp::Channel::OnConnTick(uint64_t now_ms) {
  if (!_PeerResolver) {
    std::erase_if(_Conns, [](const std::shared_ptr<ConnState>& c) {
      return !c || c->phase == TcpPhase::kClosed;
    });
  }

  // Gentle RTT-inflation rate adaptation once per SRTT across actively transmitting connections
  uint64_t min_r = UINT64_MAX;
  uint64_t max_active_srtt = 0;
  for (const auto& c : _Conns) {
    if (c && c->phase == TcpPhase::kEstablished && c->auth_done) {
      if (c->min_rtt_ms < min_r) {
        min_r = c->min_rtt_ms;
      }
      if ((c->inflight_bytes > 0 || (now_ms >= c->last_tx_ms && now_ms - c->last_tx_ms <= 250)) &&
          c->srtt_ms > max_active_srtt) {
        max_active_srtt = c->srtt_ms;
      }
      // Keepalive Ping
      if (c->data_tx_ready && (now_ms - c->last_tx_ms >= _Cfg.keepalive_ms) &&
          c->inflight_bytes < _Cfg.inflight_cap_bytes) {
        uint8_t ts_buf[8];
        TcpPoolProto::WriteU64BE(ts_buf, TcpPoolProto::MonoNanos());
        auto pseg = c->AllocSeg();
        const std::size_t wlen = c->tx_aead.SealFrame(
            c->tx_rel_seq64, kFramePing, ts_buf, pseg->payload.data());
        pseg->seq = c->snd_nxt;
        pseg->len = static_cast<uint16_t>(wlen);
        pseg->flags = FakeTcpWire::kTcpPsh | FakeTcpWire::kTcpAck;
        pseg->first_tx_ms = pseg->last_tx_ms = now_ms;
        c->snd_nxt += static_cast<uint32_t>(wlen);
        c->tx_rel_seq64 += wlen;
        c->inflight_bytes += static_cast<uint32_t>(wlen);
        if (c->next_rto_deadline_ms == 0) {
          c->next_rto_deadline_ms = now_ms + c->CurrentRtoMs();
        }
        _Parent.SendTcpSegment(*c, pseg->flags, pseg->seq,
                               std::span<const uint8_t>(pseg->payload.data(), pseg->len), true);
        c->unacked.push_back(std::move(pseg));
      }
    }
  }

  if (min_r < UINT64_MAX) {
    const uint64_t interval = std::max<uint64_t>(40, max_active_srtt > 0 ? max_active_srtt : min_r);
    if (now_ms - _LastRateAdjustMs >= interval) {
      _LastRateAdjustMs = now_ms;
      if (max_active_srtt > min_r + _Cfg.rtt_inflate_ms) {
        _CurRateMbps = std::max<double>(_Cfg.min_tx_mbps, _CurRateMbps * 0.85);
      } else if (_CurRateMbps < _Cfg.max_tx_mbps) {
        _CurRateMbps = std::min<double>(_Cfg.max_tx_mbps, _CurRateMbps + 15.0);
      }
    }
  }

  DrainChannelTx(now_ms);
}

bool FakeTcp::Channel::EnqueueAppPacket(std::span<const uint8_t> payload) {
  if (payload.empty()) {
    return true;
  }
  if (payload.size() > kMaxInnerPayloadLen) {
    static uint32_t warn_cnt = 0;
    if (++warn_cnt <= 5) {
      BOOST_LOG_TRIVIAL(warning) << GetName() << " dropping oversized inner packet (" << payload.size()
                                 << " > " << kMaxInnerPayloadLen << "); lower inner TUN MTU / symbol_size";
    }
    return true;
  }

  // Protocol-aware AQM cap: preserve 6144-pkt headroom for inner TCP BBR Startup & FEC, cap raw inner UDP at 1536 pkts
  std::size_t q_cap = kMaxAppTxQueuePkts;
  if (payload.size() >= 20) {
    const uint8_t ver = payload[0] >> 4;
    if (ver == 4 && (payload[0] & 0x0Fu) >= 5 &&
        TcpPoolProto::ReadU16BE(payload.data() + 2) == payload.size() && payload[9] == 17) {
      q_cap = kMaxUdpTxQueuePkts;
    } else if (ver == 6 && payload.size() >= 40 &&
               (40u + static_cast<std::size_t>(TcpPoolProto::ReadU16BE(payload.data() + 4)) == payload.size()) &&
               payload[6] == 17) {
      q_cap = kMaxUdpTxQueuePkts;
    }
  }

  // Zero-allocation direct TX fast-path when queue is empty and tokens/window have headroom
  if (_AppTxQueue.empty()) {
    RefillTokens(TcpPoolProto::MonoNanos());
    std::array<ConnState*, 16> ready{};
    const std::size_t ready_cnt = GatherReadyConns(ready);
    if (ready_cnt > 0) {
      bool blocked_by_tokens = false;
      double deficit = 0.0;
      if (TryTransmitOne(payload, std::span<ConnState*>(ready.data(), ready_cnt),
                         TcpPoolProto::MonoMillis(), blocked_by_tokens, deficit)) {
        return true;
      }
      _AppTxQueue.emplace_back(payload.begin(), payload.end());
      if (blocked_by_tokens) {
        ArmPacingTimer(deficit);
      }
      return true;
    }
  }

  if (_AppTxQueue.size() >= q_cap) {
    ++_AqmDrops;
    return true;
  }
  _AppTxQueue.emplace_back(payload.begin(), payload.end());
  DrainChannelTx(TcpPoolProto::MonoMillis());
  return true;
}

bool FakeTcp::Channel::TryWriteSync(Packet& p, ErrorCode& ec) {
  EnqueueAppPacket(p.Data());
  ec = ErrorCode{};
  return true;
}

Omni::Fiber::Coroutine<ErrorCode> FakeTcp::Channel::Write(Packet& p, Cancel& c) {
  if (c.IsTriggered()) {
    co_return ErrorCode{AppErrorCategory::kOperationAborted, kAppError};
  }
  EnqueueAppPacket(p.Data());
  co_return ErrorCode{};
}

Omni::Fiber::Coroutine<ErrorCode> FakeTcp::Channel::WriteBatch(std::vector<Packet>& pkts, Cancel& c) {
  if (c.IsTriggered()) {
    co_return ErrorCode{AppErrorCategory::kOperationAborted, kAppError};
  }
  if (!_AppTxQueue.empty()) {
    DrainChannelTx(TcpPoolProto::MonoMillis());
  }
  for (auto& p : pkts) {
    EnqueueAppPacket(p.Data());
  }
  co_return ErrorCode{};
}

void FakeTcp::Channel::DeliverInnerRx(uint8_t* data, std::size_t len, bool was_ooo) {
  ++_RxPackets;
  _RxBytes += len;
  if (was_ooo) {
    ++_OooDirectDeliveries;
  }

  if (_DirectRawRx) {
    _DirectRawRx(data, len);
    return;
  }

  if (_RxQueue.size() >= kMaxRxQueuePkts) {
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

ErrorCode FakeTcp::Channel::TryRead(Packet& p) {
  if (_RxQueue.empty()) {
    return ErrorCode{AppErrorCategory::kOperationAborted, kAppError};
  }
  p = std::move(_RxQueue.front());
  _RxQueue.pop_front();
  return ErrorCode{};
}

Omni::Fiber::Coroutine<ErrorCode> FakeTcp::Channel::Read(Packet& p, Cancel& c) {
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

FakeTcpStatsSnapshot FakeTcp::Channel::GetStatsSnapshot() const noexcept {
  FakeTcpStatsSnapshot st;
  st.tx_packets = _TxPackets;
  st.rx_packets = _RxPackets;
  st.tx_bytes = _TxBytes;
  st.rx_bytes = _RxBytes;
  st.ooo_direct_deliveries = _OooDirectDeliveries;
  st.hole_patch_retransmits = _HolePatchRetransmits;
  st.rto_retransmits = _RtoRetransmits;
  st.sack_acks_sent = _SackAcksSent;
  st.aqm_drops = _AqmDrops;
  st.auth_failures = _Parent.AuthFailures();
  st.reconnects = _Reconnects;
  st.cur_pacing_mbps = _CurRateMbps;

  uint64_t min_r = UINT64_MAX;
  uint64_t srtt = 0;
  for (const auto& c : _Conns) {
    if (c && c->phase == TcpPhase::kEstablished && c->auth_done && c->data_tx_ready) {
      ++st.ready_conns;
      if (c->min_rtt_ms < min_r) {
        min_r = c->min_rtt_ms;
      }
      if (c->srtt_ms > srtt) {
        srtt = c->srtt_ms;
      }
    }
  }
  st.min_rtt_ms = (min_r == UINT64_MAX) ? 0 : min_r;
  st.srtt_ms = srtt;
  return st;
}

} // namespace gh
