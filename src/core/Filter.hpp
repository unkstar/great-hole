#pragma once

#include <cstddef>
#include <cstdint>

#include <boost/system/detail/error_code.hpp>

#include "Cancel.hpp"
#include "Coroutine.hpp"
#include "Packet.hpp"

namespace gh {

class Filter {
public:
  virtual ~Filter() = 0;
  virtual Omni::Fiber::Coroutine<boost::system::error_code> Pipe(Packet& p, Cancel&) = 0;
  virtual bool TryPipeSync(Packet&, boost::system::error_code&) { return false; }
  virtual bool SupportsRawSync() const { return false; }
  virtual void ApplyRawSync(uint8_t*, std::size_t) noexcept {}
};

} // namespace gh
