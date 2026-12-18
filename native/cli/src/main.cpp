// tpctl: platform command-line tool. Phase 1 only reports its build and protocol versions.
#include "tp/domain/protocol_compat.hpp"
#include "tp/v1/protocol_version.pb.h"

#include <cstddef>
#include <iostream>
#include <span>
#include <string_view>

namespace {

constexpr int kExitUsage = 2;

void print_version() {
  // Built through the generated message to prove the protobuf link works end to end.
  tp::v1::ProtocolVersion version;
  version.set_major(tp::domain::kProtocolVersion.major);
  version.set_minor(tp::domain::kProtocolVersion.minor);
  std::cout << "tpctl " << TP_PROJECT_VERSION << " protocol " << version.major() << '.'
            << version.minor() << '\n';
}

} // namespace

int main(int argc, char **argv) {
  const std::span<char *> args(argv, static_cast<std::size_t>(argc));
  if (args.size() == 2 && std::string_view(args[1]) == "--version") {
    print_version();
    return 0;
  }
  std::cerr << "usage: tpctl --version\n";
  return kExitUsage;
}
