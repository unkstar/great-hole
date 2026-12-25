#include "FecPipeline.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <boost/asio/steady_timer.hpp>
#include <boost/log/trivial.hpp>

#include "AdaptiveOverhead.hpp"
#include "Asio.hpp"
#include "Coroutine.hpp"
#include "EndpointTun.hpp"
#include "EndpointUdpDynMux.hpp"
#include "ErrorCode.hpp"
#include "FecStats.hpp"
#include "GetCurrentFiber.hpp"
#include "LossPattern.hpp"
#include "Packet.hpp"
#include "RS256.hpp"
#include "RemoteCall.hpp"
#include "Select.hpp"

namespace gh {

using namespace fec_wire;

namespace {

struct FecRxRing {
  static constexpr uint32_t kCap = 512;
  static constexpr uint32_t kMask = kCap - 1;

  struct alignas(8) Slot {
    uint16_t len = 0;
    uint8_t buf[2080];
  };

  explicit FecRxRing(int evfd) : wake_evfd(evfd), slots(kCap) {}

  void Push(const uint8_t* data, std::size_t len) noexcept {
    if (len > 2048) {
      return;
    }
    const uint32_t h = head.load(std::memory_order_relaxed);
    const uint32_t t = tail.load(std::memory_order_acquire);
    if (h - t >= kCap) {
      return;
    }
    Slot& s = slots[h & kMask];
    s.len = static_cast<uint16_t>(len);
    std::memcpy(s.buf, data, len);
    head.store(h + 1, std::memory_order_seq_cst);
    if (consumer_sleeping.load(std::memory_order_seq_cst)) {
      uint64_t one = 1;
      ssize_t wr = ::write(wake_evfd, &one, sizeof(one));
      (void)wr;
    }
  }

  bool Pop(uint8_t* dst, std::size_t& out_len) noexcept {
    const uint32_t t = tail.load(std::memory_order_relaxed);
    const uint32_t h = head.load(std::memory_order_acquire);
    if (t == h) {
      return false;
    }
    const Slot& s = slots[t & kMask];
    out_len = s.len;
    std::memcpy(dst, s.buf, out_len);
    tail.store(t + 1, std::memory_order_release);
    return true;
  }

  bool Empty() const noexcept {
    return tail.load(std::memory_order_relaxed) == head.load(std::memory_order_seq_cst);
  }

  int wake_evfd = -1;
  std::vector<Slot> slots;
  alignas(64) std::atomic<uint32_t> head{0};
  alignas(64) std::atomic<uint32_t> tail{0};
  alignas(64) std::atomic<bool> consumer_sleeping{false};
};

inline uint32_t MakeDword(uint32_t group_seq, uint8_t flags) noexcept {
  return (group_seq & 0xFFFFFFu) | (static_cast<uint32_t>(flags) << 24);
}

void FlushEncoderPackets(std::vector<Packet>& out, UdpDynMux::Channel* ch,
                         const std::vector<Filter*>& raw_filters,
                         std::vector<struct iovec>& iovs,
                         std::vector<struct mmsghdr>& msgs,
                         FecStats* stats) noexcept {
  if (out.empty()) {
    return;
  }
  UdpDynMux::Channel::FastTxTarget target;
  if (!ch->ReadFastTxTarget(target)) {
    out.clear();
    return;
  }
  int udp_fd = ch->UdpNativeFd();
  if (udp_fd < 0) {
    out.clear();
    return;
  }
  if (stats) {
    stats->OutBatch(static_cast<uint32_t>(out.size()));
  }

  const std::size_t cap = msgs.size();
  std::size_t idx = 0;
  const std::size_t total = out.size();
  while (idx < total) {
    std::size_t batch_cnt = 0;
    while (idx < total && batch_cnt < cap) {
      Packet& op = out[idx++];
      if (op._Length == 0 || op._Offset < 2) {
        continue;
      }
      for (auto* f : raw_filters) {
        f->ApplyRawSync(op._Data.data() + op._Offset, op._Length);
      }
      op.PushFront(target.remote_rx_id);
      iovs[batch_cnt].iov_base = op._Data.data() + op._Offset;
      iovs[batch_cnt].iov_len = op._Length;
      std::memset(&msgs[batch_cnt].msg_hdr, 0, sizeof(msgs[batch_cnt].msg_hdr));
      msgs[batch_cnt].msg_hdr.msg_name = &target.addr;
      msgs[batch_cnt].msg_hdr.msg_namelen = target.addr_len;
      msgs[batch_cnt].msg_hdr.msg_iov = &iovs[batch_cnt];
      msgs[batch_cnt].msg_hdr.msg_iovlen = 1;
      msgs[batch_cnt].msg_len = 0;
      ++batch_cnt;
    }

    std::size_t sent = 0;
    while (sent < batch_cnt) {
      int r = ::sendmmsg(udp_fd, msgs.data() + sent, static_cast<unsigned int>(batch_cnt - sent), 0);
      if (r > 0) {
        sent += static_cast<std::size_t>(r);
      } else if (r < 0 && errno == EINTR) {
        continue;
      } else {
        break;
      }
    }
  }
  out.clear();
}

void AppendControlPing(std::vector<Packet>& out, uint32_t& ctrl_seq,
                       const std::shared_ptr<FecSharedState>& shared, uint64_t ts_us) {
  Packet p;
  p._Length = 0;
  const float fb_loss = shared ? shared->latest_loss_rate.load() : 0.0f;
  const uint8_t fb = static_cast<uint8_t>(std::min(fb_loss * 250.0f, 250.0f));
  p.PushFrontLE(ts_us);
  p.PushFrontLE(fb);
  p.PushFrontLE(MakeDword(++ctrl_seq, kPing));
  out.push_back(std::move(p));
}

void AppendControlFeedback(std::vector<Packet>& out, uint32_t& ctrl_seq,
                           const std::shared_ptr<FecSharedState>& shared, uint64_t echo_us) {
  Packet p;
  p._Length = 0;
  const uint8_t flags = kFeedback | (echo_us != 0 ? kEcho : 0);
  const float fb_loss = shared ? shared->latest_loss_rate.load() : 0.0f;
  const uint8_t fb = static_cast<uint8_t>(std::min(fb_loss * 250.0f, 250.0f));
  const float burst_f = shared ? shared->latest_burst_len.load() : 1.0f;
  const uint8_t burst_x10 = static_cast<uint8_t>(std::clamp(std::lround(burst_f * 10.0f), 10L, 255L));
  const uint8_t loss_gen = shared ? shared->latest_loss_gen.load() : 0;
  p.PushFrontLE(loss_gen);
  p.PushFrontLE(burst_x10);
  if (echo_us != 0) {
    p.PushFrontLE(echo_us);
  }
  p.PushFrontLE(fb);
  p.PushFrontLE(MakeDword(++ctrl_seq, flags));
  out.push_back(std::move(p));
}

struct EncoderControlState {
  uint32_t ctrl_seq = 0;
  std::chrono::steady_clock::time_point last_ping_time{};
  std::chrono::steady_clock::time_point last_notify_time{};
  std::chrono::steady_clock::time_point last_stale_log_time{};
};

void StepEncoderControlAndStats(const FecConfig& cfg,
                                const std::shared_ptr<FecSharedState>& shared,
                                FecStats* stats,
                                EncoderControlState& st,
                                std::vector<Packet>& out,
                                std::chrono::steady_clock::time_point now) {
  if (stats) {
    stats->Tick(now);
    if (shared) {
      stats->SetRttUs(shared->rtt_ewma_us.load());
      stats->SetPeerLoss(shared->peer_loss_rate.load());
    }
  }
  if (!shared) {
    return;
  }
  if (cfg.ping_interval_ms > 0) {
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - st.last_ping_time).count();
    if (st.last_ping_time.time_since_epoch().count() == 0 || elapsed >= static_cast<int64_t>(cfg.ping_interval_ms)) {
      if (shared->awaiting_ping_reply.load()) {
        uint32_t lost = ++shared->consecutive_ping_lost;
        if (cfg.ping_loss_threshold > 0 && lost == cfg.ping_loss_threshold && stats) {
          stats->PingTimeout();
        }
      }
      st.last_ping_time = now;
      auto now_us = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count());
      shared->last_ping_sent_us = now_us;
      shared->awaiting_ping_reply = true;
      AppendControlPing(out, st.ctrl_seq, shared, now_us);
    }
  }
  uint64_t echo = shared->pending_feedback_echo.load();
  if (echo != 0) {
    shared->pending_feedback_echo = 0;
    shared->pending_loss_notify = false;
    st.last_notify_time = now;
    AppendControlFeedback(out, st.ctrl_seq, shared, echo);
  } else if (shared->pending_loss_notify.load() &&
             (st.last_notify_time.time_since_epoch().count() == 0 ||
              std::chrono::duration_cast<std::chrono::milliseconds>(now - st.last_notify_time).count() >= 100)) {
    shared->pending_loss_notify = false;
    st.last_notify_time = now;
    AppendControlFeedback(out, st.ctrl_seq, shared, 0);
  }
  const auto fb_tp = shared->last_peer_fb_time.load();
  if (cfg.feedback_stale_ms > 0 && fb_tp.time_since_epoch().count() != 0) {
    auto stale_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - fb_tp).count();
    if (stale_ms >= static_cast<int64_t>(cfg.feedback_stale_ms) &&
        (st.last_stale_log_time.time_since_epoch().count() == 0 ||
         std::chrono::duration_cast<std::chrono::milliseconds>(now - st.last_stale_log_time).count() >=
             static_cast<int64_t>(cfg.feedback_stale_ms))) {
      st.last_stale_log_time = now;
      if (stats) {
        stats->FeedbackTimeout();
      }
    }
  }
}

void RunFecEncoderThread(int tun_fd, UdpDynMux::Channel* ch, std::vector<Filter*> raw_filters,
                         FecConfig cfg, std::shared_ptr<FecSharedState> shared,
                         AdaptiveOverhead* overhead_ctrl, FecStats* stats, int stop_evfd) {
  RS256::InitTables();
  auto codec = FecCodec::Create(cfg, true, shared, overhead_ctrl, nullptr);

  static constexpr std::size_t kSendBatch = 64;
  std::vector<struct iovec> iovs(kSendBatch);
  std::vector<struct mmsghdr> msgs(kSendBatch);
  std::vector<Packet> out;
  out.reserve(kSendBatch);

  EncoderControlState ctrl;
  auto last_codec_tick = std::chrono::steady_clock::now();

  struct pollfd pfds[2];
  pfds[0].fd = tun_fd;
  pfds[0].events = POLLIN;
  pfds[1].fd = stop_evfd;
  pfds[1].events = POLLIN;

  for (;;) {
    bool did_work = false;
    for (int burst = 0; burst < 32; ++burst) {
      Packet p;
      ssize_t n = ::read(tun_fd, p._Data.data() + p._Offset, Packet::kCapacity);
      if (n > 0) {
        p._Length = static_cast<std::size_t>(n);
        did_work = true;
        codec->OnPacket(std::move(p), out);
        if (out.size() >= 32) {
          FlushEncoderPackets(out, ch, raw_filters, iovs, msgs, stats);
        }
      } else if (n < 0 && errno == EINTR) {
        continue;
      } else {
        break;
      }
    }

    const auto now = std::chrono::steady_clock::now();
    StepEncoderControlAndStats(cfg, shared, stats, ctrl, out, now);

    if (!did_work || now - last_codec_tick >= std::chrono::microseconds(500)) {
      last_codec_tick = now;
      codec->Tick(out);
    }

    if (!out.empty()) {
      FlushEncoderPackets(out, ch, raw_filters, iovs, msgs, stats);
    }

    if (!did_work) {
      int pr = ::poll(pfds, 2, 2);
      if (pr < 0 && errno != EINTR) {
        break;
      }
      if (pr > 0 && (pfds[1].revents & POLLIN)) {
        break;
      }
    }
  }
}

void RunFecDecoderThread(int tun_fd, std::shared_ptr<FecRxRing> ring, std::vector<Filter*> raw_filters,
                         FecConfig cfg, std::shared_ptr<FecSharedState> shared,
                         LossPattern* loss_pattern, int rx_evfd, int stop_evfd) {
  RS256::InitTables();
  auto codec = FecCodec::Create(cfg, false, shared, nullptr, loss_pattern);
  std::vector<Packet> out;
  out.reserve(64);
  auto last_codec_tick = std::chrono::steady_clock::now();

  struct pollfd pfds[2];
  pfds[0].fd = rx_evfd;
  pfds[0].events = POLLIN;
  pfds[1].fd = stop_evfd;
  pfds[1].events = POLLIN;

  auto flush_tun = [&]() {
    for (auto& op : out) {
      if (op._Length > 0) {
        ssize_t wn = ::write(tun_fd, op._Data.data() + op._Offset, op._Length);
        (void)wn;
      }
    }
    out.clear();
  };

  for (;;) {
    bool did_work = false;
    for (int burst = 0; burst < 64; ++burst) {
      Packet p;
      std::size_t len = 0;
      if (!ring->Pop(p._Data.data() + p._Offset, len)) {
        break;
      }
      p._Length = len;
      did_work = true;
      for (auto* f : raw_filters) {
        f->ApplyRawSync(p._Data.data() + p._Offset, p._Length);
      }
      codec->OnPacket(std::move(p), out);
      if (!out.empty()) {
        flush_tun();
      }
    }

    const auto now = std::chrono::steady_clock::now();
    if (!did_work || now - last_codec_tick >= std::chrono::microseconds(500)) {
      last_codec_tick = now;
      codec->Tick(out);
      if (!out.empty()) {
        flush_tun();
      }
    }

    if (!did_work) {
      ring->consumer_sleeping.store(true, std::memory_order_seq_cst);
      if (!ring->Empty()) {
        ring->consumer_sleeping.store(false, std::memory_order_relaxed);
        continue;
      }
      int pr = ::poll(pfds, 2, 2);
      ring->consumer_sleeping.store(false, std::memory_order_relaxed);
      if (pr < 0 && errno != EINTR) {
        break;
      }
      if (pr > 0) {
        if (pfds[1].revents & POLLIN) {
          break;
        }
        if (pfds[0].revents & POLLIN) {
          uint64_t val = 0;
          ssize_t rn = ::read(rx_evfd, &val, sizeof(val));
          (void)rn;
        }
      }
    }
  }
}

} // namespace

FecPipeline::FecPipeline(boost::asio::io_context& io, std::shared_ptr<EndpointInput> in,
                         const std::vector<std::shared_ptr<Filter>>& filters,
                         std::shared_ptr<EndpointOutput> out, FecConfig cfg, bool is_encoder,
                         std::shared_ptr<FecSharedState> shared)
    : Pipeline(io, in, filters, out), _Cfg(cfg), _IsEncoder(is_encoder), _Shared(std::move(shared)) {
    if (_Cfg.stats) _Stats = _Cfg.stats.get();
    if (is_encoder) {
        _OverheadCtrl = AdaptiveOverhead::Create(cfg.algo, cfg.overhead, cfg.max_overhead,
                                                 cfg.safety_margin, cfg.loss_alpha);
        BOOST_LOG_TRIVIAL(info) << "FecPipeline(" << this << ") adaptive overhead: "
                                << _OverheadCtrl->Name() << " algo=" << (int)cfg.algo
                                << " alpha=" << cfg.loss_alpha
                                << " filters=" << _Filters.size();
    } else {
        if (cfg.test_drop_pattern > 0) {
            _LossPattern = LossPattern::Create(cfg.test_drop_pattern, cfg.test_drop_rate,
                                               cfg.test_drop_rate2, cfg.test_drop_burst);
            BOOST_LOG_TRIVIAL(info) << "FecPipeline(" << this << ") loss pattern: "
                                    << _LossPattern->Name() << " rate=" << cfg.test_drop_rate;
        }
    }
}

FecPipeline::~FecPipeline() = default;

uint32_t FecPipeline::BuildDword(uint32_t group_seq, uint8_t flags) const {
    return (group_seq & 0xFFFFFF) | (static_cast<uint32_t>(flags) << 24);
}

Omni::Fiber::Coroutine<ErrorCode> FecPipeline::ApplyFilters(Packet& p) {
    for (auto& f : _Filters) {
        boost::system::error_code err;
        if (!f->TryPipeSync(p, err)) {
            err = co_await f->Pipe(p, _Stop);
        }
        if (err) co_return err;
    }
    co_return ErrorCode{};
}

Omni::Fiber::Coroutine<void> FecPipeline::WriteCodecOutput(std::vector<Packet>& out) {
    if (out.empty()) co_return;
    if (_IsEncoder && !_Filters.empty()) {
        for (auto& op : out) {
            auto ferr = co_await ApplyFilters(op);
            if (ferr) {
                if (IsCritical(ferr)) {
                    BOOST_LOG_TRIVIAL(error) << "FecPipeline(" << this << ") filter error: " << ferr.message();
                    throw SystemError(ferr, "FecPipeline filter error");
                }
                co_return;
            }
        }
    }
    if (_Stats) _Stats->OutBatch(static_cast<uint32_t>(out.size()));
    auto werr = co_await _Out->WriteBatch(out, _Stop);
    if (werr) {
        if (_Stats && !IsCritical(werr))
            _Stats->BatchAbort(static_cast<uint32_t>(out.size()));
        if (IsCritical(werr)) {
            BOOST_LOG_TRIVIAL(error) << "FecPipeline(" << this << ") write error: " << werr.message();
            throw SystemError(werr, "FecPipeline write error");
        }
    }
    co_return;
}

Omni::Fiber::Coroutine<void> FecPipeline::Process() {
    bool all_raw_sync = true;
    std::vector<Filter*> raw_filters;
    raw_filters.reserve(_Filters.size());
    for (const auto& f : _Filters) {
        if (!f->SupportsRawSync()) {
            all_raw_sync = false;
            break;
        }
        raw_filters.push_back(f.get());
    }

    if (all_raw_sync) {
        const int mode = ResolveThreadMode(_Cfg.threads, true);
        if (_IsEncoder) {
            auto* in_tun = dynamic_cast<Tun*>(_In.get());
            auto* out_ch = dynamic_cast<UdpDynMux::Channel*>(_Out.get());
            if (in_tun != nullptr && out_ch != nullptr && in_tun->NativeFd() >= 0) {
                if (mode >= 2) {
                    int stop_evfd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
                    if (stop_evfd >= 0) {
                        BOOST_LOG_TRIVIAL(info) << "FecPipeline(" << this << ") mode=" << mode
                                                << " (dedicated FEC encoder thread)";
                        std::thread enc_thread(RunFecEncoderThread, in_tun->NativeFd(), out_ch,
                                               std::move(raw_filters), _Cfg, _Shared,
                                               _OverheadCtrl.get(), _Stats, stop_evfd);
                        co_await _Stop.GetFiberCancelEvent();
                        uint64_t one = 1;
                        ssize_t wr = ::write(stop_evfd, &one, sizeof(one));
                        (void)wr;
                        enc_thread.join();
                        ::close(stop_evfd);
                        co_return;
                    }
                } else {
                    BOOST_LOG_TRIVIAL(info) << "FecPipeline(" << this << ") mode=" << mode
                                            << " (inline main-thread FEC encoder)";
                    RS256::InitTables();
                    auto codec = FecCodec::Create(_Cfg, true, _Shared, _OverheadCtrl.get(), nullptr);
                    static constexpr std::size_t kSendBatch = 64;
                    std::vector<struct iovec> iovs(kSendBatch);
                    std::vector<struct mmsghdr> msgs(kSendBatch);
                    std::vector<Packet> out;
                    out.reserve(kSendBatch);
                    EncoderControlState ctrl;
                    auto last_codec_tick = std::chrono::steady_clock::now();
                    boost::asio::steady_timer timer(_Io);
                    const int tun_fd = in_tun->NativeFd();

                    while (!_Stop.IsTriggered()) {
                        bool did_work = false;
                        for (int burst = 0; burst < 32; ++burst) {
                            Packet p;
                            ssize_t n = ::read(tun_fd, p._Data.data() + p._Offset, Packet::kCapacity);
                            if (n > 0) {
                                p._Length = static_cast<std::size_t>(n);
                                did_work = true;
                                codec->OnPacket(std::move(p), out);
                                if (out.size() >= 32) {
                                    FlushEncoderPackets(out, out_ch, raw_filters, iovs, msgs, _Stats);
                                }
                            } else if (n < 0 && errno == EINTR) {
                                continue;
                            } else {
                                break;
                            }
                        }

                        const auto now = std::chrono::steady_clock::now();
                        StepEncoderControlAndStats(_Cfg, _Shared, _Stats, ctrl, out, now);
                        if (!did_work || now - last_codec_tick >= std::chrono::microseconds(500)) {
                            last_codec_tick = now;
                            codec->Tick(out);
                        }
                        if (!out.empty()) {
                            FlushEncoderPackets(out, out_ch, raw_filters, iovs, msgs, _Stats);
                        }

                        if (!did_work) {
                            timer.expires_after(std::chrono::milliseconds(2));
                            co_await Omni::Fiber::Select(
                                Omni::Fiber::SelectPair(_Stop.GetFiberCancelEvent(), [] {}),
                                Omni::Fiber::SelectPair(
                                    in_tun->NativeStream().async_wait(
                                        boost::asio::posix::stream_descriptor::wait_read,
                                        boost::asio::bind_cancellation_slot(_Stop.AsioSlot().Slot(),
                                                                            Omni::Fiber::AsioUseFiber)),
                                    Omni::Fiber::AsioApply([](auto ec) { return ec; })),
                                Omni::Fiber::SelectPair(
                                    timer.async_wait(boost::asio::bind_cancellation_slot(_Stop.AsioSlot().Slot(),
                                                                                       Omni::Fiber::AsioUseFiber)),
                                    Omni::Fiber::AsioApply([](auto ec) { return ec; })));
                        }
                    }
                    co_return;
                }
            } else if (in_tun != nullptr && in_tun->NativeFd() >= 0) {
                BOOST_LOG_TRIVIAL(info) << "FecPipeline(" << this << ") mode=" << mode
                                        << " (inline generic-endpoint FEC encoder)";
                RS256::InitTables();
                auto codec = FecCodec::Create(_Cfg, true, _Shared, _OverheadCtrl.get(), nullptr);
                std::vector<Packet> out;
                out.reserve(64);
                EncoderControlState ctrl;
                auto last_codec_tick = std::chrono::steady_clock::now();
                boost::asio::steady_timer timer(_Io);
                const int tun_fd = in_tun->NativeFd();

                auto flush_generic_out = [&](std::vector<Packet>& batch) -> Omni::Fiber::Coroutine<void> {
                    if (batch.empty()) {
                        co_return;
                    }
                    if (_Stats) {
                        _Stats->OutBatch(static_cast<uint32_t>(batch.size()));
                    }
                    for (auto& op : batch) {
                        if (op._Length == 0) {
                            continue;
                        }
                        for (auto* f : raw_filters) {
                            f->ApplyRawSync(op._Data.data() + op._Offset, op._Length);
                        }
                        ErrorCode ec;
                        if (!_Out->TryWriteSync(op, ec)) {
                            ec = co_await _Out->Write(op, _Stop);
                        }
                        if (ec && IsCritical(ec)) {
                            BOOST_LOG_TRIVIAL(error) << "FecPipeline(" << this << ") write error: " << ec.message();
                            batch.clear();
                            throw SystemError(ec, "FecPipeline write error");
                        }
                    }
                    batch.clear();
                };

                while (!_Stop.IsTriggered()) {
                    int read_cnt = 0;
                    bool hit_eagain = false;
                    for (int burst = 0; burst < 32; ++burst) {
                        Packet p;
                        ssize_t n = ::read(tun_fd, p._Data.data() + p._Offset, Packet::kCapacity);
                        if (n > 0) {
                            p._Length = static_cast<std::size_t>(n);
                            ++read_cnt;
                            codec->OnPacket(std::move(p), out);
                            if (out.size() >= 32) {
                                co_await flush_generic_out(out);
                            }
                        } else if (n < 0 && errno == EINTR) {
                            continue;
                        } else {
                            hit_eagain = true;
                            break;
                        }
                    }

                    const auto now = std::chrono::steady_clock::now();
                    StepEncoderControlAndStats(_Cfg, _Shared, _Stats, ctrl, out, now);
                    if (read_cnt == 0 || now - last_codec_tick >= std::chrono::microseconds(500)) {
                        last_codec_tick = now;
                        codec->Tick(out);
                    }
                    if (!out.empty()) {
                        co_await flush_generic_out(out);
                    }

                    if (!hit_eagain && read_cnt == 32) {
                        // Yield briefly to io_context so outer transport RX/ACKs and pacing timers stay interleaved
                        timer.expires_after(std::chrono::microseconds(0));
                        co_await timer.async_wait(Omni::Fiber::AsioUseFiber);
                    } else {
                        timer.expires_after(std::chrono::milliseconds(2));
                        co_await Omni::Fiber::Select(
                            Omni::Fiber::SelectPair(_Stop.GetFiberCancelEvent(), [] {}),
                            Omni::Fiber::SelectPair(
                                in_tun->NativeStream().async_wait(
                                    boost::asio::posix::stream_descriptor::wait_read,
                                    boost::asio::bind_cancellation_slot(_Stop.AsioSlot().Slot(),
                                                                        Omni::Fiber::AsioUseFiber)),
                                Omni::Fiber::AsioApply([](auto ec) { return ec; })),
                            Omni::Fiber::SelectPair(
                                timer.async_wait(boost::asio::bind_cancellation_slot(_Stop.AsioSlot().Slot(),
                                                                                   Omni::Fiber::AsioUseFiber)),
                                Omni::Fiber::AsioApply([](auto ec) { return ec; })));
                    }
                }
                co_return;
            }
        } else {
            auto* in_ch = dynamic_cast<UdpDynMux::Channel*>(_In.get());
            auto* out_tun = dynamic_cast<Tun*>(_Out.get());
            if (in_ch != nullptr && out_tun != nullptr && out_tun->NativeFd() >= 0 && mode >= 3) {
                int rx_evfd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
                int stop_evfd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
                if (rx_evfd >= 0 && stop_evfd >= 0) {
                    BOOST_LOG_TRIVIAL(info) << "FecPipeline(" << this << ") mode=" << mode
                                            << " (dedicated FEC decoder thread)";
                    auto ring = std::make_shared<FecRxRing>(rx_evfd);
                    in_ch->SetDirectRawRx([ring](uint8_t* data, std::size_t len) -> bool {
                        ring->Push(data, len);
                        return true;
                    });
                    std::thread dec_thread(RunFecDecoderThread, out_tun->NativeFd(), ring,
                                           std::move(raw_filters), _Cfg, _Shared,
                                           _LossPattern.get(), rx_evfd, stop_evfd);
                    co_await _Stop.GetFiberCancelEvent();
                    in_ch->ClearDirectRawRx();
                    uint64_t one = 1;
                    ssize_t wr = ::write(stop_evfd, &one, sizeof(one));
                    (void)wr;
                    dec_thread.join();
                    ::close(stop_evfd);
                    ::close(rx_evfd);
                    co_return;
                }
                if (rx_evfd >= 0) ::close(rx_evfd);
                if (stop_evfd >= 0) ::close(stop_evfd);
            }
            if (_In->SupportsDirectRawRx() && out_tun != nullptr && out_tun->NativeFd() >= 0) {
                BOOST_LOG_TRIVIAL(info) << "FecPipeline(" << this << ") mode=" << mode
                                        << " (inline main-thread FEC decoder)";
                RS256::InitTables();
                struct InlineDecState {
                    std::unique_ptr<FecCodec> codec;
                    std::vector<Packet> out;
                    std::vector<Filter*> filters;
                    int tun_fd = -1;
                    void Flush() {
                        for (auto& op : out) {
                            if (op._Length > 0) {
                                ssize_t wn = ::write(tun_fd, op._Data.data() + op._Offset, op._Length);
                                (void)wn;
                            }
                        }
                        out.clear();
                    }
                };
                auto state = std::make_shared<InlineDecState>();
                state->codec = FecCodec::Create(_Cfg, false, _Shared, nullptr, _LossPattern.get());
                state->out.reserve(64);
                state->filters = std::move(raw_filters);
                state->tun_fd = out_tun->NativeFd();

                _In->SetDirectRawRx([state](uint8_t* data, std::size_t len) -> bool {
                    for (auto* f : state->filters) {
                        f->ApplyRawSync(data, len);
                    }
                    Packet p(len);
                    if (len > 0) {
                        std::memcpy(p._Data.data() + p._Offset, data, len);
                    }
                    state->codec->OnPacket(std::move(p), state->out);
                    if (!state->out.empty()) {
                        state->Flush();
                    }
                    return true;
                });

                boost::asio::steady_timer timer(_Io);
                while (!_Stop.IsTriggered()) {
                    timer.expires_after(std::chrono::milliseconds(2));
                    auto [stopped, ec] = co_await Omni::Fiber::Select(
                        Omni::Fiber::SelectPair(_Stop.GetFiberCancelEvent(), [] {}),
                        Omni::Fiber::SelectPair(
                            timer.async_wait(boost::asio::bind_cancellation_slot(_Stop.AsioSlot().Slot(),
                                                                               Omni::Fiber::AsioUseFiber)),
                            Omni::Fiber::AsioApply([](auto e) { return e; })));
                    if (stopped || _Stop.IsTriggered()) {
                        break;
                    }
                    state->codec->Tick(state->out);
                    if (!state->out.empty()) {
                        state->Flush();
                    }
                }
                _In->ClearDirectRawRx();
                co_return;
            }
        }
    }

    auto& fiber = co_await Omni::Fiber::GetCurrentFiber();
    auto codec = FecCodec::Create(_Cfg, _IsEncoder, _Shared, _OverheadCtrl.get(), _LossPattern.get());

    auto q = std::make_shared<std::deque<Packet>>();
    auto reader_done = std::make_shared<bool>(false);
    fiber.Spawn("fec-reader", [this, q, reader_done]() -> Omni::Fiber::Coroutine<void> {
        while (!_Stop.IsTriggered()) {
            Packet p;
            auto err = co_await _In->Read(p, _Stop);
            if (err) {
                if (err == ErrorCode{AppErrorCategory::kEndOfStream, kAppError}) { *reader_done = true; break; }
                if (err == ErrorCode{AppErrorCategory::kOperationAborted, kAppError}) continue;
                if (IsCritical(err)) { BOOST_LOG_TRIVIAL(error) << "FecPipeline(" << this << ") read error: " << err.message(); throw SystemError(err, "FecPipeline read error"); }
                BOOST_LOG_TRIVIAL(warning) << "FecPipeline(" << this << ") read warning: " << err.message(); continue;
            }
            q->push_back(std::move(p));
            while (!_Stop.IsTriggered()) {
                Packet p2;
                if (_In->TryRead(p2)) break;
                q->push_back(std::move(p2));
            }
            if (_Stats) _Stats->SetQueueDepthPeak(static_cast<uint32_t>(q->size()));
        }
    });

    auto poll_timer = std::make_shared<boost::asio::steady_timer>(_Io);
    std::vector<Packet> out;
    out.reserve(64);
    auto last_codec_tick = std::chrono::steady_clock::now();

    while (!_Stop.IsTriggered()) {
        const auto now = std::chrono::steady_clock::now();

        if (_Stats) {
            _Stats->Tick(now);
            if (_Shared) {
                _Stats->SetRttUs(_Shared->rtt_ewma_us);
                _Stats->SetPeerLoss(_Shared->peer_loss_rate);
            }
        }

        if (_IsEncoder && _Shared) {
            if (_Cfg.ping_interval_ms > 0) {
                auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - _LastPingTime).count();
                if (_LastPingTime.time_since_epoch().count() == 0 || elapsed >= _Cfg.ping_interval_ms) {
                    if (_Shared->awaiting_ping_reply) {
                        _Shared->consecutive_ping_lost++;
                        if (_Cfg.ping_loss_threshold > 0 &&
                            _Shared->consecutive_ping_lost == _Cfg.ping_loss_threshold) {
                            if (_Stats) _Stats->PingTimeout();
                            BOOST_LOG_TRIVIAL(warning)
                                << "FecPipeline(" << this << ") consecutive PING loss reached "
                                << _Shared->consecutive_ping_lost;
                        }
                    }
                    _LastPingTime = now;
                    auto now_us = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count());
                    _Shared->last_ping_sent_us = now_us;
                    _Shared->awaiting_ping_reply = true;
                    co_await SendPing(now_us);
                }
            }
            if (_Shared->pending_feedback_echo != 0) {
                uint64_t echo = _Shared->pending_feedback_echo;
                _Shared->pending_feedback_echo = 0;
                _Shared->pending_loss_notify = false;
                _LastNotifyTime = now;
                co_await SendFeedback(echo);
            } else if (_Shared->pending_loss_notify &&
                       (_LastNotifyTime.time_since_epoch().count() == 0 ||
                        std::chrono::duration_cast<std::chrono::milliseconds>(now - _LastNotifyTime).count() >= 100)) {
                _Shared->pending_loss_notify = false;
                _LastNotifyTime = now;
                co_await SendFeedback(0);
            }
            const auto fb_tp = _Shared->last_peer_fb_time.load();
            if (_Cfg.feedback_stale_ms > 0 && fb_tp.time_since_epoch().count() != 0) {
                auto stale_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - fb_tp).count();
                if (stale_ms >= static_cast<int64_t>(_Cfg.feedback_stale_ms) &&
                    (_LastStaleLogTime.time_since_epoch().count() == 0 ||
                     std::chrono::duration_cast<std::chrono::milliseconds>(now - _LastStaleLogTime).count() >=
                         static_cast<int64_t>(_Cfg.feedback_stale_ms))) {
                    _LastStaleLogTime = now;
                    if (_Stats) _Stats->FeedbackTimeout();
                }
            }
        }

        const bool tick_due = q->empty() || (now - last_codec_tick >= std::chrono::microseconds(250));
        if (tick_due) {
            last_codec_tick = now;
            out.clear();
            codec->Tick(out);
            if (!out.empty()) {
                co_await WriteCodecOutput(out);
            }
        }

        if (q->empty()) {
            if (*reader_done) break;
            poll_timer->expires_after(std::chrono::microseconds(200));
            co_await poll_timer->async_wait(Omni::Fiber::AsioUseFiber);
            continue;
        }

        for (int burst = 0; burst < 32 && !q->empty() && !_Stop.IsTriggered(); ++burst) {
            Packet p = std::move(q->front());
            q->pop_front();
            if (!_IsEncoder && !_Filters.empty()) {
                auto ferr = co_await ApplyFilters(p);
                if (ferr) {
                    if (IsCritical(ferr)) {
                        BOOST_LOG_TRIVIAL(error) << "FecPipeline(" << this << ") filter error: " << ferr.message();
                        throw SystemError(ferr, "FecPipeline filter error");
                    }
                    continue;
                }
            }
            out.clear();
            codec->OnPacket(std::move(p), out);
            if (!out.empty()) {
                co_await WriteCodecOutput(out);
            }
        }
    }
    co_return;
}

Omni::Fiber::Coroutine<void> FecPipeline::SendPing(uint64_t timestamp_us) {
    Packet out; out._Length = 0;
    const uint8_t flags = kPing;
    float fb_loss_ping = _Shared ? _Shared->latest_loss_rate.load() : 0.0f;
    uint8_t fb_ping = static_cast<uint8_t>(std::min(fb_loss_ping * 250.0f, 250.0f));
    out.PushFrontLE(timestamp_us);
    out.PushFrontLE(fb_ping);
    out.PushFrontLE(BuildDword(++_GroupSeq, flags));
    if (!_Filters.empty()) {
        auto ferr = co_await ApplyFilters(out);
        if (ferr) {
            if (IsCritical(ferr)) throw SystemError(ferr, "FecPipeline SendPing filter error");
            co_return;
        }
    }
    auto err = co_await _Out->Write(out, _Stop);
    if (err && IsCritical(err)) { BOOST_LOG_TRIVIAL(error) << "FecPipeline(" << this << ") SendPing write error: " << err.message(); throw SystemError(err, "FecPipeline SendPing write error"); }
    co_return;
}

Omni::Fiber::Coroutine<void> FecPipeline::SendFeedback(uint64_t echo_us) {
    Packet out; out._Length = 0;
    const uint8_t flags = kFeedback | (echo_us != 0 ? kEcho : 0);
    float fb_loss_fb = _Shared ? _Shared->latest_loss_rate.load() : 0.0f;
    uint8_t fb_fb = static_cast<uint8_t>(std::min(fb_loss_fb * 250.0f, 250.0f));
    float burst_f = _Shared ? _Shared->latest_burst_len.load() : 1.0f;
    uint8_t burst_x10 = static_cast<uint8_t>(std::clamp(std::lround(burst_f * 10.0f), 10L, 255L));
    uint8_t loss_gen = _Shared ? _Shared->latest_loss_gen.load() : 0;
    out.PushFrontLE(loss_gen);
    out.PushFrontLE(burst_x10);
    if (echo_us != 0) {
        out.PushFrontLE(echo_us);
    }
    out.PushFrontLE(fb_fb);
    out.PushFrontLE(BuildDword(++_GroupSeq, flags));
    if (!_Filters.empty()) {
        auto ferr = co_await ApplyFilters(out);
        if (ferr) {
            if (IsCritical(ferr)) throw SystemError(ferr, "FecPipeline SendFeedback filter error");
            co_return;
        }
    }
    auto err = co_await _Out->Write(out, _Stop);
    if (err && IsCritical(err)) { BOOST_LOG_TRIVIAL(error) << "FecPipeline(" << this << ") SendFeedback write error: " << err.message(); throw SystemError(err, "FecPipeline SendFeedback write error"); }
    co_return;
}

} // namespace gh
