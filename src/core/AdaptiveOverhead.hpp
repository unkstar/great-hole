#pragma once

#include <cmath>
#include <cstdint>
#include <deque>
#include <memory>
#include <queue>
#include <random>
#include <stdexcept>
#include <string>

namespace gh {

// ==================== Adaptive Overhead Algorithms ====================
//
// All algorithms receive raw wire loss sample [0..1] via Update() and return
// recommended overhead [0..max_overhead] via GetOverhead(), plus an effective
// loss estimate via GetEffectiveLoss() for finite-block-length RS sizing.
//
// Base class: algorithm 0 (Static) — always returns fixed config value.

class AdaptiveOverhead {
public:
    virtual ~AdaptiveOverhead() = default;

    // Feed a new loss rate sample [0..1]
    virtual void Update(float loss_sample) = 0;

    // Get current recommended overhead
    virtual float GetOverhead() const = 0;

    // Effective loss rate estimate [0..1] for finite-block binomial/burst sizing.
    // Returns 0 for Static (algo 0) so static mode obeys exact configured overhead.
    virtual float GetEffectiveLoss() const { return 0.0f; }

    // Reset state
    virtual void Reset() = 0;

    // Human-readable name
    virtual std::string Name() const = 0;

    // Factory: create by algo index
    static std::unique_ptr<AdaptiveOverhead> Create(uint8_t algo, float initial_overhead,
                                                     float max_overhead,
                                                     float safety = 0.01f,
                                                     float alpha = 0.1f);

    // Exact finite-block-length Binomial tail + Gilbert burst-variance RS repair count.
    // Solves smallest m in [ceil(k*min_oh), min(255-k, ceil(k*max_oh))] such that:
    //   1) P(Bin(k + m, p_eff) > m) <= target_batch_fail, AND
    //   2) When burst_len > 1.05, m also covers Markov burst variance inflation (2*B - 1).
    static uint32_t ComputeFiniteBlockRepairs(uint32_t k, float p_eff, float burst_len,
                                              float min_oh, float max_oh,
                                              float target_batch_fail = 0.005f,
                                              bool* hit_max = nullptr);
};

// ==================== Algorithm 0: Static ====================

class AlgoStatic : public AdaptiveOverhead {
public:
    explicit AlgoStatic(float overhead) : _Overhead(overhead) {}
    void Update(float) override {}
    float GetOverhead() const override { return _Overhead; }
    float GetEffectiveLoss() const override { return 0.0f; }
    void Reset() override {}
    std::string Name() const override { return "Static"; }

private:
    float _Overhead;
};

// ==================== Algorithm 1: EWMA + Static Safety ====================

class AlgoEwmaStatic : public AdaptiveOverhead {
public:
    AlgoEwmaStatic(float initial_overhead, float max_overhead, float alpha, float safety);
    void Update(float loss_sample) override;
    float GetOverhead() const override;
    float GetEffectiveLoss() const override { return _EwmaLoss; }
    void Reset() override;
    std::string Name() const override { return "EWMA+StaticSafety"; }

private:
    float _MaxOverhead;
    float _Alpha;
    float _Safety;
    float _EwmaLoss;
    bool _Initialized;
    uint32_t _SampleCount;
};

// ==================== Algorithm 2: EWMA + Dynamic Safety ====================

class AlgoEwmaDynamic : public AdaptiveOverhead {
public:
    AlgoEwmaDynamic(float initial_overhead, float max_overhead, float alpha, float beta,
                    float safety_base, float gamma);
    void Update(float loss_sample) override;
    float GetOverhead() const override;
    float GetEffectiveLoss() const override;
    void Reset() override;
    std::string Name() const override { return "EWMA+DynamicSafety"; }

private:
    float _MaxOverhead;
    float _Alpha;
    float _Beta;
    float _SafetyBase;
    float _Gamma;
    float _EwmaLoss;
    float _Variance;
    bool _Initialized;
};

// ==================== Algorithm 3: PI Controller ====================

class AlgoPI : public AdaptiveOverhead {
public:
    AlgoPI(float initial_overhead, float max_overhead, float Kp, float Ki, float target_loss,
           float i_max);
    void Update(float loss_sample) override;
    float GetOverhead() const override;
    float GetEffectiveLoss() const override { return _LastLoss; }
    void Reset() override;
    std::string Name() const override { return "PI"; }

private:
    float _MaxOverhead;
    float _InitialOverhead;
    float _Kp;
    float _Ki;
    float _TargetLoss;
    float _IMax;
    float _Integral;
    float _Overhead;
    float _LastLoss;
};

// ==================== Algorithm 4: MIMD ====================

class AlgoMIMD : public AdaptiveOverhead {
public:
    AlgoMIMD(float initial_overhead, float max_overhead, float min_overhead, float lambda_up,
             float lambda_down, uint32_t n_stable);
    void Update(float loss_sample) override;
    float GetOverhead() const override;
    float GetEffectiveLoss() const override { return _LastLoss; }
    void Reset() override;
    std::string Name() const override { return "MIMD"; }

private:
    float _MaxOverhead;
    float _InitialOverhead;
    float _MinOverhead;
    float _LambdaUp;
    float _LambdaDown;
    uint32_t _NStable;
    float _Overhead;
    uint32_t _SuccessStreak;
    float _LastLoss;
};

// ==================== Algorithm 5: Quantile Target ====================

class AlgoQuantile : public AdaptiveOverhead {
public:
    AlgoQuantile(float initial_overhead, float max_overhead, size_t window_size, int percentile,
                 float safety);
    void Update(float loss_sample) override;
    float GetOverhead() const override;
    float GetEffectiveLoss() const override { return computePercentile(); }
    void Reset() override;
    std::string Name() const override { return "Quantile"; }

private:
    float computePercentile() const;

    float _MaxOverhead;
    size_t _WindowSize;
    int _Percentile;
    float _Safety;
    std::deque<float> _Window;
};

// ==================== Algorithm 6: Burst-Aware EWMA ====================
//
// Two asymmetric EWMA tracks: background (fast attack / slow decay) and burst.
// When sample > bg + threshold -> burst detected, fast track latches peak loss
// and decays slowly by (1 - alpha_slow) per update interval instead of dropping
// immediately.

class AlgoBurstAware : public AdaptiveOverhead {
public:
    AlgoBurstAware(float initial_overhead, float max_overhead, float alpha_slow,
                   float alpha_fast, float burst_threshold, float safety);
    void Update(float loss_sample) override;
    float GetOverhead() const override;
    float GetEffectiveLoss() const override { return std::max(_BgEwma, _BurstEwma); }
    void Reset() override;
    std::string Name() const override { return "BurstAware"; }

private:
    float _MaxOverhead;
    float _InitialOverhead;
    float _AlphaSlow;
    float _AlphaFast;
    float _BurstThreshold;
    float _Safety;
    float _BgEwma;
    float _BurstEwma;
    bool _InBurst;
    bool _Initialized;
};

// ==================== Algorithm 7: Gradient Throughput Opt ====================

class AlgoGradient : public AdaptiveOverhead {
public:
    AlgoGradient(float initial_overhead, float max_overhead, float delta, uint32_t eval_interval);
    void Update(float loss_sample) override;
    float GetOverhead() const override;
    float GetEffectiveLoss() const override { return _LastLoss; }
    void Reset() override;
    std::string Name() const override { return "Gradient"; }

private:
    float _MaxOverhead;
    float _InitialOverhead;
    float _Delta;
    uint32_t _EvalInterval;
    float _Overhead;
    float _BestOverhead;
    float _BestThroughput;
    float _LastLoss;
    uint32_t _Tick;
    int _Direction; // +1 exploring up, -1 exploring down, 0 committed
};

} // namespace gh
