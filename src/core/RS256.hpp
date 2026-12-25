#pragma once

#include <cstdint>
#include <vector>

namespace gh {

// GF(256) Cauchy systematic Reed-Solomon (strictly MDS for all k + m <= 256).
//
// - Systematic: the first k shards are the raw source data, sent immediately
//   (zero batch delay on the wire).
// - Repair shards are Cauchy GF linear combinations:
//       repair_j[b] = SUM_i C[j][i] * src[i][b],  C[j][i] = 1 / ((k + j) ^ i)
//   Unlike raw Vandermonde [I | V], every square submatrix of a Cauchy matrix
//   over GF(256) is guaranteed non-singular, so ANY k shards out of k + m
//   (for any k + m <= 256) always decode without singular-matrix failures.
// - Decode: given any k shards (source unit rows + Cauchy repair rows),
//   invert the k x k coefficient matrix via GF(256) Gaussian elimination.
//
// Symbol size T is fixed for the whole batch (all shards T bytes).
class RS256 {
public:
    // Cauchy coefficient row for repair index j of a k-source batch:
    // C[j][i] = inv((k + j) ^ i) for i = 0..k-1. k bytes.
    static std::vector<uint8_t> RepairRow(uint32_t k, uint32_t j);

    // Coefficient rows for repair indices 0..m-1 (m*k bytes, row-major).
    static std::vector<uint8_t> BuildCoeffs(uint32_t k, uint32_t m);

    // Generate m repair shards from k source shards (each T bytes).
    // coeffs must be m*k bytes from BuildCoeffs. repairs[j] is T bytes.
    static void EncodeRepair(const std::vector<std::vector<uint8_t>>& src, uint32_t T,
                             const std::vector<uint8_t>& coeffs,
                             std::vector<std::vector<uint8_t>>& repairs);

    // Recover the k source shards from any k known shards.
    // known_rows[i] is the coefficient row of known shard i:
    //   source shard s   -> unit row e_s (k bytes, 1 at position s)
    //   repair shard j   -> RepairRow(k, j)
    // On success returns true and out_src[i] holds the i-th source shard (T bytes).
    static bool Decode(const std::vector<std::vector<uint8_t>>& known, uint32_t T,
                       const std::vector<std::vector<uint8_t>>& known_rows,
                       std::vector<std::vector<uint8_t>>& out_src);

public:
    static void InitTables();
private:
    static inline uint8_t Mul(uint8_t a, uint8_t b);
};

} // namespace gh
