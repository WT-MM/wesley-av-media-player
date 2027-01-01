// Preloaded into a test (DYLD_INSERT_LIBRARIES): writes every host that is
// looked up to $WAM_TEST_LOOKUPS, and has a name server that does not answer
// for those ending in ".invalid".
#include <cstdlib>
#include <fstream>
#include <netdb.h>
#include <string>
#include <unistd.h>

namespace {

int slowLookup(const char *host, const char *service, const addrinfo *hints, addrinfo **result) {
  const std::string name = host ? host : "";
  if (const char *log = std::getenv("WAM_TEST_LOOKUPS"); log && !name.empty())
    std::ofstream(log, std::ios::app) << name + "\n";
  if (name.ends_with(".invalid")) {
    sleep(20);
    return EAI_AGAIN;
  }
  return getaddrinfo(host, service, hints, result);
}

__attribute__((used, section("__DATA,__interpose"))) const struct {
  decltype(&getaddrinfo) replacement, original;
} interposed{slowLookup, getaddrinfo};

} // namespace
