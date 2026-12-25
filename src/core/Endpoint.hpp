#pragma once

#include <functional>

#include "Cancel.hpp"
#include "Coroutine.hpp"
#include "ErrorCode.hpp"
#include "Packet.hpp"
#include "PipielineUsageCounter.hpp"
#include "ServiceBase.hpp"

namespace gh {

class EndpointInput : virtual public Service {
public:
  using RawRxFn = std::function<bool(uint8_t*, std::size_t)>;

  virtual ~EndpointInput() = 0;
  virtual ErrorCode TryRead(Packet&) { return ErrorCode{AppErrorCategory::kOperationAborted, kAppError}; }
  virtual Omni::Fiber::Coroutine<ErrorCode> Read(Packet&, Cancel&) = 0;
  virtual PipielineUsageCounter& GetPipielineUsageCounter() = 0;

  virtual bool SupportsDirectRawRx() const noexcept { return false; }
  virtual void SetDirectRawRx(RawRxFn) {}
  virtual void ClearDirectRawRx() {}
};

class EndpointOutput : virtual public Service {
public:
  virtual ~EndpointOutput() = 0;
  virtual bool TryWriteSync(Packet&, ErrorCode&) { return false; }
  virtual Omni::Fiber::Coroutine<ErrorCode> Write(Packet&, Cancel&) = 0;
  virtual Omni::Fiber::Coroutine<ErrorCode> WriteBatch(std::vector<Packet>& pkts, Cancel& c) {
    for (auto& p : pkts) { auto err = co_await Write(p, c); if (err) co_return err; }
    co_return ErrorCode{};
  }
  virtual PipielineUsageCounter& GetPipielineUsageCounter() = 0;
};

class Endpoint : virtual public ServiceBase, public EndpointInput, public EndpointOutput {
public:
  virtual ~Endpoint() = default;

  PipielineUsageCounter& GetPipielineUsageCounter() override { return _PipielineUsageCounter; }

protected:
  PipielineUsageCounter _PipielineUsageCounter;
};

template <typename Base> class EndpointSkipStart : public Base {
public:
  Omni::Fiber::Coroutine<ErrorCode> Start() override { co_return ErrorCode(); }
  Omni::Fiber::Coroutine<ErrorCode> Stop() override { co_return ErrorCode(); }
  PipielineUsageCounter& GetPipielineUsageCounter() override { return _PipielineUsageCounter; }

protected:
  PipielineUsageCounter _PipielineUsageCounter;
};

} // namespace gh
