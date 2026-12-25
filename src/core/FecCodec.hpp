#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "Packet.hpp"

namespace gh {

class FecConfig;
class AdaptiveOverhead;
class LossPattern;

template <typename T>
class SeqlockVal {
public:
  SeqlockVal() = default;
  explicit SeqlockVal(T v) : _Val(v) {}

  T load() const noexcept {
    for (;;) {
      uint32_t s1 = _Seq.load(std::memory_order_acquire);
      if (s1 & 1u) {
        continue;
      }
      T copy = _Val;
      std::atomic_thread_fence(std::memory_order_acquire);
      uint32_t s2 = _Seq.load(std::memory_order_relaxed);
      if (s1 == s2) {
        return copy;
      }
    }
  }

  void store(T v) noexcept {
    uint32_t s = _Seq.load(std::memory_order_relaxed);
    _Seq.store(s + 1, std::memory_order_release);
    _Val = v;
    _Seq.store(s + 2, std::memory_order_release);
  }

  operator T() const noexcept { return load(); }
  SeqlockVal& operator=(T v) noexcept {
    store(v);
    return *this;
  }

private:
  mutable std::atomic<uint32_t> _Seq{0};
  T _Val{};
};

// Shared state between encoder and decoder on the same side (thread-safe for 3-thread FEC).
struct FecSharedState {
  SeqlockVal<uint64_t> pending_feedback_echo{};
  std::atomic<bool> pending_loss_notify{false};
  SeqlockVal<uint64_t> rtt_ewma_us{};
  SeqlockVal<uint64_t> last_ping_sent_us{};
  std::atomic<bool> awaiting_ping_reply{false};
  std::atomic<uint32_t> consecutive_ping_lost{0};
  std::atomic<float> latest_loss_rate{0.0f};
  std::atomic<float> latest_burst_len{1.0f};
  std::atomic<uint8_t> latest_loss_gen{0};
  std::atomic<float> peer_loss_rate{0.0f};
  std::atomic<float> peer_burst_len{1.0f};
  std::atomic<uint8_t> peer_loss_gen{0};
  SeqlockVal<std::chrono::steady_clock::time_point> last_peer_fb_time{};
};

namespace fec_wire {
enum Flags : uint8_t {
  kWidth1B = 0,
  kWidth2B = 1 << 0,
  kFlagsMask = 0x0F,
  kPing = 1 << 4,
  kFeedback = 1 << 5,
  kRepeat = 1 << 6,
  kEcho = 1 << 7,
};
enum RsFlags : uint8_t {
  kRsSmall = 1 << 3,
  kRsRepair = 1 << 6,
};
} // namespace fec_wire

class FecCodec {
public:
  virtual ~FecCodec() = default;
  virtual const char* Name() const = 0;

  virtual void OnPacket(Packet&& p, std::vector<Packet>& out) = 0;
  virtual void Tick(std::vector<Packet>& out) = 0;
  virtual size_t MaxBatch() const = 0;

  static std::unique_ptr<FecCodec> Create(const FecConfig& cfg, bool is_encoder,
                                          std::shared_ptr<FecSharedState> shared,
                                          AdaptiveOverhead* overhead_ctrl,
                                          LossPattern* loss_pattern);
};

} // namespace gh
