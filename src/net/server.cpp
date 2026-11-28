#include "net/server.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "api/router.hpp"

namespace {
using Clock = std::chrono::steady_clock;

int checked(int result, const char* operation) {
  if (result < 0) throw std::system_error(errno, std::generic_category(), operation);
  return result;
}

struct Fd {
  int value = -1;
  explicit Fd(int fd = -1) : value(fd) {}
  Fd(Fd&& fd) noexcept : value(std::exchange(fd.value, -1)) {}
  ~Fd() {
    if (value >= 0) close(value);
  }
};

void nonblocking(int fd) {
  checked(fcntl(fd, F_SETFL, checked(fcntl(fd, F_GETFL), "F_GETFL") | O_NONBLOCK), "F_SETFL");
}

void notify(int fd) {
  char byte = 0;
  while (write(fd, &byte, 1) < 0 && errno == EINTR) {
  }
  // EAGAIN means the pipe already contains a wakeup.
}

struct Wakeup {
  Fd reader, writer;
  Wakeup() {
    int ends[2];
    checked(pipe(ends), "pipe");
    reader.value = ends[0];
    writer.value = ends[1];
    nonblocking(reader.value);
    nonblocking(writer.value);
  }
  void drain() {
    char bytes[256];
    while (read(reader.value, bytes, sizeof(bytes)) > 0) {
    }
  }
};

volatile sig_atomic_t signal_fd = -1;
void stop_signal(int) {
  int saved = errno;
  if (signal_fd >= 0) notify(signal_fd);
  errno = saved;
}

struct Connection {
  explicit Connection(Fd socket) : fd(std::move(socket)) {}
  Fd fd;
  std::string input, output;
  size_t sent = 0;
  bool closing = false;

  // One bounded read per turn. Finish pending writes before reading more.
  short advance(Store& store, bool stopping) {
    if (output.empty()) {
      char data[16384];
      ssize_t n = recv(fd.value, data, sizeof(data), 0);
      if (n == 0) return 0;
      if (n < 0) return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? POLLIN : 0;
      input.append(data, static_cast<size_t>(n));
    }
    size_t consumed = 0;
    for (;;) {
      while (sent < output.size()) {
        ssize_t n = send(fd.value, output.data() + sent, output.size() - sent, 0);
        if (n <= 0) {
          input.erase(0, consumed);
          if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return POLLOUT;
          return 0;
        }
        sent += static_cast<size_t>(n);
      }
      output.clear();
      sent = 0;
      if (closing) return 0;
      if (consumed == input.size()) break;
      auto parsed = http::parse_request(std::string_view(input).substr(consumed));
      if (parsed.status == http::ParseStatus::Incomplete) break;
      consumed += parsed.consumed;
      if (stopping && consumed == input.size()) {
        // A pipelined request may already be in the kernel beyond this read.
        char next;
        ssize_t pending;
        do {
          pending = recv(fd.value, &next, 1, MSG_PEEK);
        } while (pending < 0 && errno == EINTR);
        if (pending <= 0) parsed.request.keep_alive = false;
      }
      auto response = parsed.status == http::ParseStatus::Complete
                          ? api::handle(parsed.request, store)
                          : http::Response{400, R"({"error":"bad request"})", false};
      closing = !response.keep_alive;
      output = http::serialize(response);
    }
    input.erase(0, consumed);
    return POLLIN;
  }
};

using Job = std::unique_ptr<Connection>;

struct Worker {
  Wakeup wake;
  std::mutex mutex;
  std::deque<Job> ready;
};

class Pool {
 public:
  Pool(unsigned count, int stop_fd) : workers_(count) {
    try {
      for (size_t i = 0; i < count; ++i) {
        threads_.emplace_back([this, i, stop_fd] {
          try {
            run(i);
          } catch (...) {
            std::lock_guard lock(error_mutex_);
            if (!error_) error_ = std::current_exception();
            notify(stop_fd);
          }
        });
      }
    } catch (...) {
      stop();
      throw;
    }
  }
  ~Pool() { stop(); }

  void check_workers() {
    std::lock_guard lock(error_mutex_);
    if (error_) std::rethrow_exception(error_);
  }

  void submit(Fd fd) {
    auto job = std::make_unique<Connection>(std::move(fd));
    auto& w = workers_[next_++ % workers_.size()];
    {
      std::lock_guard lock(w.mutex);
      w.ready.push_front(std::move(job));
    }
    notify(w.wake.writer.value);
  }

 private:
  Store store_;
  std::mutex error_mutex_;
  std::exception_ptr error_;
  std::deque<Worker> workers_;
  std::vector<std::thread> threads_;
  size_t next_ = 0;
  std::atomic<bool> stopping_{false};

  void stop() {
    stopping_.store(true);
    for (auto& w : workers_) notify(w.wake.writer.value);
    for (auto& t : threads_) t.join();
  }

  Job take(size_t owner) {
    for (size_t step = 0; step < workers_.size(); ++step) {
      auto& w = workers_[(owner + step) % workers_.size()];
      std::lock_guard lock(w.mutex);
      if (w.ready.empty()) continue;
      if (step == 0) {
        Job job = std::move(w.ready.back());
        w.ready.pop_back();
        return job;
      }
      Job job = std::move(w.ready.front());
      w.ready.pop_front();
      return job;
    }
    return {};
  }

  void run(size_t id) {
    auto& w = workers_[id];
    // Index zero is the wakeup pipe. Only this worker touches its poll set.
    std::vector<pollfd> fds{{w.wake.reader.value, POLLIN, 0}};
    std::vector<Job> waiting(1);
    auto deadline = Clock::time_point::max();
    for (;;) {
      bool stopping = stopping_.load();
      if (stopping && deadline == Clock::time_point::max())
        deadline = Clock::now() + std::chrono::seconds(2);
      if (stopping && Clock::now() >= deadline) return;
      unsigned handled = 0;
      for (; handled < 64; ++handled) {
        auto job = take(id);
        if (!job) break;
        short events = job->advance(store_, stopping);
        if (events) {
          fds.push_back({job->fd.value, events, 0});
          waiting.push_back(std::move(job));
        }
      }
      if (stopping && handled < 64 && fds.size() == 1) return;
      int timeout = handled == 64 ? 0 : -1;
      if (stopping && timeout < 0)
        timeout = std::max(
            0, static_cast<int>(
                   std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now())
                       .count()));
      int n = poll(fds.data(), fds.size(), timeout);
      if (n < 0 && errno == EINTR) continue;
      checked(n, "worker poll");
      if (fds[0].revents) {
        w.wake.drain();
        --n;
      }
      if (!n) continue;
      {
        std::lock_guard lock(w.mutex);
        for (size_t i = fds.size() - 1; i > 0; --i) {
          if (!fds[i].revents) continue;
          w.ready.push_front(std::move(waiting[i]));
          if (i + 1 != fds.size()) {
            waiting[i] = std::move(waiting.back());
            fds[i] = fds.back();
          }
          waiting.pop_back();
          fds.pop_back();
        }
      }
      if (n > 1 && workers_.size() > 1)
        notify(workers_[(id + 1) % workers_.size()].wake.writer.value);
    }
  }
};
}  // namespace

void serve(unsigned port, unsigned threads) {
  Wakeup signals;
  signal_fd = signals.writer.value;
  struct sigaction action{};
  sigemptyset(&action.sa_mask);
  action.sa_handler = stop_signal;
  checked(sigaction(SIGTERM, &action, nullptr), "SIGTERM");
  checked(sigaction(SIGINT, &action, nullptr), "SIGINT");
  action.sa_handler = SIG_IGN;
  checked(sigaction(SIGPIPE, &action, nullptr), "SIGPIPE");

  Pool pool(threads, signals.writer.value);
  Fd listener(checked(socket(AF_INET, SOCK_STREAM, 0), "socket"));
  int yes = 1;
  checked(setsockopt(listener.value, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)), "SO_REUSEADDR");
  nonblocking(listener.value);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_ANY);
  address.sin_port = htons(port);
  checked(bind(listener.value, reinterpret_cast<sockaddr*>(&address), sizeof(address)), "bind");
  checked(listen(listener.value, SOMAXCONN), "listen");
  pollfd fds[]{{signals.reader.value, POLLIN, 0}, {listener.value, POLLIN, 0}};
  for (;;) {
    int n = poll(fds, 2, -1);
    if (n < 0 && errno == EINTR) continue;
    checked(n, "accept poll");
    if (fds[0].revents) {
      pool.check_workers();
      break;
    }
    for (int i = 0; i < 64; ++i) {
      Fd client(accept(listener.value, nullptr, nullptr));
      if (client.value < 0) {
        if (errno == EINTR || errno == ECONNABORTED) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {
          poll(fds, 1, 50);  // Back off without delaying a shutdown signal.
          break;
        }
        checked(-1, "accept");
      }
      nonblocking(client.value);
      setsockopt(client.value, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
      pool.submit(std::move(client));
    }
  }
}
