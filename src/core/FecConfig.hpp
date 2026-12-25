#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

namespace gh {

class FecStats;

struct FecConfig {
    std::string fec_codec = "lcrq";    // "lcrq" (RFC 6330 RaptorQ, default) | "rs" (Vandermonde GF256)
    uint32_t timeout_ms = 4;           // batch maximum wait time (min 1)
    float overhead = 0.15f;            // initial redundancy ratio
    float max_overhead = 0.50f;        // adaptive overhead upper limit
    float repeat_ratio = 4.0f;         // initial single-pkt REPEAT: copies=1+ceil(ratio)
    float repeat_ratio_min = 1.0f;     // min REPEAT ratio (lowest copies=2)
    float repeat_ratio_max = 5.0f;     // max REPEAT ratio (highest copies=6)
    uint32_t symbol_size = 0;          // RaptorQ symbol size, 0 = auto-calculate from MTU
    uint32_t mtu = 1500;               // used for symbol_size calculation
    uint32_t max_batch = 200;          // symbol_count upper limit
    uint8_t interleave_depth = 1;      // RS block interleaving lanes 1~8 (1=disabled)
    uint32_t reorder_hold_ms = 0;      // decoder bounded reorder holdback on gap in ms (0=immediate)
    bool obfuscate = true;             // enable IV XOR obfuscation
    uint8_t iv_len = 4;                // IV byte count 1~8
    uint32_t decode_window = 64;       // ring buffer capacity (max 256)
    uint32_t ping_interval_ms = 1000;  // PING send interval
    uint32_t feedback_timeout_ms = 2000; // max interval without data for feedback
    uint32_t feedback_stale_ms = 10000;   // no-feedback fallback overhead timeout
    uint32_t ping_loss_threshold = 5;     // consecutive PING loss threshold
    uint32_t decode_timeout_ms = 200;     // initial decode timeout (RTT-calibrated override)

    // Worker thread mode: 0 = auto (by hardware_concurrency), 1 = single, 2 = duplex, 3 = split-fec
    int threads = 0;

    // Adaptive overhead algorithm selection
    uint8_t algo = 1;                  // algorithm 0~7 (see fec-spec.md)
    uint32_t loss_window_groups = 50;  // groups per loss-rate update (~500ms-1s)
    float loss_alpha = 0.1f;           // IIR smoothing factor for loss rate
    float safety_margin = 0.01f;       // minimum overhead floor for adaptive algos
    float loss_deadband = -1.0f;       // -1=disabled; >=0: send no repair while measured loss <= value

    // Controllable packet loss for testing
    uint8_t test_drop_pattern = 0;     // loss model 0~6 (0=disabled)
    float test_drop_rate = 0.0f;       // primary loss rate parameter
    float test_drop_rate2 = 0.0f;      // secondary parameter (model-dependent)
    uint32_t test_drop_burst = 1;      // burst length / period (model-dependent)

    std::shared_ptr<FecStats> stats;
};

inline std::atomic<int>& DefaultThreadModeStorage() noexcept {
    static std::atomic<int> mode{0};
    return mode;
}

inline void SetDefaultThreadMode(int m) noexcept {
    DefaultThreadModeStorage().store(m, std::memory_order_relaxed);
}

inline int GetDefaultThreadMode() noexcept {
    return DefaultThreadModeStorage().load(std::memory_order_relaxed);
}

inline int ResolveThreadMode(int requested, bool is_fec) noexcept {
    int m = (requested > 0) ? requested : GetDefaultThreadMode();
    if (m <= 0) {
        const unsigned hc = std::thread::hardware_concurrency();
        if (hc <= 1) m = 1;
        else if (hc <= 3) m = 2;
        else m = 3;
    }
    if (m < 1) m = 1;
    const int cap = is_fec ? 3 : 2;
    if (m > cap) m = cap;
    return m;
}

} // namespace gh
