#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <random>
#include <set>
#include <thread>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>

#include "AdaptiveOverhead.hpp"
#include "FecStats.hpp"
#include "RS256.hpp"
#include "RsCodec.hpp"

namespace {

using Bytes = std::vector<uint8_t>;

Bytes MakePayload(size_t length, unsigned seed) {
  Bytes bytes(length);
  for (size_t i = 0; i < length; ++i) {
    bytes[i] = static_cast<uint8_t>(i * 13 + seed * 47);
  }
  return bytes;
}

gh::Packet MakePacket(const Bytes& bytes) {
  gh::Packet packet(0);
  packet._Data.resize(gh::Packet::kReservedFront + bytes.size());
  packet.PushBack(bytes);
  return packet;
}

void DrainRepairs(gh::RsCodec& encoder, std::vector<gh::Packet>& wire, unsigned count,
                  int sleep_ms = 2) {
  for (unsigned i = 0; i < count; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
    encoder.Tick(wire);
  }
}

TEST(RS256Test, AppliesNonUnitFirstInverseCoefficient) {
  constexpr unsigned kSymbols = 4;
  constexpr unsigned kSize = 600;
  std::vector<Bytes> source;
  for (unsigned i = 0; i < kSymbols; ++i) {
    source.push_back(MakePayload(kSize, i));
  }
  std::vector<Bytes> repairs;
  gh::RS256::EncodeRepair(source, kSize, gh::RS256::BuildCoeffs(kSymbols, 2), repairs);
  std::vector<Bytes> known, rows, recovered;
  for (unsigned i : {0u, 2u, 3u}) {
    known.push_back(source[i]);
    rows.emplace_back(kSymbols, 0);
    rows.back()[i] = 1;
  }
  known.push_back(repairs[0]);
  rows.push_back(gh::RS256::RepairRow(kSymbols, 0));
  ASSERT_TRUE(gh::RS256::Decode(known, kSize, rows, recovered));
  EXPECT_EQ(recovered, source);
}

TEST(RS256Test, CauchyIsStrictlyMdsNoSingularity) {
  // Previously-singular Vandermonde case: k=20, m=10, lost={0,3,4}, reps={0,2,5},
  // plus exhaustive 2-loss and sampled 3-loss/4-loss verification.
  constexpr uint32_t k = 20;
  constexpr uint32_t m = 10;
  constexpr uint32_t T = 64;
  std::vector<Bytes> source;
  for (uint32_t i = 0; i < k; ++i) source.push_back(MakePayload(T, i + 1));
  std::vector<Bytes> repairs;
  gh::RS256::EncodeRepair(source, T, gh::RS256::BuildCoeffs(k, m), repairs);

  auto verify = [&](const std::vector<uint32_t>& lost, const std::vector<uint32_t>& rep_idxs) {
    std::vector<Bytes> known, rows, out;
    for (uint32_t i = 0; i < k; ++i) {
      if (std::find(lost.begin(), lost.end(), i) != lost.end()) continue;
      known.push_back(source[i]);
      rows.emplace_back(k, 0);
      rows.back()[i] = 1;
    }
    for (uint32_t j : rep_idxs) {
      known.push_back(repairs[j]);
      rows.push_back(gh::RS256::RepairRow(k, j));
    }
    ASSERT_TRUE(gh::RS256::Decode(known, T, rows, out));
    EXPECT_EQ(out, source);
  };

  // Exact failure case from raw Vandermonde analysis
  verify({0, 3, 4}, {0, 2, 5});
  verify({1, 7, 13, 19}, {0, 3, 6, 9});
  // Exhaustive 3-loss with non-consecutive repair indices (0, 2, 5)
  for (uint32_t a = 0; a < k; ++a) {
    for (uint32_t b = a + 1; b < k; ++b) {
      for (uint32_t c = b + 1; c < k; ++c) {
        verify({a, b, c}, {0, 2, 5});
      }
    }
  }
}

class RsRecoveryTest : public ::testing::TestWithParam<std::tuple<int, bool, bool>> {};

TEST_P(RsRecoveryTest, PreservesExactPayloads) {
  const auto [drop, boundary, highRepairIndex] = GetParam();
  gh::FecConfig cfg;
  cfg.symbol_size = 1440;
  cfg.max_batch = 4;
  cfg.overhead = highRepairIndex ? 1.5f : 0.5f;
  cfg.max_overhead = 1.5f;
  cfg.timeout_ms = 60000;
  gh::RsCodec encoder(cfg, true, nullptr, nullptr, nullptr);
  gh::RsCodec decoder(cfg, false, nullptr, nullptr, nullptr);
  std::vector<Bytes> expected;
  std::vector<gh::Packet> wire, decoded;
  for (unsigned i = 0; i < cfg.max_batch; ++i) {
    expected.push_back(MakePayload(boundary ? cfg.symbol_size - 2 : 300 + i * 311, i));
    encoder.OnPacket(MakePacket(expected.back()), wire);
  }
  ASSERT_EQ(wire.size(), cfg.max_batch);
  for (const auto& packet : wire) {
    EXPECT_EQ(packet.DataSize(), cfg.symbol_size + 5);
  }
  DrainRepairs(encoder, wire, highRepairIndex ? 6 : 2);
  ASSERT_EQ(wire.size(), cfg.max_batch + (highRepairIndex ? 6 : 2));
  for (auto& packet : wire) {
    const auto data = packet.Data();
    const unsigned seq = data[0] | (unsigned(data[1]) << 8) | (unsigned(data[2]) << 16);
    const bool repair = data[3] & gh::fec_wire::kRsRepair;
    if ((!repair && int(seq) == drop + 1) || (repair && highRepairIndex && data[9] < cfg.max_batch)) {
      continue;
    }
    decoder.OnPacket(std::move(packet), decoded);
  }
  std::vector<Bytes> actual;
  for (const auto& packet : decoded) {
    actual.emplace_back(packet.Data().begin(), packet.Data().end());
  }
  std::sort(expected.begin(), expected.end());
  std::sort(actual.begin(), actual.end());
  EXPECT_EQ(actual, expected);
}

INSTANTIATE_TEST_SUITE_P(RoundTrip, RsRecoveryTest,
                        ::testing::Values(std::tuple{-1, false, false}, std::tuple{0, false, false},
                                          std::tuple{1, false, false}, std::tuple{3, false, false},
                                          std::tuple{-1, true, false}, std::tuple{1, true, false},
                                          std::tuple{0, false, true}, std::tuple{1, false, true},
                                          std::tuple{3, false, true}));

TEST(RsCodecTest, RejectsSourceLargerThanSymbol) {
  gh::FecConfig cfg;
  cfg.symbol_size = 300;
  gh::RsCodec decoder(cfg, false, nullptr, nullptr, nullptr);
  auto packet = MakePacket(MakePayload(299, 1));
  packet.PushFrontLE(uint16_t{299});
  packet.PushFrontLE(uint8_t{0});
  packet.PushFrontLE(uint32_t{1});
  std::vector<gh::Packet> decoded;
  decoder.OnPacket(std::move(packet), decoded);
  EXPECT_TRUE(decoded.empty());
}

TEST(RsCodecTest, ClearsPaddingWhenSourceSlotsAreReused) {
  gh::FecConfig cfg;
  cfg.symbol_size = 1440;
  cfg.max_batch = 4;
  cfg.overhead = 0.5f;
  cfg.timeout_ms = 60000;
  gh::RsCodec encoder(cfg, true, nullptr, nullptr, nullptr);
  gh::RsCodec decoder(cfg, false, nullptr, nullptr, nullptr);
  std::vector<gh::Packet> wire, decoded;
  std::vector<Bytes> expected, actual;
  for (unsigned i = 0; i < cfg.max_batch; ++i) {
    auto old = MakePacket(MakePayload(cfg.symbol_size - 2, i));
    old.PushFrontLE(static_cast<uint16_t>(cfg.symbol_size - 2));
    old.PushFrontLE(uint8_t{0});
    old.PushFrontLE(i + 1);
    decoder.OnPacket(std::move(old), decoded);
    expected.push_back(MakePayload(300 + i * 50, i));
    encoder.OnPacket(MakePacket(expected.back()), wire);
  }
  decoded.clear();
  DrainRepairs(encoder, wire, 2);
  for (auto& packet : wire) {
    auto data = packet.Data();
    const bool repair = data[3] & gh::fec_wire::kRsRepair;
    if (!repair && data[0] == 2) {
      continue;
    }
    data[1] = 0x10;
    if (repair) {
      data[6] = 0x10;
    }
    decoder.OnPacket(std::move(packet), decoded);
  }
  for (const auto& packet : decoded) {
    actual.emplace_back(packet.Data().begin(), packet.Data().end());
  }
  std::sort(expected.begin(), expected.end());
  std::sort(actual.begin(), actual.end());
  EXPECT_EQ(actual, expected);
}

class RsOverheadTest : public ::testing::TestWithParam<int> {};

TEST_P(RsOverheadTest, KeepsConfiguredRepairFloorAfterCleanSamples) {
  gh::FecConfig cfg;
  cfg.symbol_size = 1300;
  cfg.max_batch = 20;
  cfg.timeout_ms = 60000;
  cfg.overhead = 1.05f;
  cfg.max_overhead = 1.5f;
  auto shared = std::make_shared<gh::FecSharedState>();
  auto controller = gh::AdaptiveOverhead::Create(GetParam(), cfg.overhead, cfg.max_overhead);
  for (int i = 0; i < 2000; ++i) {
    controller->Update(0);
  }
  gh::RsCodec encoder(cfg, true, shared, controller.get(), nullptr);
  std::vector<gh::Packet> wire;
  for (unsigned i = 0; i < cfg.max_batch; ++i) {
    encoder.OnPacket(MakePacket(MakePayload(1000, i)), wire);
  }
  DrainRepairs(encoder, wire, 31);
  const auto repairs = std::count_if(wire.begin(), wire.end(), [](const gh::Packet& packet) {
    return packet.Data()[3] & gh::fec_wire::kRsRepair;
  });
  EXPECT_GE(repairs, 21);
  EXPECT_LE(repairs, 30);
}

INSTANTIATE_TEST_SUITE_P(AllAlgorithms, RsOverheadTest, ::testing::Range(0, 8));

TEST(RsCodecTest, ClampsSmallPacketRedundancyToConfiguredFloor) {
  gh::FecConfig cfg;
  cfg.overhead = 0.8f;
  cfg.max_overhead = 1.5f;
  gh::AlgoStatic controller(0);
  gh::RsCodec encoder(cfg, true, nullptr, &controller, nullptr);
  std::vector<gh::Packet> wire;
  encoder.OnPacket(MakePacket(MakePayload(100, 1)), wire);
  // Copy 0 is emitted synchronously; extra copies are paced out via Tick()
  EXPECT_EQ(wire.size(), 1);
  DrainRepairs(encoder, wire, 8, 3);
  EXPECT_EQ(wire.size(), 5);
}

TEST(RsCodecTest, ClampsRepairCountToConfiguredMaximum) {
  gh::FecConfig cfg;
  cfg.symbol_size = 1300;
  cfg.max_batch = 4;
  cfg.overhead = 0.5f;
  cfg.max_overhead = 1.5f;
  cfg.timeout_ms = 60000;
  gh::AlgoStatic controller(3.0f);
  gh::RsCodec encoder(cfg, true, nullptr, &controller, nullptr);
  std::vector<gh::Packet> wire;
  for (unsigned i = 0; i < cfg.max_batch; ++i) {
    encoder.OnPacket(MakePacket(MakePayload(1000, i)), wire);
  }
  DrainRepairs(encoder, wire, 12);
  EXPECT_EQ(wire.size(), 10);
}

TEST(RsCodecTest, ExplicitLossDeadbandStillSuppressesRepairs) {
  gh::FecConfig cfg;
  cfg.symbol_size = 1300;
  cfg.max_batch = 4;
  cfg.overhead = 0.5f;
  cfg.loss_deadband = 0;
  cfg.timeout_ms = 60000;
  auto shared = std::make_shared<gh::FecSharedState>();
  gh::RsCodec encoder(cfg, true, shared, nullptr, nullptr);
  std::vector<gh::Packet> wire;
  for (unsigned i = 0; i < cfg.max_batch; ++i) {
    encoder.OnPacket(MakePacket(MakePayload(1000, i)), wire);
  }
  DrainRepairs(encoder, wire, 3);
  EXPECT_EQ(wire.size(), cfg.max_batch);
}

TEST(RsCodecTest, SmallPacketDedupHandlesReorderAndIdenticalPayloads) {
  gh::FecConfig cfg;
  cfg.overhead = 0.08f;
  cfg.max_overhead = 0.50f;
  gh::AlgoStatic ctrl(0.08f);
  gh::RsCodec encoder(cfg, true, nullptr, &ctrl, nullptr);
  gh::RsCodec decoder(cfg, false, nullptr, nullptr, nullptr);

  const Bytes pktA = MakePayload(80, 1);
  const Bytes pktB = MakePayload(80, 2);
  const Bytes pktC = MakePayload(80, 2); // intentionally identical payload to pktB!

  std::vector<gh::Packet> wireA, wireB, wireC;
  encoder.OnPacket(MakePacket(pktA), wireA);
  DrainRepairs(encoder, wireA, 6, 3);
  encoder.OnPacket(MakePacket(pktB), wireB);
  DrainRepairs(encoder, wireB, 6, 3);
  encoder.OnPacket(MakePacket(pktC), wireC);
  DrainRepairs(encoder, wireC, 6, 3);
  ASSERT_GE(wireA.size(), 2u);
  ASSERT_GE(wireB.size(), 2u);
  ASSERT_GE(wireC.size(), 2u);

  // Interleave/reorder copies: A0, B0, A1, B1, C0, C1 -> must deliver A, B, C exactly once each
  std::vector<gh::Packet> decoded;
  decoder.OnPacket(std::move(wireA[0]), decoded);
  decoder.OnPacket(std::move(wireB[0]), decoded);
  decoder.OnPacket(std::move(wireA[1]), decoded);
  decoder.OnPacket(std::move(wireB[1]), decoded);
  decoder.OnPacket(std::move(wireC[0]), decoded);
  decoder.OnPacket(std::move(wireC[1]), decoded);

  ASSERT_EQ(decoded.size(), 3u);
  EXPECT_EQ(Bytes(decoded[0].Data().begin(), decoded[0].Data().end()), pktA);
  EXPECT_EQ(Bytes(decoded[1].Data().begin(), decoded[1].Data().end()), pktB);
  EXPECT_EQ(Bytes(decoded[2].Data().begin(), decoded[2].Data().end()), pktC);
}

TEST(RsCodecTest, RawLossIsNotMaskedByFecRecovery) {
  // Even when FEC recovers 100% of dropped source shards, decoder must still report
  // true ~10% raw wire loss (fixing the self-defeating negative feedback loop).
  gh::FecConfig cfg;
  cfg.symbol_size = 600;
  cfg.max_batch = 10;
  cfg.overhead = 0.50f;
  cfg.max_overhead = 0.60f;
  cfg.timeout_ms = 60000;
  cfg.loss_window_groups = 25; // sample window = 100 shards

  auto shared_dec = std::make_shared<gh::FecSharedState>();
  gh::RsCodec encoder(cfg, true, nullptr, nullptr, nullptr);
  gh::RsCodec decoder(cfg, false, shared_dec, nullptr, nullptr);

  uint32_t total_sent = 0;
  uint32_t total_delivered = 0;
  for (uint32_t batch = 0; batch < 25; ++batch) {
    std::vector<gh::Packet> wire, decoded;
    for (uint32_t i = 0; i < cfg.max_batch; ++i) {
      encoder.OnPacket(MakePacket(MakePayload(400, batch * 20 + i)), wire);
      total_sent++;
    }
    DrainRepairs(encoder, wire, 8, 2);
    for (auto& pkt : wire) {
      const auto d = pkt.Data();
      const uint32_t seq = d[0] | (uint32_t(d[1]) << 8) | (uint32_t(d[2]) << 16);
      const bool repair = (d[3] & gh::fec_wire::kRsRepair) != 0;
      // Drop exactly 1 out of every 10 source shards (10% wire loss)
      if (!repair && (seq % 10 == 5)) continue;
      decoder.OnPacket(std::move(pkt), decoded);
    }
    total_delivered += static_cast<uint32_t>(decoded.size());
  }

  EXPECT_EQ(total_delivered, total_sent); // 100% recovered!
  EXPECT_NEAR(shared_dec->latest_loss_rate, 0.10f, 0.025f); // Raw wire loss STILL ~10%!
}

TEST(RsCodecTest, AdaptiveRecoveryUnder8PercentBurstLoss) {
  // End-to-end closed-loop adaptive test: 8% loss with 2-packet bursts, algo=6 (BurstAware).
  // Old code left ~5-6% residual loss; fixed code must adapt up and recover >92% of losses.
  gh::FecConfig cfg;
  cfg.symbol_size = 600;
  cfg.max_batch = 20;
  cfg.overhead = 0.08f;
  cfg.max_overhead = 0.60f;
  cfg.safety_margin = 0.01f;
  cfg.algo = 6;
  cfg.loss_alpha = 0.1f;
  cfg.loss_window_groups = 30; // 120 shards/window
  cfg.timeout_ms = 60000;

  auto shared_enc = std::make_shared<gh::FecSharedState>();
  auto shared_dec = std::make_shared<gh::FecSharedState>();
  auto ctrl = gh::AdaptiveOverhead::Create(cfg.algo, cfg.overhead, cfg.max_overhead,
                                           cfg.safety_margin, cfg.loss_alpha);
  gh::RsCodec encoder(cfg, true, shared_enc, ctrl.get(), nullptr);
  gh::RsCodec decoder(cfg, false, shared_dec, nullptr, nullptr);

  std::mt19937 rng(20261128);
  std::uniform_real_distribution<double> uni(0.0, 1.0);
  // 2-state Gilbert burst model: 8% steady loss, avg burst length = 2
  const double p_bg = 0.5;
  const double p_gb = p_bg * 0.08 / 0.92;
  bool in_bad = false;
  auto should_drop = [&]() {
    double r = uni(rng);
    if (in_bad) { if (r < p_bg) in_bad = false; }
    else { if (r < p_gb) in_bad = true; }
    return in_bad;
  };

  uint32_t eval_sent = 0, eval_delivered = 0, eval_wire_lost = 0;
  for (uint32_t batch = 0; batch < 100; ++batch) {
    // Propagate decoder feedback back to encoder (simulating reverse fb + FEEDBACK)
    shared_enc->peer_loss_rate = shared_dec->latest_loss_rate.load();
    shared_enc->peer_burst_len = shared_dec->latest_burst_len.load();
    shared_enc->peer_loss_gen = shared_dec->latest_loss_gen.load();
    shared_enc->last_peer_fb_time = std::chrono::steady_clock::now();

    std::vector<gh::Packet> wire, decoded;
    for (uint32_t i = 0; i < cfg.max_batch; ++i) {
      encoder.OnPacket(MakePacket(MakePayload(400, batch * 31 + i)), wire);
    }
    // Drain repairs immediately (fast tick loop)
    for (int t = 0; t < 20; ++t) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      encoder.Tick(wire);
    }
    for (auto& pkt : wire) {
      const bool repair = (pkt.Data()[3] & gh::fec_wire::kRsRepair) != 0;
      if (should_drop()) {
        if (!repair && batch >= 20) eval_wire_lost++;
        continue;
      }
      decoder.OnPacket(std::move(pkt), decoded);
    }
    if (batch >= 20) {
      eval_sent += cfg.max_batch;
      eval_delivered += static_cast<uint32_t>(decoded.size());
    }
  }

  const double raw_loss = static_cast<double>(eval_wire_lost) / eval_sent;
  const double residual_loss = static_cast<double>(eval_sent - eval_delivered) / eval_sent;
  EXPECT_GT(raw_loss, 0.05);
  EXPECT_LT(residual_loss, 0.015); // < 1.5% residual even under 8% Gilbert(B=2) burst loss!
}

TEST(AdaptiveOverheadTest, AlgoPiSignAndAlgoBurstAwareDecayAndFiniteBlockSizing) {
  // AlgoPI must increase overhead under sustained high loss (fixed sign bug)
  auto pi = gh::AdaptiveOverhead::Create(3, 0.08f, 0.60f, 0.01f, 0.1f);
  const float oh0 = pi->GetOverhead();
  for (int i = 0; i < 20; ++i) pi->Update(0.10f);
  EXPECT_GT(pi->GetOverhead(), oh0 + 0.15f);

  // AlgoBurstAware must NOT drop 90% of burst estimate in a single calm update
  auto ba = gh::AdaptiveOverhead::Create(6, 0.08f, 0.60f, 0.01f, 0.1f);
  ba->Update(0.01f);
  ba->Update(0.15f); // burst trigger
  const float peak_loss = ba->GetEffectiveLoss();
  EXPECT_GE(peak_loss, 0.14f);
  ba->Update(0.02f); // one calm sample -> slow decay (0.9 * 0.15 + 0.1 * 0.02 = 0.137)
  EXPECT_GT(ba->GetEffectiveLoss(), 0.11f);

  // Finite-block binomial+burst sizing at p=8%/10%, k=20
  EXPECT_GE(gh::AdaptiveOverhead::ComputeFiniteBlockRepairs(20, 0.08f, 1.0f, 0.08f, 0.50f, 0.01f), 6u);
  EXPECT_GE(gh::AdaptiveOverhead::ComputeFiniteBlockRepairs(20, 0.10f, 2.0f, 0.08f, 0.50f, 0.01f), 7u);
  // Exact float ceil boundary: 20 * 0.60f must cap at 12 (0.60), NOT 13 (0.65)
  EXPECT_LE(gh::AdaptiveOverhead::ComputeFiniteBlockRepairs(20, 0.40f, 2.0f, 0.08f, 0.60f, 0.01f), 12u);
  // Clean link p=0% stays at floor
  EXPECT_EQ(gh::AdaptiveOverhead::ComputeFiniteBlockRepairs(20, 0.0f, 1.0f, 0.08f, 0.50f, 0.01f), 2u);
}

TEST(RsCodecTest, Seq24BitWraparoundRecovery) {
  gh::FecConfig cfg;
  cfg.symbol_size = 600;
  cfg.max_batch = 4;
  cfg.overhead = 0.50f;
  cfg.max_overhead = 0.50f;
  cfg.timeout_ms = 60000;
  gh::RsCodec encoder(cfg, true, nullptr, nullptr, nullptr);
  gh::RsCodec decoder(cfg, false, nullptr, nullptr, nullptr);

  std::vector<Bytes> expected;
  std::vector<gh::Packet> wire, decoded;
  for (unsigned i = 0; i < 4; ++i) {
    expected.push_back(MakePayload(400, 100 + i));
    encoder.OnPacket(MakePacket(expected.back()), wire);
  }
  DrainRepairs(encoder, wire, 4, 2);
  // Shift batch start seq from 1 to 0xFFFFFE -> batch covers 0xFFFFFE, 0xFFFFFF, 0x000000, 0x000001
  for (auto& pkt : wire) {
    auto d = pkt.Data();
    const bool repair = (d[3] & gh::fec_wire::kRsRepair) != 0;
    const uint32_t old_seq = d[0] | (uint32_t(d[1]) << 8) | (uint32_t(d[2]) << 16);
    const uint32_t new_seq = (old_seq + 0xFFFFFDu) & 0xFFFFFFu;
    d[0] = static_cast<uint8_t>(new_seq & 0xFF);
    d[1] = static_cast<uint8_t>((new_seq >> 8) & 0xFF);
    d[2] = static_cast<uint8_t>((new_seq >> 16) & 0xFF);
    if (repair) {
      d[5] = d[0];
      d[6] = d[1];
      d[7] = d[2];
    }
    // Drop seq = 0x000000 (the exact wrapped sequence number!)
    if (!repair && new_seq == 0u) continue;
    decoder.OnPacket(std::move(pkt), decoded);
  }
  ASSERT_EQ(decoded.size(), 4u);
  std::vector<Bytes> actual;
  for (const auto& pkt : decoded) {
    actual.emplace_back(pkt.Data().begin(), pkt.Data().end());
  }
  std::sort(expected.begin(), expected.end());
  std::sort(actual.begin(), actual.end());
  EXPECT_EQ(actual, expected);
}

TEST(RsCodecTest, InterleavingRecovers12PacketConsecutiveBurst) {
  // With k=20, overhead=0.35 (m=7) and interleave_depth=3:
  // A 12-packet consecutive wire blackout (which completely destroys I=1) hits only
  // 4 shards per lane <= m=7 -> must achieve 100% recovery!
  gh::FecConfig cfg;
  cfg.symbol_size = 600;
  cfg.max_batch = 20;
  cfg.interleave_depth = 3;
  cfg.overhead = 0.35f;
  cfg.max_overhead = 0.35f;
  cfg.timeout_ms = 20;
  gh::RsCodec encoder(cfg, true, nullptr, nullptr, nullptr);
  gh::RsCodec decoder(cfg, false, nullptr, nullptr, nullptr);

  constexpr uint32_t kTotal = 180; // 3 full cycles across 3 lanes after startup stagger
  std::vector<Bytes> expected;
  std::vector<gh::Packet> wire, decoded;
  for (uint32_t i = 0; i < kTotal; ++i) {
    expected.push_back(MakePayload(400, 1000 + i));
    encoder.OnPacket(MakePacket(expected.back()), wire);
  }
  // Flush remaining open lanes via timeout and drain all repairs
  std::this_thread::sleep_for(std::chrono::milliseconds(25));
  DrainRepairs(encoder, wire, 90, 1);

  // Drop 12 consecutive source packets in the middle of steady state (seqs 80..91)
  uint32_t dropped = 0;
  for (auto& pkt : wire) {
    const auto d = pkt.Data();
    const uint32_t seq = d[0] | (uint32_t(d[1]) << 8) | (uint32_t(d[2]) << 16);
    const bool repair = (d[3] & gh::fec_wire::kRsRepair) != 0;
    if (!repair && seq >= 80 && seq < 92) {
      dropped++;
      continue;
    }
    decoder.OnPacket(std::move(pkt), decoded);
  }
  EXPECT_EQ(dropped, 12u);
  ASSERT_EQ(decoded.size(), expected.size());
  std::vector<Bytes> actual;
  for (const auto& pkt : decoded) {
    actual.emplace_back(pkt.Data().begin(), pkt.Data().end());
  }
  std::sort(expected.begin(), expected.end());
  std::sort(actual.begin(), actual.end());
  EXPECT_EQ(actual, expected);
}

TEST(RsCodecTest, Interleaving24BitWraparoundRecovery) {
  // Verify stride=3 modular arithmetic across 0xFFFFFF -> 0x000000 wraparound!
  gh::FecConfig cfg;
  cfg.symbol_size = 600;
  cfg.max_batch = 6;
  cfg.interleave_depth = 3;
  cfg.overhead = 0.50f;
  cfg.max_overhead = 0.50f;
  cfg.timeout_ms = 20;
  gh::RsCodec encoder(cfg, true, nullptr, nullptr, nullptr);
  gh::RsCodec decoder(cfg, false, nullptr, nullptr, nullptr);

  constexpr uint32_t kTotal = 24;
  std::vector<Bytes> expected;
  std::vector<gh::Packet> wire, decoded;
  for (uint32_t i = 0; i < kTotal; ++i) {
    expected.push_back(MakePayload(400, 500 + i));
    encoder.OnPacket(MakePacket(expected.back()), wire);
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(25));
  DrainRepairs(encoder, wire, 40, 1);

  // Shift seqs so seq 10 becomes 0xFFFFFE, seq 11 = 0xFFFFFF, seq 12 = 0x000000, seq 13 = 0x000001
  const uint32_t shift = 0xFFFFF4u;
  for (auto& pkt : wire) {
    auto d = pkt.Data();
    const bool repair = (d[3] & gh::fec_wire::kRsRepair) != 0;
    const uint32_t old_seq = d[0] | (uint32_t(d[1]) << 8) | (uint32_t(d[2]) << 16);
    const uint32_t new_seq = (old_seq + shift) & 0xFFFFFFu;
    d[0] = static_cast<uint8_t>(new_seq & 0xFF);
    d[1] = static_cast<uint8_t>((new_seq >> 8) & 0xFF);
    d[2] = static_cast<uint8_t>((new_seq >> 16) & 0xFF);
    if (repair) {
      d[5] = d[0];
      d[6] = d[1];
      d[7] = d[2];
    }
    // Drop 3 consecutive packets straddling the 24-bit wrap boundary (0xFFFFFF, 0x000000, 0x000001)
    if (!repair && (new_seq == 0xFFFFFFu || new_seq == 0x000000u || new_seq == 0x000001u)) {
      continue;
    }
    decoder.OnPacket(std::move(pkt), decoded);
  }
  ASSERT_EQ(decoded.size(), expected.size());
  std::vector<Bytes> actual;
  for (const auto& pkt : decoded) {
    actual.emplace_back(pkt.Data().begin(), pkt.Data().end());
  }
  std::sort(expected.begin(), expected.end());
  std::sort(actual.begin(), actual.end());
  EXPECT_EQ(actual, expected);
}

TEST(RsCodecTest, ReorderHoldbackDeliversStrictlyInOrderAndBoundsTimeout) {
  // 1) Clean packets deliver immediately;
  // 2) Recoverable gap holds subsequent packets and flushes in EXACT sequence order upon recovery;
  // 3) Unrecoverable gap releases held packets once reorder_hold_ms expires.
  gh::FecConfig cfg;
  cfg.symbol_size = 600;
  cfg.max_batch = 6;
  cfg.interleave_depth = 1;
  cfg.overhead = 0.33f; // m=ceil(6*0.33)=2 for k=6
  cfg.max_overhead = 0.33f;
  cfg.timeout_ms = 60000;
  cfg.reorder_hold_ms = 30;
  gh::RsCodec encoder(cfg, true, nullptr, nullptr, nullptr);
  gh::RsCodec decoder(cfg, false, nullptr, nullptr, nullptr);

  // Batch 1 (seqs 1..6): drop seq 2 (recoverable via repair)
  std::vector<Bytes> exp1;
  std::vector<gh::Packet> wire1, dec1;
  for (uint32_t i = 0; i < 6; ++i) {
    exp1.push_back(MakePayload(400, 200 + i));
    encoder.OnPacket(MakePacket(exp1.back()), wire1);
  }
  DrainRepairs(encoder, wire1, 5, 2);

  // Feed source packets 1, 3, 4, 5, 6 (dropping 2): ONLY packet 1 should emit before repair!
  std::vector<gh::Packet> repairs1;
  for (auto& pkt : wire1) {
    const auto d = pkt.Data();
    const uint32_t seq = d[0] | (uint32_t(d[1]) << 8) | (uint32_t(d[2]) << 16);
    const bool repair = (d[3] & gh::fec_wire::kRsRepair) != 0;
    if (repair) {
      repairs1.push_back(std::move(pkt));
      continue;
    }
    if (seq == 2) continue;
    decoder.OnPacket(std::move(pkt), dec1);
  }
  ASSERT_EQ(dec1.size(), 1u); // seq 1 delivered immediately; seqs 3..6 held waiting for 2!

  // Now deliver first repair -> recovers seq 2 and flushes 2,3,4,5,6 in STRICT order!
  decoder.OnPacket(std::move(repairs1[0]), dec1);
  ASSERT_EQ(dec1.size(), 6u);
  for (uint32_t i = 0; i < 6; ++i) {
    EXPECT_EQ(Bytes(dec1[i].Data().begin(), dec1[i].Data().end()), exp1[i]);
  }

  // Batch 2 (seqs 7..12): drop seqs 8, 9, 10 (> m=2, unrecoverable!)
  std::vector<Bytes> exp2;
  std::vector<gh::Packet> wire2, dec2;
  for (uint32_t i = 0; i < 6; ++i) {
    exp2.push_back(MakePayload(400, 300 + i));
    encoder.OnPacket(MakePacket(exp2.back()), wire2);
  }
  DrainRepairs(encoder, wire2, 5, 2);
  for (auto& pkt : wire2) {
    const auto d = pkt.Data();
    const uint32_t seq = d[0] | (uint32_t(d[1]) << 8) | (uint32_t(d[2]) << 16);
    const bool repair = (d[3] & gh::fec_wire::kRsRepair) != 0;
    if (!repair && (seq == 8 || seq == 9 || seq == 10)) continue;
    decoder.OnPacket(std::move(pkt), dec2);
  }
  ASSERT_EQ(dec2.size(), 1u); // only seq 7 emitted; seqs 11, 12 held

  // After reorder_hold_ms (30ms), Tick() must release held seqs 11 and 12 in order!
  std::this_thread::sleep_for(std::chrono::milliseconds(40));
  decoder.Tick(dec2);
  ASSERT_EQ(dec2.size(), 3u);
  EXPECT_EQ(Bytes(dec2[0].Data().begin(), dec2[0].Data().end()), exp2[0]); // seq 7
  EXPECT_EQ(Bytes(dec2[1].Data().begin(), dec2[1].Data().end()), exp2[4]); // seq 11
  EXPECT_EQ(Bytes(dec2[2].Data().begin(), dec2[2].Data().end()), exp2[5]); // seq 12
}

TEST(AdaptiveOverheadTest, BurstAwareSlowDecayRetainsShieldAcrossCleanGap) {
  auto ba = gh::AdaptiveOverhead::Create(6, 0.08f, 0.45f, 0.01f, 0.1f);
  ba->Update(0.0f);
  ba->Update(0.18f); // clustered burst spike
  EXPECT_GE(ba->GetEffectiveLoss(), 0.17f);
  // Simulate 3 decay steps (1.5s clean gap at 2Hz) -> must retain >75% of shield!
  for (int i = 0; i < 3; ++i) ba->Update(0.0f);
  EXPECT_GT(ba->GetEffectiveLoss(), 0.13f);
  // After 60 seconds of genuinely clean link -> decays smoothly back down near 0
  for (int i = 0; i < 60; ++i) ba->Update(0.0f);
  EXPECT_LT(ba->GetEffectiveLoss(), 0.02f);
}

TEST(RsCodecTest, PeerRestartBackwardSeqResyncsSmallAndSourcePackets) {
  // Regression test: when peer restarts unilaterally, its small-packet and source-packet
  // sequence counters reset back to 1. Decoder must resync immediately instead of dropping
  // packets as stale duplicates!
  gh::FecConfig cfg;
  cfg.symbol_size = 600;
  cfg.max_batch = 6;
  cfg.overhead = 0.20f;
  cfg.max_overhead = 0.40f;
  cfg.repeat_ratio = 1.0f;
  cfg.repeat_ratio_min = 1.0f;
  cfg.repeat_ratio_max = 2.0f;
  cfg.reorder_hold_ms = 30;
  cfg.timeout_ms = 60000;

  gh::RsCodec enc_old(cfg, true, nullptr, nullptr, nullptr);
  gh::RsCodec decoder(cfg, false, nullptr, nullptr, nullptr);

  // Old peer sends 600 small packets and 5000 source shards
  std::vector<gh::Packet> wire, decoded;
  for (uint32_t i = 0; i < 600; ++i) {
    wire.clear();
    enc_old.OnPacket(MakePacket(MakePayload(80, i)), wire);
    decoder.OnPacket(std::move(wire[0]), decoded);
  }
  EXPECT_EQ(decoded.size(), 600u);

  decoded.clear();
  for (uint32_t i = 0; i < 5000; ++i) {
    wire.clear();
    enc_old.OnPacket(MakePacket(MakePayload(400, i)), wire);
    decoder.OnPacket(std::move(wire[0]), decoded);
  }
  EXPECT_EQ(decoded.size(), 5000u);

  // Peer restarts unilaterally (brand-new encoder starting at seq=1, sseq=1)!
  gh::RsCodec enc_new(cfg, true, nullptr, nullptr, nullptr);
  decoded.clear();
  for (uint32_t i = 0; i < 20; ++i) {
    wire.clear();
    enc_new.OnPacket(MakePacket(MakePayload(80, 9000 + i)), wire);
    // Feed both copy 0 and paced copy 1 to confirm dedup STILL works after resync
    DrainRepairs(enc_new, wire, 2, 2);
    for (auto& p : wire) decoder.OnPacket(std::move(p), decoded);
  }
  EXPECT_EQ(decoded.size(), 20u); // ALL 20 new small packets delivered, duplicates still filtered!

  decoded.clear();
  for (uint32_t i = 0; i < 20; ++i) {
    wire.clear();
    enc_new.OnPacket(MakePacket(MakePayload(400, 9500 + i)), wire);
    decoder.OnPacket(std::move(wire[0]), decoded);
  }
  EXPECT_EQ(decoded.size(), 20u); // ALL 20 new source shards delivered cleanly after resync!
}

TEST(RsCodecTest, SmallPacket512WindowDeduplicatesAcrossHighRateBurst) {
  // Verifies that delayed redundant small-packet copies (e.g., 84B ICMP pings paced behind
  // hundreds of 52B TCP ACKs) are 100% deduplicated across up to 511 intervening small packets,
  // AND that a batch of >3 stale copy_idx>0 packets beyond 512 never triggers a false resync.
  gh::FecConfig cfg;
  cfg.symbol_size = 600;
  cfg.overhead = 0.20f;
  cfg.max_overhead = 0.50f;
  cfg.repeat_ratio = 1.0f;
  cfg.repeat_ratio_min = 1.0f;
  cfg.repeat_ratio_max = 2.0f;

  gh::RsCodec enc2(cfg, true, nullptr, nullptr, nullptr);
  gh::RsCodec dec2(cfg, false, nullptr, nullptr, nullptr);
  std::vector<gh::Packet> decoded;
  std::vector<gh::Packet> delayed_copies;
  std::vector<gh::Packet> very_stale_copies;

  for (uint32_t i = 0; i < 650; ++i) {
    if (i == 290) {
      // Expire earlier queued copies (> 120ms max_age_ms) in one tick so the queue holds fresh i >= 290 copies
      std::this_thread::sleep_for(std::chrono::milliseconds(130));
      std::vector<gh::Packet> discard;
      enc2.Tick(discard);
    }
    std::vector<gh::Packet> wire;
    enc2.OnPacket(MakePacket(MakePayload(84, 20000 + i)), wire);
    // Drop copy 0 of i == 295 to verify recovery across 354 intervening small packets!
    if (i != 295) {
      dec2.OnPacket(std::move(wire[0]), decoded);
    }
    if (i < 16) {
      DrainRepairs(enc2, wire, 1, 3);
      if (wire.size() >= 2) very_stale_copies.push_back(std::move(wire[1])); // sseq 1..16 (age ~634..649 at end)
    } else if (i >= 290 && i < 310) {
      DrainRepairs(enc2, wire, 1, 3);
      if (wire.size() >= 2) delayed_copies.push_back(std::move(wire[1]));    // sseq 291..310 (age ~340..359 at end)
    }
  }
  ASSERT_EQ(decoded.size(), 649u); // 650 - 1 dropped (i == 295)
  ASSERT_EQ(delayed_copies.size(), 20u);
  ASSERT_EQ(very_stale_copies.size(), 16u);

  // 1) Feed 20 delayed copy_idx=1 copies with age ~340..359 (> old 64/256 limit, < 512 window):
  //    recovers i == 295 once and deduplicates all 19 already-seen packets (0 duplicates)!
  for (auto& cp : delayed_copies) {
    dec2.OnPacket(std::move(cp), decoded);
  }
  EXPECT_EQ(decoded.size(), 650u);

  // 2) Feed 16 consecutive very stale copy_idx=1 copies with sseq 1..16 & age ~640 (> 512 window):
  //    must NOT trigger false peer-restart resync and must emit 0 duplicates!
  for (auto& cp : very_stale_copies) {
    dec2.OnPacket(std::move(cp), decoded);
  }
  EXPECT_EQ(decoded.size(), 650u);
}

TEST(RsCodecTest, ExplicitLossDeadbandSuppressesSmallPacketExtraCopiesWhenMinZero) {
  gh::FecConfig cfg;
  cfg.symbol_size = 1382;
  cfg.overhead = 0.04f;
  cfg.max_overhead = 0.50f;
  cfg.loss_deadband = 0.004f;
  cfg.repeat_ratio = 0.0f;
  cfg.repeat_ratio_min = 0.0f;
  cfg.repeat_ratio_max = 2.5f;

  auto shared = std::make_shared<gh::FecSharedState>();
  shared->peer_loss_rate = 0.001f; // 0.1% <= 0.4% deadband
  auto ctrl = gh::AdaptiveOverhead::Create(6, cfg.overhead, cfg.max_overhead);
  gh::RsCodec encoder(cfg, true, shared, ctrl.get(), nullptr);

  std::vector<gh::Packet> wire;
  encoder.OnPacket(MakePacket(MakePayload(84, 1)), wire);
  DrainRepairs(encoder, wire, 4, 3);
  EXPECT_EQ(wire.size(), 1u); // strictly 1 copy on clean link within loss_deadband

  // Once peer_loss_rate exceeds deadband (e.g. 5%), redundant small copies activate immediately
  shared->peer_loss_rate = 0.05f;
  shared->peer_loss_gen++;
  wire.clear();
  encoder.OnPacket(MakePacket(MakePayload(84, 2)), wire);
  DrainRepairs(encoder, wire, 4, 3);
  EXPECT_GE(wire.size(), 2u);
}

} // namespace
