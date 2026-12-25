#include "Pipeline.hpp"

#include <cerrno>
#include <cstring>
#include <memory>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "PipielineUsageCounter.hpp"

#include <boost/asio/buffer.hpp>
#include <boost/log/trivial.hpp>

#include "Endpoint.hpp"
#include "EndpointTun.hpp"
#include "EndpointUdpDynMux.hpp"
#include "ErrorCode.hpp"
#include "FecConfig.hpp"
#include "Filter.hpp"
#include "GetCurrentFiber.hpp"

namespace gh {

namespace {

void RunTxFastLoop(int tun_fd, UdpDynMux::Channel* ch, std::vector<Filter*> filters, int evfd) {
  static constexpr std::size_t kTxBatch = 32;
  struct alignas(8) TxSlot {
    uint8_t buf[2080];
  };
  std::vector<TxSlot> slots(kTxBatch);
  std::vector<struct iovec> iovs(kTxBatch);
  std::vector<struct mmsghdr> msgs(kTxBatch);
  std::size_t lens[kTxBatch];

  struct pollfd pfds[2];
  pfds[0].fd = tun_fd;
  pfds[0].events = POLLIN;
  pfds[1].fd = evfd;
  pfds[1].events = POLLIN;

  for (;;) {
    std::size_t count = 0;
    while (count < kTxBatch) {
      ssize_t n = ::read(tun_fd, slots[count].buf + 4, 2048);
      if (n > 0) {
        lens[count] = static_cast<std::size_t>(n);
        ++count;
      } else {
        if (n < 0 && errno == EINTR) {
          continue;
        }
        break;
      }
    }

    if (count == 0) {
      int pr = ::poll(pfds, 2, -1);
      if (pr < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      if (pfds[1].revents & POLLIN) {
        break;
      }
      continue;
    }

    UdpDynMux::Channel::FastTxTarget target;
    if (!ch->ReadFastTxTarget(target)) {
      continue;
    }
    int udp_fd = ch->UdpNativeFd();
    if (udp_fd < 0) {
      continue;
    }

    const uint8_t id_hi = static_cast<uint8_t>((target.remote_rx_id >> 8) & 0xffu);
    const uint8_t id_lo = static_cast<uint8_t>(target.remote_rx_id & 0xffu);

    for (std::size_t i = 0; i < count; ++i) {
      for (auto* f : filters) {
        f->ApplyRawSync(slots[i].buf + 4, lens[i]);
      }
      slots[i].buf[2] = id_hi;
      slots[i].buf[3] = id_lo;
      iovs[i].iov_base = slots[i].buf + 2;
      iovs[i].iov_len = lens[i] + 2;
      std::memset(&msgs[i].msg_hdr, 0, sizeof(msgs[i].msg_hdr));
      msgs[i].msg_hdr.msg_name = &target.addr;
      msgs[i].msg_hdr.msg_namelen = target.addr_len;
      msgs[i].msg_hdr.msg_iov = &iovs[i];
      msgs[i].msg_hdr.msg_iovlen = 1;
      msgs[i].msg_len = 0;
    }

    std::size_t sent = 0;
    while (sent < count) {
      int r = ::sendmmsg(udp_fd, msgs.data() + sent, static_cast<unsigned int>(count - sent), 0);
      if (r > 0) {
        sent += static_cast<std::size_t>(r);
      } else if (r < 0 && errno == EINTR) {
        continue;
      } else {
        break;
      }
    }
  }
}

} // namespace

Pipeline::Pipeline(boost::asio::io_context& io, std::shared_ptr<EndpointInput> in,
                   const std::vector<std::shared_ptr<Filter>>& filters,
                   std::shared_ptr<EndpointOutput> out)
    : _Io(io), _In(in), _Out(out), _Filters(filters) {}

Omni::Fiber::Coroutine<ErrorCode> Pipeline::Start() {
  (co_await Omni::Fiber::GetCurrentFiber())
      .Spawn(std::format("Pipeline:{:p}", static_cast<void*>(this)), [this]() mutable -> Omni::Fiber::Coroutine<void> {
        auto me = std::static_pointer_cast<Pipeline>(this->shared_from_this());
        BOOST_LOG_TRIVIAL(info) << "Pipeline(" << this << ") started";

        struct ActivePipelineGuard {
          PipielineUsageCounter& In;
          PipielineUsageCounter& Out;
          ActivePipelineGuard(EndpointInput& in, EndpointOutput& out)
              : In(in.GetPipielineUsageCounter()), Out(out.GetPipielineUsageCounter()) {
            In.AddPipeline();
            Out.AddPipeline();
          }
          ~ActivePipelineGuard() {
            In.RemovePipeline();
            Out.RemovePipeline();
          }
        } guard(*_In, *_Out);

        bool all_raw_sync = true;
        std::vector<Filter*> raw_filters;
        raw_filters.reserve(_Filters.size());
        for (const auto& f : _Filters) {
          if (!f->SupportsRawSync()) {
            all_raw_sync = false;
            break;
          }
          raw_filters.push_back(f.get());
        }

        auto* in_tun = dynamic_cast<Tun*>(_In.get());
        auto* out_ch = dynamic_cast<UdpDynMux::Channel*>(_Out.get());
        auto* in_ch = dynamic_cast<UdpDynMux::Channel*>(_In.get());
        auto* out_tun = dynamic_cast<Tun*>(_Out.get());

        const int mode = ResolveThreadMode(0, false);
        if (AllowRawFastPath() && mode >= 2 && all_raw_sync && in_tun != nullptr && out_ch != nullptr && in_tun->NativeFd() >= 0) {
          int evfd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
          if (evfd >= 0) {
            BOOST_LOG_TRIVIAL(info) << "Pipeline(" << this << ") mode=" << mode << " (2-thread batch TX fast-path)";
            std::thread tx_thread(RunTxFastLoop, in_tun->NativeFd(), out_ch, std::move(raw_filters), evfd);
            co_await _Stop.GetFiberCancelEvent();
            uint64_t one = 1;
            ssize_t wr = ::write(evfd, &one, sizeof(one));
            (void)wr;
            tx_thread.join();
            ::close(evfd);
            BOOST_LOG_TRIVIAL(info) << "Pipeline(" << this << ") exited";
            co_return;
          }
        } else if (AllowRawFastPath() && all_raw_sync && in_ch != nullptr && out_tun != nullptr && out_tun->NativeFd() >= 0) {
          BOOST_LOG_TRIVIAL(info) << "Pipeline(" << this << ") using direct raw RX fast-path";
          int tun_fd = out_tun->NativeFd();
          in_ch->SetDirectRawRx([tun_fd, raw_filters = std::move(raw_filters)](uint8_t* data, std::size_t len) -> bool {
            for (auto* f : raw_filters) {
              f->ApplyRawSync(data, len);
            }
            if (len == 0) {
              return true;
            }
            ssize_t n = ::write(tun_fd, data, len);
            (void)n;
            return true;
          });
          co_await _Stop.GetFiberCancelEvent();
          in_ch->ClearDirectRawRx();
          BOOST_LOG_TRIVIAL(info) << "Pipeline(" << this << ") exited";
          co_return;
        }

        co_await Process();
        BOOST_LOG_TRIVIAL(info) << "Pipeline(" << this << ") exited";
        co_return;
      });
  co_return ErrorCode{};
}

Omni::Fiber::Coroutine<void> Pipeline::Process() {
  std::size_t sync_streak = 0;
  while (!_Stop.IsTriggered()) {
    Packet p;
    ErrorCode err_read;
    if (sync_streak < 16) {
      err_read = _In->TryRead(p);
      if (!err_read) {
        ++sync_streak;
      } else if (err_read == ErrorCode{AppErrorCategory::kOperationAborted, kAppError}) {
        sync_streak = 0;
        err_read = co_await _In->Read(p, _Stop);
      } else {
        sync_streak = 0;
      }
    } else {
      sync_streak = 0;
      err_read = co_await _In->Read(p, _Stop);
    }
    if (err_read) {
      if (err_read == ErrorCode{AppErrorCategory::kOperationAborted, kAppError}) {
        BOOST_LOG_TRIVIAL(info) << "Pipeline(" << this << ") read cancelled detected";
        continue;
      } else if (err_read == ErrorCode{AppErrorCategory::kEndOfStream, kAppError}) {
        BOOST_LOG_TRIVIAL(info) << "Pipeline(" << this << ") EoF detected";
        break;
      } else if (IsCritical(err_read)) {
        BOOST_LOG_TRIVIAL(error) << "Pipeline(" << this << ") read error: " << err_read.message();
        throw boost::system::system_error(err_read, "Pipeline read error");
      } else {
        BOOST_LOG_TRIVIAL(warning) << "Pipeline(" << this
                                   << ") read error (non-critical): " << err_read.message();
      }
    }
    for (auto& i : _Filters) {
      boost::system::error_code err_pipe;
      if (!i->TryPipeSync(p, err_pipe)) {
        err_pipe = co_await i->Pipe(p, _Stop);
      }
      if (err_pipe) {
        if (err_pipe == ErrorCode{AppErrorCategory::kOperationAborted, kAppError}) {
          BOOST_LOG_TRIVIAL(info) << "Pipeline(" << this << ") filter cancelled detected";
          continue;
        } else if (IsCritical(err_pipe)) {
          BOOST_LOG_TRIVIAL(error) << "Pipeline(" << this << ") filter error: " << err_pipe.message();
          throw boost::system::system_error(err_pipe, "Pipeline filter error");
        } else {
          BOOST_LOG_TRIVIAL(warning)
              << "Pipeline(" << this << ") filter error (non-critical): " << err_pipe.message();
        }
      }
    }
    ErrorCode err_write;
    if (!_Out->TryWriteSync(p, err_write)) {
      err_write = co_await _Out->Write(p, _Stop);
    }
    if (err_write) {
      if (err_write == ErrorCode{AppErrorCategory::kOperationAborted, kAppError}) {
        BOOST_LOG_TRIVIAL(info) << "Pipeline(" << this << ") write cancelled detected";
        continue;
      } else if (IsCritical(err_write)) {
        BOOST_LOG_TRIVIAL(error) << "Pipeline(" << this << ") write error: " << err_write.message();
        throw boost::system::system_error(err_write, "Pipeline write error");
      } else {
        BOOST_LOG_TRIVIAL(warning) << "Pipeline(" << this
                                   << ") write error (non-critical): " << err_write.message();
      }
    }
  }
  co_return;
}

Omni::Fiber::Coroutine<ErrorCode> Pipeline::Stop() {
  _Stop.Trigger();
  co_return ErrorCode{};
}

bool Pipeline::IsCritical(const ErrorCode& ec) {
  if (ec.category() == boost::system::system_category()) {
    switch (ec.value()) {
    case boost::system::errc::invalid_argument:
    case boost::system::errc::io_error:
    case boost::system::errc::connection_refused:
    case boost::system::errc::network_unreachable:
    case boost::system::errc::host_unreachable:
    case boost::system::errc::operation_canceled:
      return false;
    default:
      return true;
    }
  } else if (ec.category() == kAppError) {
    switch (ec.value()) {
    case AppErrorCategory::kInvalidPacketSession:
    case AppErrorCategory::kInvalidPacketSize:
      return false;
    default:
      return true;
    }
  } else {
    return true;
  }
}

} // namespace gh
