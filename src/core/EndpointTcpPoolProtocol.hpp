#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

namespace gh {

enum class TcpPoolCipher : uint8_t {
  kNone = 0,
  kAes256Gcm = 1,
  kChaCha20Poly1305 = 2,
};

enum class TcpPoolAffinity : uint8_t {
  kFiveTuple = 0,
  kLeastUnsent = 1,
  kRoundRobin = 2,
};

inline TcpPoolCipher ParseTcpPoolCipher(std::string_view s) {
  if (s == "aes-256-gcm" || s == "aes256gcm") return TcpPoolCipher::kAes256Gcm;
  if (s == "chacha20-poly1305" || s == "chacha20") return TcpPoolCipher::kChaCha20Poly1305;
  if (s == "none" || s == "plain") return TcpPoolCipher::kNone;
  throw std::invalid_argument("tcp_pool: unknown cipher '" + std::string(s) + "'");
}

inline TcpPoolAffinity ParseTcpPoolAffinity(std::string_view s) {
  if (s == "5tuple" || s == "flow" || s == "sticky") return TcpPoolAffinity::kFiveTuple;
  if (s == "least_unsent" || s == "least" || s == "least_inflight") return TcpPoolAffinity::kLeastUnsent;
  if (s == "round_robin" || s == "rr") return TcpPoolAffinity::kRoundRobin;
  throw std::invalid_argument("tcp_pool: unknown affinity '" + std::string(s) + "'");
}

struct TcpPoolConfig {
  TcpPoolCipher cipher = TcpPoolCipher::kAes256Gcm;
  bool bbr = true;
  uint32_t tarpit_min_ms = 3000;
  uint32_t tarpit_max_ms = 10000;
  std::size_t max_tarpit_conns = 16;
  uint32_t replay_window_sec = 300;
  std::size_t max_server_conns = 64;
};

struct TcpPoolChannelConfig {
  std::size_t conns = 8;
  TcpPoolAffinity affinity = TcpPoolAffinity::kFiveTuple;
  int prio_max_unsent = 7340032;   // 7.0 MB headroom for ICMP & small TCP SYN/ACK control
  int tcp_max_unsent = 6815744;    // 6.5 MB (~3.7x BDP @ 230M/61ms, accommodates 2.89x BBR Startup)
  int udp_max_unsent = 1572864;    // 1.5 MB AQM tail-drop ceiling for inner UDP
  int udp_spillover = 1310720;     // 1.25 MB spillover threshold for high-rate single-flow UDP
  uint32_t keepalive_ms = 5000;
  uint32_t timeout_ms = 18000;
  uint32_t stall_min_ms = 600;     // mark slot stalled if unsent fails to drain while peer RTT spikes
  uint32_t rotate_sec = 0;         // 0 = disabled; >0 staggered zero-downtime connection rotation
  int recv_buf = 0;                // 0 = preserve Linux tcp_moderate_rcvbuf autotuning
  int send_buf = 0;                // 0 = preserve Linux tcp_wmem autotuning
};

struct TcpPoolStatsSnapshot {
  uint64_t tx_packets = 0;
  uint64_t rx_packets = 0;
  uint64_t tx_bytes = 0;
  uint64_t rx_bytes = 0;
  uint64_t tx_records = 0;
  uint64_t rx_records = 0;
  uint64_t aqm_drops_tcp = 0;
  uint64_t aqm_drops_udp = 0;
  uint64_t auth_failures = 0;
  uint64_t tarpit_activations = 0;
  uint64_t reconnects = 0;
  std::size_t ready_conns = 0;
  uint64_t min_rtt_us = 0;
  uint64_t max_rtt_us = 0;
};

namespace TcpPoolProto {

inline constexpr uint8_t kTlsContentTypeAppData = 0x17;
inline constexpr uint8_t kTlsVersionMajor = 0x03;
inline constexpr uint8_t kTlsVersionMinor = 0x03;
inline constexpr std::size_t kTlsHeaderSize = 5;
inline constexpr std::size_t kMaxTlsRecordPayload = 16384;
inline constexpr std::size_t kMaxCoalescePlain = 12288;
inline constexpr std::size_t kAeadTagSize = 16;
inline constexpr std::size_t kAeadKeySize = 32;
inline constexpr std::size_t kAeadIvSize = 12;
inline constexpr std::size_t kHandshakeNonceSize = 24;
inline constexpr std::size_t kHmacSize = 32;
inline constexpr uint8_t kProtoVersion = 0x01;
inline constexpr std::size_t kMaxHandshakePad = 63;

// ClientHello: ver(1) + cipher(1) + slot(2) + ts(8) + c_nonce(24) + pad_len(1) + pad(0..63) + hmac(32)
inline constexpr std::size_t kClientHelloMinLen = 1 + 1 + 2 + 8 + kHandshakeNonceSize + 1 + kHmacSize; // 69
inline constexpr std::size_t kClientHelloMaxLen = kClientHelloMinLen + kMaxHandshakePad;               // 132

// ServerAccept: ver(1) + cipher(1) + s_nonce(24) + pad_len(1) + pad(0..63) + hmac(32)
inline constexpr std::size_t kServerAcceptMinLen = 1 + 1 + kHandshakeNonceSize + 1 + kHmacSize; // 59
inline constexpr std::size_t kServerAcceptMaxLen = kServerAcceptMinLen + kMaxHandshakePad;      // 122

enum class FrameType : uint8_t {
  kDataBatch = 0x01,
  kPing = 0x02,
  kPong = 0x03,
  kGoAway = 0x04,
};

inline uint64_t MonoMillis() noexcept {
  using namespace std::chrono;
  return static_cast<uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

inline uint64_t MonoNanos() noexcept {
  using namespace std::chrono;
  return static_cast<uint64_t>(duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

inline uint64_t UnixSeconds() noexcept {
  using namespace std::chrono;
  return static_cast<uint64_t>(duration_cast<seconds>(system_clock::now().time_since_epoch()).count());
}

inline void WriteU16BE(uint8_t* p, uint16_t v) noexcept {
  p[0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
  p[1] = static_cast<uint8_t>(v & 0xFFu);
}

inline uint16_t ReadU16BE(const uint8_t* p) noexcept {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]));
}

inline void WriteU64BE(uint8_t* p, uint64_t v) noexcept {
  for (int i = 7; i >= 0; --i) {
    p[7 - i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
  }
}

inline uint64_t ReadU64BE(const uint8_t* p) noexcept {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) {
    v = (v << 8) | static_cast<uint64_t>(p[i]);
  }
  return v;
}

inline void RandomBytes(uint8_t* out, std::size_t len) {
  if (len == 0) return;
  if (RAND_bytes(out, static_cast<int>(len)) != 1) {
    throw std::runtime_error("RAND_bytes failed");
  }
}

inline bool ConstantTimeEq32(const uint8_t* a, const uint8_t* b) noexcept {
  return CRYPTO_memcmp(a, b, 32) == 0;
}

// Multi-segment HMAC-SHA256 using only @OPENSSL_3.0.0 symbols
inline void HmacSha256(std::span<const uint8_t> key,
                       std::initializer_list<std::span<const uint8_t>> segments,
                       uint8_t out[32]) {
  std::vector<uint8_t> msg;
  std::size_t total = 0;
  for (const auto& s : segments) total += s.size();
  msg.reserve(total);
  for (const auto& s : segments) msg.insert(msg.end(), s.begin(), s.end());
  unsigned int out_len = 0;
  if (HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
           msg.data(), msg.size(), out, &out_len) == nullptr || out_len != 32) {
    throw std::runtime_error("HMAC-SHA256 failed");
  }
}

// RFC 5869 HKDF-SHA256 (Extract + Expand) using only @OPENSSL_3.0.0 HMAC()
inline void HkdfSha256(std::span<const uint8_t> ikm,
                       std::span<const uint8_t> salt,
                       std::string_view info,
                       uint8_t* okm,
                       std::size_t okm_len) {
  uint8_t prk[32];
  HmacSha256(salt, {ikm}, prk);

  uint8_t t_prev[32];
  std::size_t t_len = 0;
  std::size_t generated = 0;
  uint8_t counter = 1;
  const auto info_span = std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(info.data()), info.size());

  while (generated < okm_len) {
    uint8_t ctr_byte[1] = {counter++};
    uint8_t t_cur[32];
    HmacSha256(std::span<const uint8_t>(prk, 32),
               {std::span<const uint8_t>(t_prev, t_len), info_span, std::span<const uint8_t>(ctr_byte, 1)},
               t_cur);
    std::size_t take = std::min<std::size_t>(32, okm_len - generated);
    std::memcpy(okm + generated, t_cur, take);
    std::memcpy(t_prev, t_cur, 32);
    t_len = 32;
    generated += take;
  }
  OPENSSL_cleanse(prk, sizeof(prk));
  OPENSSL_cleanse(t_prev, sizeof(t_prev));
}

// Reusable pre-keyed AEAD session (TLS 1.3 implicit sequence XOR nonce construction)
class AeadSession {
public:
  AeadSession() = default;
  ~AeadSession() { Reset(); }

  AeadSession(const AeadSession&) = delete;
  AeadSession& operator=(const AeadSession&) = delete;

  void Reset() noexcept {
    if (_Ctx) {
      EVP_CIPHER_CTX_free(_Ctx);
      _Ctx = nullptr;
    }
    OPENSSL_cleanse(_Iv.data(), _Iv.size());
    _Seq = 0;
    _Cipher = TcpPoolCipher::kNone;
  }

  void Init(TcpPoolCipher cipher, bool encrypt, const uint8_t key[kAeadKeySize], const uint8_t iv[kAeadIvSize]) {
    Reset();
    _Cipher = cipher;
    _Encrypt = encrypt;
    std::memcpy(_Iv.data(), iv, kAeadIvSize);
    _Seq = 0;
    if (_Cipher == TcpPoolCipher::kNone) {
      return;
    }
    _Ctx = EVP_CIPHER_CTX_new();
    if (!_Ctx) throw std::runtime_error("EVP_CIPHER_CTX_new failed");

    const EVP_CIPHER* evp = (_Cipher == TcpPoolCipher::kAes256Gcm)
                                ? EVP_aes_256_gcm()
                                : EVP_chacha20_poly1305();
    int ok = _Encrypt ? EVP_EncryptInit_ex(_Ctx, evp, nullptr, nullptr, nullptr)
                      : EVP_DecryptInit_ex(_Ctx, evp, nullptr, nullptr, nullptr);
    if (ok != 1) throw std::runtime_error("EVP_Init cipher failed");

    if (EVP_CIPHER_CTX_ctrl(_Ctx, EVP_CTRL_AEAD_SET_IVLEN, static_cast<int>(kAeadIvSize), nullptr) != 1) {
      throw std::runtime_error("EVP_CTRL_AEAD_SET_IVLEN failed");
    }
    ok = _Encrypt ? EVP_EncryptInit_ex(_Ctx, nullptr, nullptr, key, nullptr)
                  : EVP_DecryptInit_ex(_Ctx, nullptr, nullptr, key, nullptr);
    if (ok != 1) throw std::runtime_error("EVP_Init key failed");
  }

  std::size_t Overhead() const noexcept {
    return (_Cipher == TcpPoolCipher::kNone) ? 0 : kAeadTagSize;
  }

  // Writes complete TLS record [0x17 0x03 0x03 len_hi len_lo][ciphertext][tag16] into dst.
  // Returns total wire bytes written (5 + plain_len + Overhead()).
  std::size_t SealRecord(const uint8_t* plain, std::size_t plain_len, uint8_t* dst) {
    const std::size_t rec_len = plain_len + Overhead();
    dst[0] = kTlsContentTypeAppData;
    dst[1] = kTlsVersionMajor;
    dst[2] = kTlsVersionMinor;
    WriteU16BE(dst + 3, static_cast<uint16_t>(rec_len));

    if (_Cipher == TcpPoolCipher::kNone) {
      std::memcpy(dst + kTlsHeaderSize, plain, plain_len);
      ++_Seq;
      return kTlsHeaderSize + plain_len;
    }

    uint8_t nonce[kAeadIvSize];
    MakeNonce(nonce);

    if (EVP_EncryptInit_ex(_Ctx, nullptr, nullptr, nullptr, nonce) != 1) {
      throw std::runtime_error("EVP_EncryptInit nonce failed");
    }
    int aad_len = 0;
    if (EVP_EncryptUpdate(_Ctx, nullptr, &aad_len, dst, static_cast<int>(kTlsHeaderSize)) != 1) {
      throw std::runtime_error("EVP_EncryptUpdate AAD failed");
    }
    int out_len = 0, fin_len = 0;
    if (EVP_EncryptUpdate(_Ctx, dst + kTlsHeaderSize, &out_len, plain, static_cast<int>(plain_len)) != 1 ||
        EVP_EncryptFinal_ex(_Ctx, dst + kTlsHeaderSize + out_len, &fin_len) != 1) {
      throw std::runtime_error("EVP_Encrypt payload failed");
    }
    if (EVP_CIPHER_CTX_ctrl(_Ctx, EVP_CTRL_AEAD_GET_TAG, static_cast<int>(kAeadTagSize),
                            dst + kTlsHeaderSize + plain_len) != 1) {
      throw std::runtime_error("EVP_CTRL_AEAD_GET_TAG failed");
    }
    return kTlsHeaderSize + rec_len;
  }

  // Authenticates & decrypts TLS record [hdr5][ciphertext][tag16] into plain_out.
  bool OpenRecord(const uint8_t* hdr5, const uint8_t* body, std::size_t body_len,
                  uint8_t* plain_out, std::size_t& plain_len_out) noexcept {
    if (_Cipher == TcpPoolCipher::kNone) {
      std::memcpy(plain_out, body, body_len);
      plain_len_out = body_len;
      ++_Seq;
      return true;
    }
    if (body_len < kAeadTagSize) return false;
    const std::size_t c_len = body_len - kAeadTagSize;

    uint8_t nonce[kAeadIvSize];
    MakeNonce(nonce);

    if (EVP_DecryptInit_ex(_Ctx, nullptr, nullptr, nullptr, nonce) != 1) return false;
    int aad_len = 0;
    if (EVP_DecryptUpdate(_Ctx, nullptr, &aad_len, hdr5, static_cast<int>(kTlsHeaderSize)) != 1) return false;

    int out_len = 0;
    if (c_len > 0) {
      if (EVP_DecryptUpdate(_Ctx, plain_out, &out_len, body, static_cast<int>(c_len)) != 1) return false;
    }
    uint8_t tag_copy[kAeadTagSize];
    std::memcpy(tag_copy, body + c_len, kAeadTagSize);
    if (EVP_CIPHER_CTX_ctrl(_Ctx, EVP_CTRL_AEAD_SET_TAG, static_cast<int>(kAeadTagSize), tag_copy) != 1) {
      return false;
    }
    int fin_len = 0;
    if (EVP_DecryptFinal_ex(_Ctx, plain_out + out_len, &fin_len) != 1) {
      return false;
    }
    plain_len_out = static_cast<std::size_t>(out_len + fin_len);
    return true;
  }

private:
  void MakeNonce(uint8_t nonce[kAeadIvSize]) noexcept {
    std::memcpy(nonce, _Iv.data(), kAeadIvSize);
    uint8_t seq_be[8];
    WriteU64BE(seq_be, _Seq++);
    for (int i = 0; i < 8; ++i) {
      nonce[4 + i] ^= seq_be[i];
    }
  }

  EVP_CIPHER_CTX* _Ctx = nullptr;
  TcpPoolCipher _Cipher = TcpPoolCipher::kNone;
  bool _Encrypt = true;
  std::array<uint8_t, kAeadIvSize> _Iv{};
  uint64_t _Seq = 0;
};

struct FlowClassify {
  uint32_t hash = 0;
  uint8_t l4_proto = 0;
  bool is_priority = false;
};

inline uint64_t Mix64(uint64_t z) noexcept {
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
  return z ^ (z >> 31);
}

inline FlowClassify ClassifyIpPacket(const uint8_t* pkt, std::size_t len) noexcept {
  FlowClassify fc;
  if (len < 20) {
    fc.is_priority = true;
    return fc;
  }
  const uint8_t ver = pkt[0] >> 4;
  uint64_t h = 0xcbf29ce484222325ULL;
  auto fold = [&](const uint8_t* p, std::size_t n) noexcept {
    for (std::size_t i = 0; i < n; ++i) {
      h ^= p[i];
      h *= 0x100000001b3ULL;
    }
  };
  if (ver == 4) {
    const std::size_t ihl = static_cast<std::size_t>(pkt[0] & 0x0Fu) * 4u;
    fc.l4_proto = pkt[9];
    fold(&fc.l4_proto, 1);
    fold(pkt + 12, 8); // IPv4 src + dst
    if (ihl >= 20 && len >= ihl + 4 && (fc.l4_proto == 6 || fc.l4_proto == 17)) {
      fold(pkt + ihl, 4); // sport + dport
    }
  } else if (ver == 6 && len >= 40) {
    fc.l4_proto = pkt[6];
    fold(pkt + 1, 3); // IPv6 flow label
    fold(&fc.l4_proto, 1);
    fold(pkt + 8, 32); // IPv6 src + dst
    if (len >= 44 && (fc.l4_proto == 6 || fc.l4_proto == 17)) {
      fold(pkt + 40, 4);
    }
  } else {
    // Non-IP test payload: hash first up to 16 bytes deterministically
    fold(pkt, std::min<std::size_t>(len, 16));
  }
  fc.hash = static_cast<uint32_t>(Mix64(h));
  fc.is_priority = ((fc.l4_proto == 1 || fc.l4_proto == 58 || fc.l4_proto == 6) && len <= 160);
  return fc;
}

} // namespace TcpPoolProto
} // namespace gh
