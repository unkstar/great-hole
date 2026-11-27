#include "RsCodec.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <span>

#include <boost/log/trivial.hpp>

#include "AdaptiveOverhead.hpp"
#include "FecStats.hpp"
#include "LossPattern.hpp"
#include "RS256.hpp"

namespace gh {

using namespace fec_wire;

RsCodec::RsCodec(const FecConfig& cfg, bool is_encoder, std::shared_ptr<FecSharedState> shared,
                 AdaptiveOverhead* overhead_ctrl, LossPattern* loss_pattern)
    : _Cfg(cfg), _IsEncoder(is_encoder), _Shared(std::move(shared)),
      _OverheadCtrl(overhead_ctrl), _LossPattern(loss_pattern),
      _LastAppliedOverhead(cfg.overhead) {
    if (_Cfg.stats) _Stats = _Cfg.stats.get();
    _ActiveRepairSlots.reserve(64);
    _RepairBufPool.reserve(kMaxRepairPool);
}

uint32_t RsCodec::RsSymbolSize(const FecConfig& cfg) {
    uint32_t T = cfg.symbol_size;
    if (T == 0) {
        T = cfg.mtu - 28 - 20;
        if (T < 64) T = 64;
    }
    return T;
}

uint8_t RsCodec::BuildFlags() const {
    return 0;
}

uint32_t RsCodec::BuildDword(uint32_t seq, uint8_t flags) const {
    return (seq & kSeqMask) | (static_cast<uint32_t>(flags) << 24);
}

void RsCodec::OnPacket(Packet&& p, std::vector<Packet>& out) {
    if (_IsEncoder) {
        EncodePacket(std::move(p), out);
    } else {
        DecodePacket(std::move(p), out);
    }
}

void RsCodec::DrainPacedQueue(std::deque<QueuedPacket>& q,
                              std::chrono::steady_clock::time_point& last_send,
                              int64_t base_interval_us, uint32_t max_age_ms,
                              const std::chrono::steady_clock::time_point& now,
                              std::vector<Packet>& out) {
    // Drop packets that have aged past usefulness before sending
    const auto max_age = std::chrono::milliseconds(max_age_ms);
    while (!q.empty() && (now - q.front().enqueued) > max_age) {
        q.pop_front();
    }
    if (q.empty()) return;

    const size_t qsz = q.size();
    // Adaptive pacing:
    //   - Low/moderate rate (qsz <= 4): full base_interval_us spacing so repairs/copies
    //     stay separated outside 2-3 packet network bursts.
    //   - High throughput (qsz > 4): shrink interval inversely with backlog and drain
    //     multiple packets per tick so 100+ Mbps streams never accumulate stale queues.
    int64_t interval_us = base_interval_us;
    if (qsz > 4) {
        interval_us = std::max<int64_t>(50, (base_interval_us * 4) / static_cast<int64_t>(qsz));
    }
    const bool ready = (last_send.time_since_epoch().count() == 0) ||
                       (std::chrono::duration_cast<std::chrono::microseconds>(now - last_send).count() >= interval_us);
    if (!ready) return;

    const size_t batch_drain = (qsz > 32) ? std::min<size_t>(qsz / 8, 16) : 1;
    for (size_t i = 0; i < batch_drain && !q.empty(); ++i) {
        out.push_back(std::move(q.front().pkt));
        q.pop_front();
    }
    last_send = now;
}

void RsCodec::Tick(std::vector<Packet>& out) {
    const auto now = std::chrono::steady_clock::now();
    if (_IsEncoder) {
        if (_RsHaveBatch && now - _RsBatchStartTime >= std::chrono::milliseconds(_Cfg.timeout_ms)) {
            if (_Stats) { _Stats->BatchFlushTimeout(); _Stats->AddBatchSize(_RsBatch.size()); }
            SendRsRepair(_RsBatch, _RsBatchStartSeq);
            _RsBatch.clear();
            _RsHaveBatch = false;
        }
        const uint32_t repair_max_age = std::max<uint32_t>(_Cfg.decode_timeout_ms / 2, 150u);
        DrainPacedQueue(_RsPendingRepairs, _RsLastRepairSend, 1000, repair_max_age, now, out);
        DrainPacedQueue(_PendingSmall, _LastSmallSend, 2000, 120, now, out);
    } else {
        // Rate-limit periodic decoder maintenance to ~1ms cadence
        if (_LastCleanupTick.time_since_epoch().count() == 0 ||
            std::chrono::duration_cast<std::chrono::microseconds>(now - _LastCleanupTick).count() >= 1000) {
            _LastCleanupTick = now;
            FlushIdleWireTracker(now);
            UpdateLossRate(now);
            CleanupStaleBatches(now, out);
        }
    }
}

void RsCodec::MaybeUpdateOverheadCtrl(const std::chrono::steady_clock::time_point& now) {
    if (!_OverheadCtrl || !_Shared) return;

    float sample = _Shared->peer_loss_rate;
    // If feedback has gone stale (> feedback_stale_ms), don't let an old 0% sample
    // strip protection or an old 50% sample pin overhead forever; use configured floor.
    if (_Cfg.feedback_stale_ms > 0 &&
        _Shared->last_peer_fb_time.time_since_epoch().count() != 0 &&
        std::chrono::duration_cast<std::chrono::milliseconds>(now - _Shared->last_peer_fb_time).count() >=
            static_cast<int64_t>(_Cfg.feedback_stale_ms)) {
        return;
    }

    const bool gen_changed = (_Shared->peer_loss_gen != _LastPeerLossGen);
    const bool big_jump = (_LastFedPeerLoss < 0.0f) || (std::fabs(sample - _LastFedPeerLoss) >= 0.02f);
    const bool interval_due =
        (_LastOverheadUpdate.time_since_epoch().count() == 0) ||
        (std::chrono::duration_cast<std::chrono::milliseconds>(now - _LastOverheadUpdate).count() >= 200);

    // Rate-limit controller updates to once per new feedback window / >= 200ms
    // (or immediately on a >= 2% jump) so per-batch calls never oversample stale values.
    if (gen_changed || big_jump || interval_due) {
        _OverheadCtrl->Update(sample);
        _LastOverheadUpdate = now;
        _LastPeerLossGen = _Shared->peer_loss_gen;
        _LastFedPeerLoss = sample;
    }
}

void RsCodec::FinalizeWireSeq(uint32_t seq) {
    const bool rx = GetWireBit(seq);
    _WinTotal++;
    if (!rx) {
        _WinLost++;
        _CurBurst++;
        if (_CurBurst > _WinMaxBurst) _WinMaxBurst = _CurBurst;
        if (_Stats) _Stats->DecMissing();
    } else if (_CurBurst > 0) {
        _WinBurstSum += _CurBurst;
        _WinBurstCount++;
        _CurBurst = 0;
    }
    _WireEvalSeq = (seq + 1) & kSeqMask;
}

void RsCodec::RecordWireSource(uint32_t seq, const std::chrono::steady_clock::time_point& now) {
    if (!_WireInit) {
        _WireInit = true;
        _WireMaxSeq = seq;
        _WireEvalSeq = seq;
        _WireLastAdvance = now;
        _WireRxBits.fill(0);
        SetWireBit(seq);
        return;
    }

    const int32_t diff = SeqDiff24(seq, _WireMaxSeq);
    if (diff > 0) {
        if (diff > 4096) {
            // Peer restarted or discontinuous sequence jump: resync tracker cleanly
            _WireMaxSeq = seq;
            _WireEvalSeq = seq;
            _WireLastAdvance = now;
            _WireRxBits.fill(0);
            SetWireBit(seq);
            _CurBurst = 0;
            return;
        }
        if (static_cast<uint32_t>(diff) >= kWireWin - kWireGrace) {
            // Finalize all pending entries in [_WireEvalSeq .. _WireMaxSeq] before clearing
            while (SeqDiff24(_WireMaxSeq, _WireEvalSeq) >= 0) {
                FinalizeWireSeq(_WireEvalSeq);
            }
            // Account for the intervening gap (_WireMaxSeq + 1 .. seq - 1) directly as lost
            const uint32_t gap = static_cast<uint32_t>(diff - 1);
            if (gap > 0) {
                _WinTotal += gap;
                _WinLost += gap;
                _CurBurst += gap;
                if (_CurBurst > _WinMaxBurst) _WinMaxBurst = _CurBurst;
                if (_Stats) {
                    for (uint32_t g = 0; g < gap; g++) _Stats->DecMissing();
                }
            }
            _WireRxBits.fill(0);
            SetWireBit(seq);
            _WireMaxSeq = seq;
            _WireEvalSeq = seq;
        } else {
            // Invariant: SeqDiff24(seq, _WireEvalSeq) < kWireWin, so clearing
            // (_WireMaxSeq + 1 .. seq) never aliases [_WireEvalSeq .. _WireMaxSeq].
            for (uint32_t s = (_WireMaxSeq + 1) & kSeqMask;; s = (s + 1) & kSeqMask) {
                ClearWireBit(s);
                if (s == seq) break;
            }
            SetWireBit(seq);
            _WireMaxSeq = seq;
            while (SeqDiff24(_WireMaxSeq, _WireEvalSeq) > static_cast<int32_t>(kWireGrace)) {
                FinalizeWireSeq(_WireEvalSeq);
            }
        }
        _WireLastAdvance = now;
    } else {
        // Reordered or duplicate packet: only mark if not yet finalized (idempotent)
        if (SeqDiff24(seq, _WireEvalSeq) >= 0) {
            SetWireBit(seq);
        }
    }
}

void RsCodec::FlushIdleWireTracker(const std::chrono::steady_clock::time_point& now) {
    if (!_WireInit) return;
    if (SeqDiff24(_WireMaxSeq, _WireEvalSeq) < 0) return;
    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - _WireLastAdvance).count() < 120) {
        return;
    }
    while (SeqDiff24(_WireMaxSeq, _WireEvalSeq) >= 0) {
        FinalizeWireSeq(_WireEvalSeq);
    }
}

void RsCodec::UpdateLossRate(const std::chrono::steady_clock::time_point& now) {
    if (!_Shared) return;

    // Responsive raw-loss window: ~150-200 shards or 500ms (>=15 shards) / 1000ms (>=5 shards).
    // Report unsmoothed raw window loss so the sender's AdaptiveOverhead performs smoothing
    // and burst detection ONCE without double-smoothing lag.
    const uint32_t cfg_groups = (_Cfg.loss_window_groups > 0) ? _Cfg.loss_window_groups : 50u;
    const uint32_t sample_win = std::clamp(cfg_groups * 4u, 40u, 200u);
    const int64_t elapsed_ms =
        (_LastLossUpdate.time_since_epoch().count() == 0)
            ? 1000
            : std::chrono::duration_cast<std::chrono::milliseconds>(now - _LastLossUpdate).count();

    const bool rs_ready = (_WinTotal >= sample_win) ||
                          (elapsed_ms >= 500 && _WinTotal >= 15) ||
                          (elapsed_ms >= 1000 && _WinTotal >= 5);

    if (rs_ready) {
        const float raw_loss = static_cast<float>(_WinLost) / static_cast<float>(_WinTotal);
        uint32_t b_sum = _WinBurstSum;
        uint32_t b_cnt = _WinBurstCount;
        if (_CurBurst > 0) {
            b_sum += _CurBurst;
            b_cnt++;
        }
        float win_burst = 1.0f;
        if (b_cnt > 0) {
            const float avg_b = static_cast<float>(b_sum) / static_cast<float>(b_cnt);
            win_burst = std::clamp(avg_b, 1.0f, 3.0f);
        }

        const float prev_loss = _Shared->latest_loss_rate;
        _Shared->latest_loss_rate = raw_loss;
        if (raw_loss < 0.005f) {
            _Shared->latest_burst_len = 0.80f * _Shared->latest_burst_len + 0.20f * 1.0f;
        } else {
            const float ba = (win_burst > _Shared->latest_burst_len) ? 0.45f : 0.25f;
            _Shared->latest_burst_len = ba * win_burst + (1.0f - ba) * _Shared->latest_burst_len;
        }
        _Shared->latest_loss_gen++;
        if (raw_loss - prev_loss >= 0.03f) {
            _Shared->pending_loss_notify = true;
        }
        if (_Stats) _Stats->SetLossRate(_Shared->latest_loss_rate);
        _WinTotal = 0;
        _WinLost = 0;
        _WinBurstSum = 0;
        _WinBurstCount = 0;
        _WinMaxBurst = 0;
        _SmallWinTotal = 0;
        _SmallWinLost = 0;
        _LastLossUpdate = now;
        return;
    }

    // Fallback when RS source traffic is completely idle and only small packets flow
    if (_WinTotal == 0 && elapsed_ms >= 1000 && _SmallWinTotal >= 20) {
        const float small_loss = static_cast<float>(_SmallWinLost) / static_cast<float>(_SmallWinTotal);
        const float prev_loss = _Shared->latest_loss_rate;
        _Shared->latest_loss_rate = small_loss;
        _Shared->latest_loss_gen++;
        if (small_loss - prev_loss >= 0.03f) {
            _Shared->pending_loss_notify = true;
        }
        if (_Stats) _Stats->SetLossRate(_Shared->latest_loss_rate);
        _SmallWinTotal = 0;
        _SmallWinLost = 0;
        _LastLossUpdate = now;
    }
}

void RsCodec::ReleaseRepairSlot(uint32_t slot_idx) {
    auto& r = _RsRepairs[slot_idx];
    if (!r.data.empty()) {
        if (_RepairBufPool.size() < kMaxRepairPool) {
            r.data.clear();
            _RepairBufPool.push_back(std::move(r.data));
        } else {
            std::vector<uint8_t>().swap(r.data);
        }
    }
    r.valid = false;
    r.completed = false;
    r.mask.fill(0);
    r.last_fail_mask.fill(0);
    r.last_fail_missing = 0;
    UntrackActiveSlot(slot_idx);
}

void RsCodec::TrackActiveSlot(uint32_t slot_idx) {
    if (std::find(_ActiveRepairSlots.begin(), _ActiveRepairSlots.end(), slot_idx) ==
        _ActiveRepairSlots.end()) {
        _ActiveRepairSlots.push_back(slot_idx);
    }
}

void RsCodec::UntrackActiveSlot(uint32_t slot_idx) {
    auto it = std::find(_ActiveRepairSlots.begin(), _ActiveRepairSlots.end(), slot_idx);
    if (it != _ActiveRepairSlots.end()) {
        *it = _ActiveRepairSlots.back();
        _ActiveRepairSlots.pop_back();
    }
}

void RsCodec::EncodePacket(Packet&& p, std::vector<Packet>& out) {
    const uint32_t T = RsSymbolSize(_Cfg);
    const size_t dlen = p.DataSize();
    if (dlen == 0) return;
    const auto now = std::chrono::steady_clock::now();
    const float fb_loss = _Shared ? _Shared->latest_loss_rate : 0.0f;
    const uint8_t fb = static_cast<uint8_t>(std::min(fb_loss * 250.0f, 250.0f));

    // Small packets (<256B payload) or oversized: direct send with paced redundancy
    // and 20-bit sequence + 4-bit copy_idx packed into the unused 24-bit dw seq field.
    if (dlen + 2 > T || dlen < 256) {
        if (_Stats) _Stats->EncSmall();
        MaybeUpdateOverheadCtrl(now);
        float adaptive_ratio = _Cfg.repeat_ratio;
        if (_OverheadCtrl) {
            float oh = std::clamp(_OverheadCtrl->GetOverhead(), _Cfg.overhead, _Cfg.max_overhead);
            const float p_eff = _OverheadCtrl->GetEffectiveLoss();
            if (p_eff > 0.001f) {
                const float peer_burst = _Shared ? _Shared->peer_burst_len : 1.0f;
                const uint32_t ref_m = AdaptiveOverhead::ComputeFiniteBlockRepairs(
                    10u, p_eff, peer_burst, _Cfg.overhead, _Cfg.max_overhead);
                oh = std::max(oh, static_cast<float>(ref_m) / 10.0f);
                oh = std::clamp(oh, _Cfg.overhead, _Cfg.max_overhead);
            }
            const float denom = std::max(_Cfg.max_overhead - _Cfg.safety_margin, 0.01f);
            float frac = std::clamp((oh - _Cfg.safety_margin) / denom, 0.0f, 1.0f);
            adaptive_ratio =
                _Cfg.repeat_ratio_min + (_Cfg.repeat_ratio_max - _Cfg.repeat_ratio_min) * frac;
        }
        uint32_t copies = std::min<uint32_t>(static_cast<uint32_t>(std::ceil(adaptive_ratio)) + 1u, 15u);
        const uint32_t sseq = (++_SmallSeq) & kSmallSeqMask;
        for (uint32_t i = 0; i < copies; i++) {
            Packet op; op._Length = 0;
            op.PushBack(p.Data());
            op.PushFrontLE(static_cast<uint16_t>(dlen));
            op.PushFrontLE(fb);
            const uint32_t small_hdr_seq = sseq | ((i & 0xFu) << 20);
            op.PushFrontLE(BuildDword(small_hdr_seq, kRsSmall));
            if (i == 0) {
                // Copy 0 goes out immediately (zero latency)
                out.push_back(std::move(op));
            } else {
                // Extra copies are paced apart so 2-3 packet bursts don't drop all copies together
                if (_PendingSmall.size() >= kMaxPendingSmall) {
                    _PendingSmall.pop_front();
                }
                _PendingSmall.push_back(QueuedPacket{std::move(op), now});
            }
        }
        return;
    }

    // RS source shard: full 24-bit modular sequence (starts at 1, wraps cleanly 0xFFFFFF -> 0)
    const uint32_t seq = (++_RsSeq) & kSeqMask;
    if (_Stats) _Stats->EncSrc();
    {
        Packet op; op._Length = 0;
        op.PushBack(p.Data());
        op.PushFrontLE(static_cast<uint16_t>(dlen));
        op.PushFrontLE(fb);
        op.PushFrontLE(BuildDword(seq, 0));
        const size_t pad = T + 5 - op.DataSize();
        if (pad > 0) {
            op._Data.resize(op._Offset + op._Length + pad);
            std::memset(op._Data.data() + op._Offset + op._Length, 0, pad);
            op._Length += pad;
        }
        out.push_back(std::move(op));
    }

    // Batch window bookkeeping
    if (!_RsHaveBatch) {
        _RsHaveBatch = true;
        _RsBatchStartSeq = seq;
        _RsBatchStartTime = now;
    }
    _RsBatch.push_back(std::move(p));
    const bool full = _RsBatch.size() >= _Cfg.max_batch;
    const bool timed_out = (now - _RsBatchStartTime) >= std::chrono::milliseconds(_Cfg.timeout_ms);
    if (full || timed_out) {
        if (_Stats) {
            if (full) _Stats->BatchFlushFull();
            else _Stats->BatchFlushTimeout();
            _Stats->AddBatchSize(_RsBatch.size());
        }
        SendRsRepair(_RsBatch, _RsBatchStartSeq);
        _RsBatch.clear();
        _RsHaveBatch = false;
    }
}

void RsCodec::SendRsRepair(const std::vector<Packet>& batch, uint32_t batch_start_seq) {
    const uint32_t k = static_cast<uint32_t>(batch.size());
    if (k == 0) return;
    const auto now = std::chrono::steady_clock::now();
    const uint32_t T = RsSymbolSize(_Cfg);

    // Update adaptive controller FIRST (rate-limited to new feedback / >=200ms)
    MaybeUpdateOverheadCtrl(now);

    if (_Cfg.loss_deadband >= 0.0f && _Shared &&
        _Shared->peer_loss_rate <= _Cfg.loss_deadband) {
        if (_Stats) _Stats->DeadbandSuppressed();
        return;
    }

    const float ctrl_oh = _OverheadCtrl ? _OverheadCtrl->GetOverhead() : _Cfg.overhead;
    const float clamped_oh = std::clamp(ctrl_oh, _Cfg.overhead, _Cfg.max_overhead);
    uint32_t m = static_cast<uint32_t>(std::ceil(static_cast<double>(k) * clamped_oh - 1e-5));
    bool hit_max = false;

    if (_OverheadCtrl) {
        const float p_eff = _OverheadCtrl->GetEffectiveLoss();
        if (p_eff > 0.001f) {
            const float peer_burst = _Shared ? _Shared->peer_burst_len : 1.0f;
            const uint32_t m_fb = AdaptiveOverhead::ComputeFiniteBlockRepairs(
                k, p_eff, peer_burst, _Cfg.overhead, _Cfg.max_overhead, 0.01f, &hit_max);
            if (m_fb > m) m = m_fb;
        }
    }

    const uint32_t m_max_cfg =
        static_cast<uint32_t>(std::ceil(static_cast<double>(k) * _Cfg.max_overhead - 1e-5));
    const uint32_t m_cap = std::min<uint32_t>(m_max_cfg, (k < 255u) ? (255u - k) : 0u);
    if (m > m_cap) {
        m = m_cap;
        hit_max = true;
    }
    if (m == 0) return;

    _LastAppliedOverhead = static_cast<float>(m) / static_cast<float>(k);
    if (_Stats) {
        _Stats->SetOverhead(_LastAppliedOverhead);
        _Stats->EncRepair(m);
        if (hit_max) _Stats->OverheadMaxHit();
    }

    // Reuse scratch buffers across batches (zero steady-state heap allocation)
    _EncSrcBuf.resize(k);
    for (uint32_t i = 0; i < k; i++) {
        auto& dst = _EncSrcBuf[i];
        dst.resize(T);
        auto d = batch[i].Data();
        dst[0] = static_cast<uint8_t>(d.size() & 0xFF);
        dst[1] = static_cast<uint8_t>((d.size() >> 8) & 0xFF);
        std::memcpy(dst.data() + 2, d.data(), d.size());
        if (2 + d.size() < T) {
            std::memset(dst.data() + 2 + d.size(), 0, T - 2 - d.size());
        }
    }
    RS256::EncodeRepair(_EncSrcBuf, T, RS256::BuildCoeffs(k, m), _EncRepBuf);

    const uint32_t bid = batch_start_seq & kSeqMask;
    const float fb_loss = _Shared ? _Shared->latest_loss_rate : 0.0f;
    const uint8_t fb = static_cast<uint8_t>(std::min(fb_loss * 250.0f, 250.0f));
    for (uint32_t j = 0; j < m; j++) {
        Packet op; op._Length = 0;
        op.PushBack(std::span<const uint8_t>(_EncRepBuf[j].data(), T));
        op.PushFrontLE(static_cast<uint8_t>(j));
        op.PushFrontLE(static_cast<uint8_t>(k));
        op.PushFrontLE(static_cast<uint8_t>((bid >> 16) & 0xFF));
        op.PushFrontLE(static_cast<uint16_t>(bid & 0xFFFF));
        op.PushFrontLE(fb);
        op.PushFrontLE(BuildDword(bid, kRsRepair));
        if (_RsPendingRepairs.size() >= kMaxPendingRepairs) {
            _RsPendingRepairs.pop_front();
        }
        _RsPendingRepairs.push_back(QueuedPacket{std::move(op), now});
    }
}

void RsCodec::DecodePacket(Packet&& p, std::vector<Packet>& out) {
    const uint32_t T = RsSymbolSize(_Cfg);
    if (p.DataSize() < 5) return;
    const auto now = std::chrono::steady_clock::now();
    const uint32_t dw = p.PopFrontLE<uint32_t>();
    const uint32_t seq = dw & kSeqMask;
    const uint8_t f = (dw >> 24) & 0xFF;

    const bool is_control = (f & kPing) || (f & kFeedback);
    if (_Stats && is_control) _Stats->DecCtrl();
    if (!is_control && _LossPattern) {
        auto elapsed = std::chrono::duration<double>(now - _StartTime).count();
        if (_LossPattern->ShouldDrop(_TotalPackets, elapsed)) { _TotalPackets++; return; }
    }
    _TotalPackets++;
    const uint8_t fb = p.PopFrontLE<uint8_t>();
    if (_Shared && fb <= 250) {
        _Shared->peer_loss_rate = static_cast<float>(fb) / 250.0f;
        _Shared->last_peer_fb_time = now;
    }
    const bool has_echo = (f & kEcho) != 0;
    if (has_echo) {
        if (p.DataSize() < 8) return;
        const uint64_t echo = p.PopFrontLE<uint64_t>();
        if ((f & kFeedback) && _Shared) {
            auto now_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count());
            uint64_t rtt_us = (now_us > echo) ? (now_us - echo) : 0;
            if (rtt_us > 0) {
                _Shared->rtt_ewma_us =
                    (_Shared->rtt_ewma_us == 0) ? rtt_us : (_Shared->rtt_ewma_us * 7 + rtt_us) / 8;
            }
            _Shared->awaiting_ping_reply = false;
            _Shared->consecutive_ping_lost = 0;
        }
    }
    if (f & kPing) {
        if (p.DataSize() >= 8 && _Shared) {
            _Shared->pending_feedback_echo = p.PopFrontLE<uint64_t>();
        }
        return;
    }
    if (f & kFeedback) {
        // Optional extended tail: [burst_x10:1][loss_gen:1]
        if (p.DataSize() >= 2 && _Shared) {
            const uint8_t burst_x10 = p.PopFrontLE<uint8_t>();
            const uint8_t loss_gen = p.PopFrontLE<uint8_t>();
            _Shared->peer_burst_len = std::max(1.0f, static_cast<float>(burst_x10) / 10.0f);
            _Shared->peer_loss_gen = loss_gen;
        }
        return;
    }

    if (f & kRsRepair) {
        if (p.DataSize() < 5) return;
        // Sequence two PopFrontLE calls in separate statements (avoids C++ unspecified `|` order)
        const uint16_t bid_lo = p.PopFrontLE<uint16_t>();
        const uint8_t bid_hi = p.PopFrontLE<uint8_t>();
        const uint32_t bid =
            (static_cast<uint32_t>(bid_lo) | (static_cast<uint32_t>(bid_hi) << 16)) & kSeqMask;
        const uint8_t k = p.PopFrontLE<uint8_t>();
        const uint8_t idx = p.PopFrontLE<uint8_t>();
        if (k == 0 || static_cast<uint32_t>(k) + idx >= 256u) return;
        if (p.DataSize() < T) return;

        const uint32_t slot_idx = bid & (kRsRepairSlots - 1);
        auto& rep = _RsRepairs[slot_idx];
        if (rep.valid && rep.bid == bid && rep.completed) {
            // Extra repair arriving after batch already completed: ignore cleanly
            return;
        }
        if (!rep.valid || rep.bid != bid) {
            if (rep.valid && !rep.completed && _Stats) {
                _Stats->RecoverAbandoned();
            }
            if (rep.data.capacity() == 0 && !_RepairBufPool.empty()) {
                rep.data = std::move(_RepairBufPool.back());
                _RepairBufPool.pop_back();
            }
            rep.bid = bid;
            rep.k = k;
            rep.valid = true;
            rep.completed = false;
            rep.data.clear();
            rep.mask.fill(0);
            rep.last_fail_mask.fill(0);
            rep.last_fail_missing = 0;
            rep.time = now;
            TrackActiveSlot(slot_idx);
        }
        const size_t off = static_cast<size_t>(idx) * T;
        if (rep.data.size() < off + T) rep.data.resize(off + T);
        std::memcpy(rep.data.data() + off, p.Data().data(), T);
        rep.mask[idx >> 3] |= static_cast<uint8_t>(1u << (idx & 7));
        rep.k = k;
        rep.time = now;
        RsTryRecover(bid, k, out);
        return;
    }

    // Source shard (RS protected or small direct)
    if (p.DataSize() < 2) return;
    const uint16_t len = p.PopFrontLE<uint16_t>();
    if (len > p.DataSize()) return;
    if (!(f & kRsSmall) && static_cast<uint32_t>(len) + 2 > T) return;

    if (f & kRsSmall) {
        const auto* d = p.Data().data();
        if (_Stats) _Stats->DecSmall();
        const uint32_t sseq = seq & kSmallSeqMask;
        const uint32_t copy_idx = (seq >> 20) & 0xFu;

        // 64-packet modular bitmap dedup on 20-bit sseq:
        // handles reordered copies cleanly and never drops identical consecutive payloads.
        bool is_dup = false;
        if (!_SmallInit) {
            _SmallInit = true;
            _SmallMaxSeq = sseq;
            _SmallSeenMask = 1ULL;
            _SmallCopy0Mask = (copy_idx == 0) ? 1ULL : 0ULL;
        } else {
            const int32_t diff = SeqDiff20(sseq, _SmallMaxSeq);
            if (diff > 0) {
                if (diff >= 64) {
                    // Flush fallback small-packet copy-0 accounting on jump
                    if (diff < 2048) {
                        for (int b = 0; b < 64; b++) {
                            if ((_SmallSeenMask & (1ULL << b)) != 0) {
                                _SmallWinTotal++;
                                if ((_SmallCopy0Mask & (1ULL << b)) == 0) _SmallWinLost++;
                            }
                        }
                    }
                    _SmallMaxSeq = sseq;
                    _SmallSeenMask = 1ULL;
                    _SmallCopy0Mask = (copy_idx == 0) ? 1ULL : 0ULL;
                } else {
                    // Account for bits shifting out of the 64-entry window
                    for (int shift = 64 - diff; shift < 64; shift++) {
                        if ((_SmallSeenMask & (1ULL << shift)) != 0) {
                            _SmallWinTotal++;
                            if ((_SmallCopy0Mask & (1ULL << shift)) == 0) _SmallWinLost++;
                        }
                    }
                    _SmallSeenMask <<= diff;
                    _SmallCopy0Mask <<= diff;
                    _SmallMaxSeq = sseq;
                    _SmallSeenMask |= 1ULL;
                    if (copy_idx == 0) _SmallCopy0Mask |= 1ULL;
                }
            } else {
                const uint32_t age = static_cast<uint32_t>(-diff);
                if (age < 64) {
                    const uint64_t bit = uint64_t{1} << age;
                    if (copy_idx == 0) _SmallCopy0Mask |= bit;
                    if ((_SmallSeenMask & bit) != 0) {
                        is_dup = true;
                    } else {
                        _SmallSeenMask |= bit;
                    }
                } else {
                    // Too old (>64 small packets behind): drop as stale duplicate
                    is_dup = true;
                }
            }
        }
        if (is_dup) {
            if (_Stats) _Stats->DecDup();
            return;
        }
        Packet op; op._Length = 0;
        op.PushBack(std::span<const uint8_t>(d, len));
        out.push_back(std::move(op));
        return;
    }

    // RS source shard: record RAW wire arrival BEFORE any recovery/dedup logic
    RecordWireSource(seq, now);
    if (_Stats) _Stats->DecSrc();

    auto& slot = _RsSrcs[seq & (kRsSrcSlots - 1)];
    if (slot.valid && slot.seq == seq) {
        // Already delivered either directly (network duplicate) or via FEC recovery (late reorder).
        if (_Stats) {
            if (slot.recovered) _Stats->ReorderEarly();
            else _Stats->DecDup();
        }
        return;
    }

    slot.seq = seq;
    slot.valid = true;
    slot.recovered = false;
    slot.payload.assign(T, 0);
    slot.payload[0] = static_cast<uint8_t>(len & 0xFF);
    slot.payload[1] = static_cast<uint8_t>((len >> 8) & 0xFF);
    std::memcpy(slot.payload.data() + 2, p.Data().data(), std::min<size_t>(len, p.DataSize()));

    // Deliver source shard immediately (zero batch delay)
    Packet op; op._Length = 0;
    op.PushBack(std::span<const uint8_t>(slot.payload.data() + 2, len));
    out.push_back(std::move(op));

    // Immediately re-check any active incomplete repair batch covering `seq`
    // (works for ALL seq in [bid, bid+k), not just seq == bid!)
    for (size_t i = 0; i < _ActiveRepairSlots.size();) {
        const uint32_t ridx = _ActiveRepairSlots[i];
        const auto& r = _RsRepairs[ridx];
        if (!r.valid || r.completed) {
            UntrackActiveSlot(ridx);
            continue;
        }
        const int32_t off = SeqDiff24(seq, r.bid);
        if (off >= 0 && off < static_cast<int32_t>(r.k)) {
            const uint32_t bid = r.bid;
            const uint8_t k = r.k;
            RsTryRecover(bid, k, out);
            // If completed, UntrackActiveSlot swapped back element into index i
            if (i < _ActiveRepairSlots.size() && _ActiveRepairSlots[i] == ridx) {
                ++i;
            }
        } else {
            ++i;
        }
    }

    // Periodically flush loss window when enough packets have finalized
    UpdateLossRate(now);
}

void RsCodec::CleanupStaleBatches(const std::chrono::steady_clock::time_point& now,
                                  std::vector<Packet>& out) {
    const auto timeout = std::chrono::milliseconds(_Cfg.decode_timeout_ms);
    for (size_t i = 0; i < _ActiveRepairSlots.size();) {
        const uint32_t idx = _ActiveRepairSlots[i];
        auto& r = _RsRepairs[idx];
        if (!r.valid || r.completed) {
            ReleaseRepairSlot(idx);
            continue;
        }
        if (now - r.time <= timeout) {
            const uint32_t bid = r.bid;
            const uint8_t k = r.k;
            RsTryRecover(bid, k, out);
            if (i < _ActiveRepairSlots.size() && _ActiveRepairSlots[i] == idx) {
                ++i;
            }
            continue;
        }
        // Genuine incomplete timeout: count cleanup + abandonment and recycle buffer
        if (_Stats) {
            _Stats->DecodeTimeoutCleanup();
            _Stats->RecoverAbandoned();
        }
        ReleaseRepairSlot(idx);
    }
}

void RsCodec::RsTryRecover(uint32_t bid, uint32_t k, std::vector<Packet>& out) {
    const uint32_t T = RsSymbolSize(_Cfg);
    const uint32_t slot_idx = bid & (kRsRepairSlots - 1);
    auto& rep = _RsRepairs[slot_idx];
    if (!rep.valid || rep.bid != bid || rep.completed) return;
    if (k == 0 || k > 255) return;

    // Collect missing source shards in modular 24-bit range [bid, bid + k)
    std::vector<uint32_t> missing_offsets;
    missing_offsets.reserve(k);
    for (uint32_t i = 0; i < k; i++) {
        const uint32_t s = (bid + i) & kSeqMask;
        const auto& slot = _RsSrcs[s & (kRsSrcSlots - 1)];
        if (!(slot.valid && slot.seq == s)) {
            missing_offsets.push_back(i);
        }
    }
    if (missing_offsets.empty()) {
        // All source shards present: release repair buffer immediately (keep completed marker)
        rep.completed = true;
        if (!rep.data.empty()) {
            if (_RepairBufPool.size() < kMaxRepairPool) {
                rep.data.clear();
                _RepairBufPool.push_back(std::move(rep.data));
            } else {
                std::vector<uint8_t>().swap(rep.data);
            }
        }
        UntrackActiveSlot(slot_idx);
        return;
    }

    size_t repairs_available = 0;
    for (const uint8_t m : rep.mask) repairs_available += static_cast<size_t>(std::popcount(m));
    if (missing_offsets.size() > repairs_available) return;

    // Prevent retry storms: if decode already failed with this exact (missing_count, mask), wait for new shard
    if (rep.last_fail_missing == missing_offsets.size() && rep.last_fail_mask == rep.mask) {
        return;
    }

    if (_Stats) _Stats->RecoverAttempt();

    std::vector<std::vector<uint8_t>> known, rows;
    known.reserve(k);
    rows.reserve(k);
    for (uint32_t i = 0; i < k; i++) {
        const uint32_t s = (bid + i) & kSeqMask;
        const auto& slot = _RsSrcs[s & (kRsSrcSlots - 1)];
        if (!(slot.valid && slot.seq == s)) continue;
        std::vector<uint8_t> row(k, 0);
        row[i] = 1;
        known.push_back(slot.payload);
        rows.push_back(std::move(row));
    }
    const uint8_t* rep_data = rep.data.data();
    for (uint32_t j = 0; j < rep.mask.size() * 8 && known.size() < k; j++) {
        if (!(rep.mask[j >> 3] & (1u << (j & 7)))) continue;
        const size_t off = static_cast<size_t>(j) * T;
        if (off + T > rep.data.size()) continue;
        known.emplace_back(rep_data + off, rep_data + off + T);
        rows.push_back(RS256::RepairRow(k, j));
    }
    if (known.size() < k) return;

    std::vector<std::vector<uint8_t>> out_src;
    if (!RS256::Decode(known, T, rows, out_src)) {
        rep.last_fail_missing = static_cast<uint32_t>(missing_offsets.size());
        rep.last_fail_mask = rep.mask;
        BOOST_LOG_TRIVIAL(warning) << "RsCodec recover failed for batch " << bid;
        if (_Stats) _Stats->RecoverFailed();
        return;
    }

    if (_Stats) _Stats->RecoverSuccess(static_cast<uint32_t>(missing_offsets.size()));
    for (uint32_t i : missing_offsets) {
        const uint32_t s = (bid + i) & kSeqMask;
        auto& slot = _RsSrcs[s & (kRsSrcSlots - 1)];
        slot.seq = s;
        slot.valid = true;
        slot.recovered = true;
        slot.payload = std::move(out_src[i]);
        const uint16_t rlen = static_cast<uint16_t>(slot.payload[0]) |
                              (static_cast<uint16_t>(slot.payload[1]) << 8);
        if (slot.payload.size() >= 2 + rlen) {
            Packet op; op._Length = 0;
            op.PushBack(std::span<const uint8_t>(slot.payload.data() + 2, rlen));
            out.push_back(std::move(op));
        }
    }
    rep.completed = true;
    if (!rep.data.empty()) {
        if (_RepairBufPool.size() < kMaxRepairPool) {
            rep.data.clear();
            _RepairBufPool.push_back(std::move(rep.data));
        } else {
            std::vector<uint8_t>().swap(rep.data);
        }
    }
    UntrackActiveSlot(slot_idx);
}

} // namespace gh
