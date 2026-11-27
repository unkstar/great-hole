#include "FecPipeline.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <memory>
#include <utility>

#include <boost/asio/steady_timer.hpp>
#include <boost/log/trivial.hpp>

#include "AdaptiveOverhead.hpp"
#include "Asio.hpp"
#include "Coroutine.hpp"
#include "ErrorCode.hpp"
#include "FecStats.hpp"
#include "GetCurrentFiber.hpp"
#include "LossPattern.hpp"
#include "Packet.hpp"
#include "RemoteCall.hpp"

namespace gh {

using namespace fec_wire;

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
        auto err = co_await f->Pipe(p, _Stop);
        if (err) co_return err;
    }
    co_return ErrorCode{};
}

Omni::Fiber::Coroutine<void> FecPipeline::WriteCodecOutput(std::vector<Packet>& out) {
    if (out.empty()) co_return;
    // On encoder (TUN -> UDP), apply configured wire filters AFTER FEC encoding.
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

        // Transport-level PING / FEEDBACK (encoder side only: out=UDP channel).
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
                // Immediate unsolicited loss/burst feedback on sharp loss spike
                _Shared->pending_loss_notify = false;
                _LastNotifyTime = now;
                co_await SendFeedback(0);
            }
            if (_Cfg.feedback_stale_ms > 0 &&
                _Shared->last_peer_fb_time.time_since_epoch().count() != 0) {
                auto stale_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    now - _Shared->last_peer_fb_time)
                                    .count();
                if (stale_ms >= static_cast<int64_t>(_Cfg.feedback_stale_ms) &&
                    (_LastStaleLogTime.time_since_epoch().count() == 0 ||
                     std::chrono::duration_cast<std::chrono::milliseconds>(now - _LastStaleLogTime).count() >=
                         static_cast<int64_t>(_Cfg.feedback_stale_ms))) {
                    _LastStaleLogTime = now;
                    if (_Stats) _Stats->FeedbackTimeout();
                }
            }
        }

        // Rate-limit codec->Tick to <= every 250us (or whenever queue is idle),
        // avoiding an expensive timer/slot scan on every single arriving packet.
        const bool tick_due = q->empty() ||
                              (now - last_codec_tick >= std::chrono::microseconds(250));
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

        // Drain up to 32 queued packets before re-checking timers/control
        for (int burst = 0; burst < 32 && !q->empty() && !_Stop.IsTriggered(); ++burst) {
            Packet p = std::move(q->front());
            q->pop_front();
            // On decoder (UDP -> TUN), apply configured wire filters BEFORE FEC decoding.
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
    // Control packets never carry inline IV bytes; do not set iv_len bits in flags.
    const uint8_t flags = kPing;
    float fb_loss_ping = _Shared ? _Shared->latest_loss_rate : 0.0f;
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
    float fb_loss_fb = _Shared ? _Shared->latest_loss_rate : 0.0f;
    uint8_t fb_fb = static_cast<uint8_t>(std::min(fb_loss_fb * 250.0f, 250.0f));
    float burst_f = _Shared ? _Shared->latest_burst_len : 1.0f;
    uint8_t burst_x10 = static_cast<uint8_t>(std::clamp(std::lround(burst_f * 10.0f), 10L, 255L));
    uint8_t loss_gen = _Shared ? _Shared->latest_loss_gen : 0;
    // Wire layout: [dw:4][fb:1]([echo_us:8] if kEcho)[burst_x10:1][loss_gen:1]
    // Backward-compatible with 13-byte legacy FEEDBACK (decoder checks remaining bytes >= 2).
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
