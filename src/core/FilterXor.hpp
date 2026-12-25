#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "Filter.hpp"
#include "Packet.hpp"

namespace gh {

class FilterXor : public Filter {
public:
  explicit FilterXor(const std::vector<char>& key) : _Key(key) {
    if (!_Key.empty()) {
      std::size_t target = 4096;
      std::size_t reps = (target + _Key.size() - 1) / _Key.size();
      _ExpandedKey.reserve(reps * _Key.size());
      for (std::size_t r = 0; r < reps; ++r) {
        for (char ch : _Key) {
          _ExpandedKey.push_back(static_cast<uint8_t>(ch));
        }
      }
    }
  }

  bool SupportsRawSync() const override { return true; }

  void ApplyRawSync(uint8_t* __restrict dst, std::size_t total) noexcept override {
    const std::size_t klen = _ExpandedKey.size();
    if (klen == 0 || total == 0) {
      return;
    }
    const uint8_t* __restrict key_base = _ExpandedKey.data();

    std::size_t pos = 0;
    while (pos < total) {
      std::size_t chunk = total - pos;
      if (chunk > klen) {
        chunk = klen;
      }
      uint8_t* __restrict d = dst + pos;
      const uint8_t* __restrict k = key_base;
      std::size_t i = 0;

      if (((reinterpret_cast<std::uintptr_t>(d) | reinterpret_cast<std::uintptr_t>(k)) & 3u) == 0) {
        uint32_t* __restrict dw = reinterpret_cast<uint32_t*>(d);
        const uint32_t* __restrict kw = reinterpret_cast<const uint32_t*>(k);
        const std::size_t words = chunk >> 2;
        std::size_t w = 0;
        for (; w + 1 < words; w += 2) {
          uint32_t a = dw[w] ^ kw[w];
          uint32_t b = dw[w + 1] ^ kw[w + 1];
          dw[w] = a;
          dw[w + 1] = b;
        }
        if (w < words) {
          dw[w] ^= kw[w];
          ++w;
        }
        i = w << 2;
      } else {
        for (; i + 8 <= chunk; i += 8) {
          uint32_t d0, d1, k0, k1;
          std::memcpy(&d0, d + i, 4);
          std::memcpy(&d1, d + i + 4, 4);
          std::memcpy(&k0, k + i, 4);
          std::memcpy(&k1, k + i + 4, 4);
          d0 ^= k0;
          d1 ^= k1;
          std::memcpy(d + i, &d0, 4);
          std::memcpy(d + i + 4, &d1, 4);
        }
        if (i + 4 <= chunk) {
          uint32_t dv, kv;
          std::memcpy(&dv, d + i, 4);
          std::memcpy(&kv, k + i, 4);
          dv ^= kv;
          std::memcpy(d + i, &dv, 4);
          i += 4;
        }
      }
      for (; i < chunk; ++i) {
        d[i] ^= k[i];
      }
      pos += chunk;
    }
  }

  void ApplyXor(Packet& p) noexcept {
    ApplyRawSync(p._Data.data() + p._Offset, p._Length);
  }

  bool TryPipeSync(Packet& p, boost::system::error_code& ec) override {
    ApplyXor(p);
    ec.clear();
    return true;
  }

  Omni::Fiber::Coroutine<boost::system::error_code> Pipe(Packet& p, Cancel&) override {
    ApplyXor(p);
    co_return boost::system::error_code{};
  }

private:
  std::vector<char> _Key;
  std::vector<uint8_t> _ExpandedKey;
};

} // namespace gh
