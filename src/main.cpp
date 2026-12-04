#include <algorithm>
#include <charconv>
#include <cstdio>
#include <exception>
#include <string_view>
#include <thread>

#include "net/server.hpp"

int main(int argc, char** argv) {
  unsigned port = 8080, threads = std::max(1u, std::thread::hardware_concurrency());
  for (int i = 1; i < argc; ++i) {
    std::string_view flag = argv[i];
    unsigned value = 0;
    if ((flag == "--port" || flag == "--threads") && ++i < argc) {
      std::string_view arg = argv[i];
      auto [end, ec] = std::from_chars(arg.data(), arg.data() + arg.size(), value);
      if (ec == std::errc{} && end == arg.data() + arg.size() && value && value <= 65535) {
        (flag == "--port" ? port : threads) = value;
        continue;
      }
    }
    std::fprintf(stderr, "usage: %s --port <1-65535> --threads <1-65535>\n", argv[0]);
    return 1;
  }
  try {
    serve(port, threads);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "server: %s\n", e.what());
    return 1;
  }
}
