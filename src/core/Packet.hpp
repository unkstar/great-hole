#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <vector>

#include <boost/asio/buffer.hpp>

namespace gh {

class Packet final {
public:
  static constexpr const std::size_t kCapacity = 2048;
  static constexpr const std::size_t kReservedFront = 32;

  explicit Packet(const std::size_t length = kCapacity, const std::size_t offset = kReservedFront)
      : _Data(AcquireBuffer(length + offset)), _Offset(offset), _Length(length) {}
  ~Packet() { ReleaseBuffer(std::move(_Data)); }

  Packet(const Packet&) = delete;
  Packet& operator=(const Packet&) = delete;
  Packet(Packet&&) noexcept = default;
  Packet& operator=(Packet&& other) noexcept {
    if (this != &other) {
      ReleaseBuffer(std::move(_Data));
      _Data = std::move(other._Data);
      _Offset = other._Offset;
      _Length = other._Length;
    }
    return *this;
  }

  operator boost::asio::const_buffer() const { return {_Data.data() + _Offset, _Length}; }
  operator boost::asio::mutable_buffer() { return {_Data.data() + _Offset, _Length}; }

  std::size_t DataSize() const { return _Length; }
  std::size_t FrontSpace() const { return _Offset; }
  std::size_t BackSpace() const { return _Data.capacity() - _Offset - _Length; }

  std::span<uint8_t> Data() { return std::span<uint8_t>(_Data.data() + _Offset, _Length); }
  std::span<const uint8_t> Data() const { return std::span<const uint8_t>(_Data.data() + _Offset, _Length); }

  template <typename T>
    requires std::is_integral_v<T>
  void PushFront(T value) {
    T v = (std::endian::native == std::endian::little) ? std::byteswap(value) : value;
    PushFront(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&v), sizeof(v)));
  }

  void PushFront(std::span<const uint8_t> data) {
    assert(FrontSpace() >= data.size());
    _Offset -= data.size();
    _Length += data.size();
    std::copy(data.begin(), data.end(), _Data.data() + _Offset);
  }

  std::span<uint8_t> PopFront(std::size_t size) {
    assert(DataSize() >= size);
    auto span = std::span<uint8_t>(_Data.data() + _Offset, size);
    _Offset += size;
    _Length -= size;
    return span;
  }

  template <typename T>
    requires std::is_integral_v<T>
  void PushBack(T value) {
    T v = (std::endian::native == std::endian::little) ? std::byteswap(value) : value;
    PushBack(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&v), sizeof(v)));
  }

  void PushBack(std::span<const uint8_t> data) {
    assert(BackSpace() >= data.size());
    std::copy(data.begin(), data.end(), _Data.data() + _Offset + _Length);
    _Length += data.size();
  }

  std::span<uint8_t> PopBack(std::size_t size) {
    assert(DataSize() >= size);
    _Length -= size;
    return std::span<uint8_t>(_Data.data() + _Offset + _Length, size);
  }

  //  data
  //   | reserved_front |    data    | unused back |
  //
  //   |<-   offset   ->|<- length ->|
  //   |<-                 capacity              ->|
  //
  //
  std::vector<uint8_t> _Data;
  std::size_t _Offset;
  std::size_t _Length;

private:
  struct BufferPool {
    std::vector<std::vector<uint8_t>> buffers;
    bool alive = true;
    ~BufferPool() { alive = false; }
  };

  static BufferPool& GetPool() noexcept {
    thread_local BufferPool pool;
    return pool;
  }

  static std::vector<uint8_t> AcquireBuffer(std::size_t size) {
    if (size <= 8192) {
      auto& pool = GetPool();
      if (pool.alive && !pool.buffers.empty()) {
        auto buf = std::move(pool.buffers.back());
        pool.buffers.pop_back();
        if (buf.size() < size) {
          buf.resize(size);
        }
        return buf;
      }
    }
    return std::vector<uint8_t>(size);
  }

  static void ReleaseBuffer(std::vector<uint8_t>&& buf) noexcept {
    if (buf.capacity() >= kCapacity + kReservedFront && buf.capacity() <= 8192) {
      auto& pool = GetPool();
      if (pool.alive && pool.buffers.size() < 64) {
        pool.buffers.push_back(std::move(buf));
      }
    }
  }

public:
  // Little-endian PushFront (no byte swap on LE machines)
  template <typename T>
    requires std::is_integral_v<T>
  void PushFrontLE(T value) {
    if constexpr (std::endian::native == std::endian::big) {
      PushFront(std::byteswap(value));
    } else {
      PushFront(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&value), sizeof(value)));
    }
  }
  // Little-endian PopFront (reads raw LE bytes into value)
  template <typename T>
    requires std::is_integral_v<T>
  T PopFrontLE() {
    auto span = PopFront(sizeof(T));
    T result = 0;
    for (std::size_t i = 0; i < sizeof(T); i++) {
      result |= static_cast<T>(span[i]) << (i * 8);
    }
    return result;
  }
};

} // namespace gh
