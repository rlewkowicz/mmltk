// The vendor validator may terminate the process if cleanup is unsafe.
// This process owns no application source pools, streams or imported leases.
#include <charconv>
#include <cstdio>
#include <string_view>
#include <cstddef>
#include <dlfcn.h>
#include <filesystem>
extern "C" int ncclMmltkPublicationCheck(int, int, int, char*, std::size_t);
int main(int argc, char** argv) {
 auto parse = [](std::string_view value, int& number) {
  auto last = value.data() + value.size();
  const auto parsed = std::from_chars(value.data(), last, number);
  return parsed.ec == std::errc{} && parsed.ptr == last && number >= 0;
 };
 int source{}, destination{}, transfer{};
 if (argc != 4 || !parse(argv[1], source) || !parse(argv[2], destination) || !parse(argv[3], transfer) || transfer > 1 || source == destination) {
  std::fputs("invalid publication coordinates\n", stderr);
  return 2;
 }
 Dl_info loaded{};
 std::error_code error;
 if (!dladdr(reinterpret_cast<void*>(&ncclMmltkPublicationCheck), &loaded) || !loaded.dli_fname || std::filesystem::canonical(loaded.dli_fname, error) != MMLTK_SELECTED_NCCL || error) {
  std::fputs("unexpected publication library\n", stderr);
  return 3;
 }
 char reason[512]{};
 const int status = ncclMmltkPublicationCheck(source, destination, transfer, reason, sizeof(reason));
 if (status) std::fprintf(stderr, "publication CHECK failed (%d) %.511s\n", status, reason);
 return status ? 1 : 0;
}
