#ifndef YANOGAWA_UTIL_RAII_HPP
#define YANOGAWA_UTIL_RAII_HPP

#include <cstddef>
#include <expected>
#include <new>
#include <span>
#include <type_traits>
#include <utility>

#include <mbedtls/platform_util.h>

#if !defined(_WIN32)
#include <dirent.h>
#include <unistd.h>
#endif

namespace yanogawa {

#if !defined(_WIN32)
class UniqueFd {
public:
  UniqueFd() noexcept = default;
  explicit UniqueFd(int fd) noexcept : fd_(fd) {}

  ~UniqueFd() noexcept { reset(); }

  UniqueFd(const UniqueFd &) = delete;
  UniqueFd &operator=(const UniqueFd &) = delete;

  UniqueFd(UniqueFd &&other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
  UniqueFd &operator=(UniqueFd &&other) noexcept {
    if (this != &other) {
      reset(other.release());
    }
    return *this;
  }

  int get() const noexcept { return fd_; }
  bool valid() const noexcept { return fd_ >= 0; }
  explicit operator bool() const noexcept { return valid(); }

  int release() noexcept { return std::exchange(fd_, -1); }

  void reset(int fd = -1) noexcept {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    fd_ = fd;
  }

private:
  int fd_ = -1;
};

class UniqueDir {
public:
  UniqueDir() noexcept = default;
  explicit UniqueDir(DIR *dir) noexcept : dir_(dir) {}

  ~UniqueDir() noexcept { reset(); }

  UniqueDir(const UniqueDir &) = delete;
  UniqueDir &operator=(const UniqueDir &) = delete;

  UniqueDir(UniqueDir &&other) noexcept
      : dir_(std::exchange(other.dir_, nullptr)) {}
  UniqueDir &operator=(UniqueDir &&other) noexcept {
    if (this != &other) {
      reset(other.release());
    }
    return *this;
  }

  DIR *get() const noexcept { return dir_; }
  bool valid() const noexcept { return dir_ != nullptr; }
  explicit operator bool() const noexcept { return valid(); }

  DIR *release() noexcept { return std::exchange(dir_, nullptr); }

  void reset(DIR *dir = nullptr) noexcept {
    if (dir_ != nullptr) {
      ::closedir(dir_);
    }
    dir_ = dir;
  }

private:
  DIR *dir_ = nullptr;
};
#endif

class ZeroedBuf {
public:
  ZeroedBuf() noexcept = default;

  ~ZeroedBuf() noexcept { reset(); }

  ZeroedBuf(const ZeroedBuf &) = delete;
  ZeroedBuf &operator=(const ZeroedBuf &) = delete;

  ZeroedBuf(ZeroedBuf &&other) noexcept
      : data_(std::exchange(other.data_, nullptr)),
        size_(std::exchange(other.size_, 0)) {}

  ZeroedBuf &operator=(ZeroedBuf &&other) noexcept {
    if (this != &other) {
      reset();
      data_ = std::exchange(other.data_, nullptr);
      size_ = std::exchange(other.size_, 0);
    }
    return *this;
  }

  static std::expected<ZeroedBuf, const char *> alloc(std::size_t n) noexcept {
    ZeroedBuf buf;
    if (n == 0) {
      return buf;
    }
    auto *p = new (std::nothrow) unsigned char[n]();
    if (p == nullptr) {
      return std::unexpected("out of memory");
    }
    buf.data_ = p;
    buf.size_ = n;
    return buf;
  }

  unsigned char *data() noexcept { return data_; }
  const unsigned char *data() const noexcept { return data_; }
  std::size_t size() const noexcept { return size_; }
  bool empty() const noexcept { return size_ == 0; }

  std::span<unsigned char> bytes() noexcept { return {data_, size_}; }
  std::span<const unsigned char> bytes() const noexcept {
    return {data_, size_};
  }

  void reset() noexcept {
    if (data_ != nullptr) {
      if (size_ > 0) {
        mbedtls_platform_zeroize(data_, size_);
      }
      delete[] data_;
      data_ = nullptr;
      size_ = 0;
    }
  }

private:
  unsigned char *data_ = nullptr;
  std::size_t size_ = 0;
};

template <typename F> class ScopeExit {
public:
  explicit ScopeExit(F &&fn) noexcept(std::is_nothrow_move_constructible_v<F>)
      : fn_(std::move(fn)), active_(true) {}

  ScopeExit(const ScopeExit &) = delete;
  ScopeExit &operator=(const ScopeExit &) = delete;

  ScopeExit(ScopeExit &&other) noexcept(std::is_nothrow_move_constructible_v<F>)
      : fn_(std::move(other.fn_)),
        active_(std::exchange(other.active_, false)) {}

  ~ScopeExit() noexcept {
    if (active_) {
      fn_();
    }
  }
  void dismiss() noexcept { active_ = false; }

private:
  F fn_;
  bool active_;
};

template <typename F>
[[nodiscard]] auto make_scope_exit(F &&fn) noexcept(
    std::is_nothrow_constructible_v<std::decay_t<F>, F>) {
  return ScopeExit<std::decay_t<F>>(std::forward<F>(fn));
}

} // namespace yanogawa

#endif // YANOGAWA_UTIL_RAII_HPP
