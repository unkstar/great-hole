#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <vector>

#include "FecCodec.hpp"
#include "FecConfig.hpp"

namespace gh {

class FecStats;

// RS (Cauchy GF256, strictly MDS) codec strategy.
//
// Source shards are sent immediately (zero batch latency); repairs are
// generated per batch window and paced adaptively via Tick(). Decode delivers
// immediately on arrival (out-of-order friendly) and recovers missing shards
// from Cauchy RS repairs. Raw wire loss and burst length are tracked from
// direct wire arrivals BEFORE FEC recovery so adaptive overhead never suffers
// self-defeating feedback masking.
class RsCodec final : public FecCodec {
public:
    RsCodec(const FecConfig& cfg, bool is_encoder, std::shared_ptr<FecSharedState> shared,
            AdaptiveOverhead* overhead_ctrl, LossPattern* loss_pattern);
    ~RsCodec() override = default;

    const char* Name() const override { return "rs"; }
    void OnPacket(Packet&& p, std::vector<Packet>& out) override;
    void Tick(std::vector<Packet>& out) override;
    size_t MaxBatch() const override { return _Cfg.max_batch; }

private:
    static constexpr uint32_t kSeqMask = 0xFFFFFF;
    static constexpr uint32_t kSmallSeqMask = 0xFFFFF;   // 20-bit small-packet seq in dw[0..19]
    static constexpr uint32_t kRsSrcSlots = 4096;        // power of 2
    static constexpr uint32_t kRsRepairSlots = 4096;     // matches kRsSrcSlots: zero in-window collisions
    static constexpr uint8_t kMaxInterleave = 8;         // max interleaved RS lanes (encoded in flags[0..2])
    static constexpr uint32_t kMaxHoldSpan = 1024;       // max reorder hold span (< kRsSrcSlots / 2)
    static constexpr size_t kMaxRepairPool = 256;
    static constexpr size_t kMaxPendingRepairs = 512;
    static constexpr size_t kMaxPendingSmall = 256;

    // Raw wire loss sliding bitmap (256-shard ring with 32-shard reorder grace)
    static constexpr uint32_t kWireWin = 256;
    static constexpr uint32_t kWireGrace = 32;
    static constexpr uint32_t kSmallWin = 512;           // power-of-2 small-packet dedup window

    struct InterleaveLane {
        std::vector<Packet> batch;
        uint32_t start_seq = 0;
        uint32_t target_batch = 0;      // supports initial stagger across lanes
        std::chrono::steady_clock::time_point start_time{};
        bool active = false;
    };

    struct RsSrcSlot {
        uint32_t seq = 0;
        bool valid = false;
        bool recovered = false;         // true if filled by FEC recovery (not direct wire arrival)
        bool delivered = false;         // true once emitted to upper layer (guards reorder buffer)
        std::chrono::steady_clock::time_point arrived_at{};
        std::vector<uint8_t> payload;   // T-byte [len|data|pad], capacity reused
    };
    struct RsRepairSlot {
        uint32_t bid = 0;               // full 24-bit batch start seq
        uint8_t k = 0;
        uint8_t stride = 1;             // interleave stride 1..8 (batch seqs = bid + i * stride)
        bool valid = false;
        bool completed = false;
        std::chrono::steady_clock::time_point time;
        std::vector<uint8_t> data;      // idx*T slots, returned to _RepairBufPool on release
        std::array<uint8_t, 32> mask{}; // received repair idx bits (m <= 254)
        // Guard against retry storm if RS256::Decode ever fails on a corrupt batch
        std::array<uint8_t, 32> last_fail_mask{};
        uint32_t last_fail_missing = 0;
    };
    struct QueuedPacket {
        Packet pkt;
        std::chrono::steady_clock::time_point enqueued;
    };

    const FecConfig& _Cfg;
    bool _IsEncoder;
    std::shared_ptr<FecSharedState> _Shared;
    AdaptiveOverhead* _OverheadCtrl;
    LossPattern* _LossPattern;
    FecStats* _Stats = nullptr;
    uint64_t _TotalPackets = 0;
    std::chrono::steady_clock::time_point _StartTime = std::chrono::steady_clock::now();

    // ---- encode state ----
    uint32_t _RsSeq = 0;            // source shard sequence (full 24-bit modular ring)
    uint32_t _SmallSeq = 0;         // small-packet sequence (20-bit modular ring)
    std::array<InterleaveLane, kMaxInterleave> _Lanes;
    uint8_t _InterleaveStride = 1;
    uint8_t _InterleaveCursor = 0;

    // Rate-limited overhead controller update state (fast rise, slow 1Hz decay)
    std::chrono::steady_clock::time_point _LastOverheadUpdate{};
    uint8_t _LastPeerLossGen = 0;
    float _LastFedPeerLoss = -1.0f;
    float _LastAppliedOverhead = 0.0f;

    // Adaptive-paced, bounded queues for repair shards and redundant small-packet copies
    std::deque<QueuedPacket> _RsPendingRepairs;
    std::chrono::steady_clock::time_point _RsLastRepairSend{};
    std::deque<QueuedPacket> _PendingSmall;
    std::chrono::steady_clock::time_point _LastSmallSend{};

    // Reusable encode scratch buffers (eliminates per-batch heap allocations)
    std::vector<std::vector<uint8_t>> _EncSrcBuf;
    std::vector<std::vector<uint8_t>> _EncRepBuf;

    // ---- decode state ----
    std::array<RsSrcSlot, kRsSrcSlots> _RsSrcs;
    std::array<RsRepairSlot, kRsRepairSlots> _RsRepairs;
    std::vector<uint32_t> _ActiveRepairSlots;          // indices of currently incomplete slots
    std::vector<std::vector<uint8_t>> _RepairBufPool;  // reusable repair payload buffers
    std::chrono::steady_clock::time_point _LastCleanupTick{};

    // Bounded in-order reorder holdback state (active only when cfg.reorder_hold_ms > 0)
    bool _DeliverInit = false;
    uint32_t _NextDeliverSeq = 0;
    uint32_t _HoldMaxSeq = 0;
    bool _GapActive = false;
    std::chrono::steady_clock::time_point _GapStartTime{};

    // Raw wire source-shard loss & burst tracker (NEVER masked by FEC recovery)
    std::array<uint64_t, 4> _WireRxBits{};  // 256-bit sliding receive bitmap
    uint32_t _WireMaxSeq = 0;
    uint32_t _WireEvalSeq = 0;
    bool _WireInit = false;
    std::chrono::steady_clock::time_point _WireLastAdvance{};
    std::chrono::steady_clock::time_point _LastLossUpdate{};
    uint32_t _WinTotal = 0;
    uint32_t _WinLost = 0;
    uint32_t _CurBurst = 0;
    uint32_t _WinBurstSum = 0;
    uint32_t _WinBurstCount = 0;
    uint32_t _WinMaxBurst = 0;

    // Small-packet 512-entry modular ring bitmap dedup + fallback copy-0 loss tracking
    uint32_t _SmallMaxSeq = 0;
    std::array<uint64_t, kSmallWin / 64> _SmallSeenBits{};
    std::array<uint64_t, kSmallWin / 64> _SmallCopy0Bits{};
    bool _SmallInit = false;
    std::chrono::steady_clock::time_point _SmallLastTime{};
    uint32_t _SmallWinTotal = 0;
    uint32_t _SmallWinLost = 0;

    static inline int32_t SeqDiff24(uint32_t a, uint32_t b) {
        int32_t d = static_cast<int32_t>((a - b) & kSeqMask);
        if (d >= 0x800000) d -= 0x1000000;
        return d;
    }
    static inline int32_t SeqDiff20(uint32_t a, uint32_t b) {
        int32_t d = static_cast<int32_t>((a - b) & kSmallSeqMask);
        if (d >= 0x80000) d -= 0x100000;
        return d;
    }

    inline bool GetWireBit(uint32_t seq) const {
        const uint32_t idx = seq & (kWireWin - 1);
        return (_WireRxBits[idx >> 6] & (uint64_t{1} << (idx & 63))) != 0;
    }
    inline void SetWireBit(uint32_t seq) {
        const uint32_t idx = seq & (kWireWin - 1);
        _WireRxBits[idx >> 6] |= (uint64_t{1} << (idx & 63));
    }
    inline void ClearWireBit(uint32_t seq) {
        const uint32_t idx = seq & (kWireWin - 1);
        _WireRxBits[idx >> 6] &= ~(uint64_t{1} << (idx & 63));
    }

    inline bool GetSmallSeen(uint32_t sseq) const {
        const uint32_t idx = sseq & (kSmallWin - 1);
        return (_SmallSeenBits[idx >> 6] & (uint64_t{1} << (idx & 63))) != 0;
    }
    inline void SetSmallSeen(uint32_t sseq) {
        const uint32_t idx = sseq & (kSmallWin - 1);
        _SmallSeenBits[idx >> 6] |= (uint64_t{1} << (idx & 63));
    }
    inline bool GetSmallCopy0(uint32_t sseq) const {
        const uint32_t idx = sseq & (kSmallWin - 1);
        return (_SmallCopy0Bits[idx >> 6] & (uint64_t{1} << (idx & 63))) != 0;
    }
    inline void SetSmallCopy0(uint32_t sseq) {
        const uint32_t idx = sseq & (kSmallWin - 1);
        _SmallCopy0Bits[idx >> 6] |= (uint64_t{1} << (idx & 63));
    }
    inline void ClearSmallSlot(uint32_t sseq) {
        const uint32_t idx = sseq & (kSmallWin - 1);
        const uint64_t mask = ~(uint64_t{1} << (idx & 63));
        _SmallSeenBits[idx >> 6] &= mask;
        _SmallCopy0Bits[idx >> 6] &= mask;
    }

    uint8_t BuildFlags() const;
    uint32_t BuildDword(uint32_t seq, uint8_t flags) const;
    static uint32_t RsSymbolSize(const FecConfig& cfg);

    void MaybeUpdateOverheadCtrl(const std::chrono::steady_clock::time_point& now);
    void DrainPacedQueue(std::deque<QueuedPacket>& q,
                         std::chrono::steady_clock::time_point& last_send,
                         int64_t base_interval_us, uint32_t max_age_ms,
                         const std::chrono::steady_clock::time_point& now,
                         std::vector<Packet>& out);

    void RecordWireSource(uint32_t seq, const std::chrono::steady_clock::time_point& now);
    void FinalizeWireSeq(uint32_t seq);
    void FlushIdleWireTracker(const std::chrono::steady_clock::time_point& now);
    void UpdateLossRate(const std::chrono::steady_clock::time_point& now);

    void ReleaseRepairSlot(uint32_t slot_idx);
    void TrackActiveSlot(uint32_t slot_idx);
    void UntrackActiveSlot(uint32_t slot_idx);

    void ResetLaneStagger(uint8_t start_lane);
    void EmitSlotPayload(RsSrcSlot& slot, std::vector<Packet>& out);
    void FlushReorderBuffer(const std::chrono::steady_clock::time_point& now, std::vector<Packet>& out);

    void EncodePacket(Packet&& p, std::vector<Packet>& out);
    void SendRsRepair(const std::vector<Packet>& batch, uint32_t batch_start_seq, uint8_t stride);
    void DecodePacket(Packet&& p, std::vector<Packet>& out);
    void CleanupStaleBatches(const std::chrono::steady_clock::time_point& now, std::vector<Packet>& out);
    void RsTryRecover(uint32_t bid, uint32_t k, uint8_t stride,
                      const std::chrono::steady_clock::time_point& now, std::vector<Packet>& out);
};

} // namespace gh
