#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>

int main(int argc, char** argv) {
  if (argc < 2)
    return 2;
  std::ofstream capture(argv[1]);
  capture << nlohmann::json(nlohmann::json::array_t(argv + 2, argv + argc));
  capture.close();
  if (!capture) {
    std::cerr << "Vast fixture could not record arguments\n";
    return 1;
  }
  std::cout << R"({"success":true,"ask_id":17,"new_contract":23})" << '\n';
}
