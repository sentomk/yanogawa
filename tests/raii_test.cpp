#include "util/raii.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

#define CHECK(expr)                                                            \
  do {                                                                         \
    if (!(expr)) {                                                             \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__,  \
                   #expr);                                                     \
      std::abort();                                                            \
    }                                                                          \
  } while (0)

namespace {

#if !defined(_WIN32)
void test_unique_fd() {
  int fds[2] = {-1, -1};
  CHECK(::pipe(fds) == 0);
  int raw_r = fds[0];
  int raw_w = fds[1];

  {
    yanogawa::UniqueFd r(raw_r);
    yanogawa::UniqueFd w(raw_w);
    CHECK(r.valid() && static_cast<bool>(r));
    CHECK(w.valid() && w.get() == raw_w);

    yanogawa::UniqueFd moved(std::move(r));
    CHECK(!r.valid() && r.get() == -1);
    CHECK(moved.get() == raw_r);

    int released = w.release();
    CHECK(released == raw_w);
    CHECK(!w.valid());
    w.reset(released);
    CHECK(w.valid());
  }

  errno = 0;
  CHECK(::fcntl(raw_r, F_GETFD) == -1 && errno == EBADF);
  errno = 0;
  CHECK(::fcntl(raw_w, F_GETFD) == -1 && errno == EBADF);
}

void test_unique_dir() {
  DIR *raw = ::opendir(".");
  CHECK(raw != nullptr);

  yanogawa::UniqueDir d(raw);
  CHECK(d.valid() && d.get() == raw);

  yanogawa::UniqueDir d2;
  d2 = std::move(d);
  CHECK(!d.valid());
  CHECK(d2.valid());

  d2.reset();
  CHECK(!d2.valid());
}
#endif

void test_zeroed_buf() {
  auto empty = yanogawa::ZeroedBuf::alloc(0);
  CHECK(empty.has_value());
  CHECK(empty->empty() && empty->size() == 0 && empty->data() == nullptr);

  auto buf = yanogawa::ZeroedBuf::alloc(32);
  CHECK(buf.has_value());
  CHECK(!buf->empty() && buf->size() == 32);

  for (unsigned char b : buf->bytes()) {
    CHECK(b == 0);
  }
  buf->bytes()[0] = 0xAA;
  buf->bytes()[31] = 0x55;

  yanogawa::ZeroedBuf moved(std::move(*buf));
  CHECK(buf->empty() && buf->data() == nullptr);
  CHECK(moved.size() == 32);
  CHECK(moved.bytes()[0] == 0xAA && moved.bytes()[31] == 0x55);

  moved.reset();
  CHECK(moved.empty() && moved.data() == nullptr);
}

void test_scope_exit() {
  int count = 0;
  {
    auto g = yanogawa::make_scope_exit([&]() { count += 1; });
    (void)g;
  }
  CHECK(count == 1);

  {
    auto g = yanogawa::make_scope_exit([&]() { count += 10; });
    g.dismiss();
  }
  CHECK(count == 1);

  {
    auto g1 = yanogawa::make_scope_exit([&]() { count += 100; });
    auto g2 = std::move(g1);
    (void)g2;
  }
  CHECK(count == 101);
}

} // namespace

int main() {
#if !defined(_WIN32)
  test_unique_fd();
  test_unique_dir();
#endif
  test_zeroed_buf();
  test_scope_exit();
  std::puts("raii C++23 tests ok");
  return 0;
}
