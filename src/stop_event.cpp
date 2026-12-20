#include "stop_event.hpp"

#include <cerrno>
#include <system_error>
#include <sys/eventfd.h>
#include <unistd.h>

static_assert(std::atomic<bool>::is_always_lock_free);

StopEvent::StopEvent() : fd_(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC))
{
    if (fd_ < 0) throw std::system_error(errno, std::generic_category(), "eventfd");
}

StopEvent::~StopEvent() { close(fd_); }

void StopEvent::request() noexcept
{
    // 保留被中断代码的 errno，供信号处理入口安全调用。
    const int saved = errno;
    requested_.store(true);
    const uint64_t value = 1;
    while (write(fd_, &value, sizeof(value)) < 0 && errno == EINTR) {}
    errno = saved;
}

void StopEvent::reset()
{
    // 仅在上一轮等待者全部退出后复用。
    uint64_t value;
    while (read(fd_, &value, sizeof(value)) < 0) {
        if (errno == EAGAIN) break;
        if (errno != EINTR) throw std::system_error(errno, std::generic_category(), "Read eventfd");
    }
    // 清空唤醒计数后再复位停止标志。
    requested_ = false;
}
