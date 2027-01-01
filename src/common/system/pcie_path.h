#pragma once
#include <algorithm>
#include <array>
#include <utility>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace mmltk::common::system {
/// Negotiated width, signaling rate and estimated capacity of one PCIe link.
struct PcieHop final {
  /// PCI domain, bus, device and function identifying the sampled node.
  std::string pci;
  /// PCIe generation inferred from the negotiated per-lane rate.
  unsigned generation{};
  /// Number of active lanes in the negotiated link.
  unsigned width{};
  /// Signaling rate per lane in billions of transfers per second.
  double rate_gt{};
  /// One-way link capacity in bytes per second after line encoding, before protocol overhead.
  double bytes_per_second{};
  /// Compare the node identity and every negotiated and derived link property.
  bool operator==(const PcieHop&) const = default;
};

/// Ordered endpoint-to-endpoint link snapshot and its limiting transfer rate.
struct PciePath final {
  /// Links traversed from source to destination, excluding their shared upstream branch.
  std::vector<PcieHop> hops;
  /// Lowest estimated link capacity in bytes per second, initially unbounded.
  double bottleneck = std::numeric_limits<double>::infinity();

  /// Return a transfer target of 90 percent of the bottleneck in bytes per second.
  [[nodiscard]] double target() const noexcept { return bottleneck * 0.90; }

  /// Require identical hop order, link properties and bottleneck rate.
  bool operator==(const PciePath&) const = default;
};

/// Trace distinct full PCI addresses through sysfs, rejecting malformed endpoints and branches
/// without independent paths. Exclude the common parent above the junction.
[[nodiscard]] inline std::vector<std::filesystem::path> pcie_route(std::string_view from,
                                                                   std::string_view to) {
  /// Resolve canonical device paths when walking the PCI hierarchy.
  namespace fs = std::filesystem;
  const auto bdf = [](std::string_view value) {
    if (value.size() != 12 || value[4] != ':' || value[7] != ':' || value[10] != '.')
      return false;
    for (const auto token :
         {value.substr(0, 4), value.substr(5, 2), value.substr(8, 2), value.substr(11)}) {
      unsigned number{};
      const auto end = token.data() + token.size();
      const auto parsed = std::from_chars(token.data(), end, number, 16);
      if (parsed.ec != std::errc{} || parsed.ptr != end)
        return false;
    }
    return true;
  };
  if (from == to || !bdf(from) || !bdf(to))
    throw std::invalid_argument("two distinct PCI BDF addresses required");
  const auto branch = [&](std::string_view pci) {
    std::vector<fs::path> nodes;
    auto node = fs::canonical(fs::path("/sys/bus/pci/devices") / pci);
    while (bdf(node.filename().string())) {
      nodes.push_back(node);
      node = node.parent_path();
    }
    if (nodes.empty() || !node.filename().string().starts_with("pci"))
      throw std::runtime_error("unsupported PCI topology");
    return nodes;
  };
  auto first = branch(from), last = branch(to);
  while (!first.empty() && !last.empty() && first.back() == last.back()) {
    first.pop_back();
    last.pop_back();
  }
  if (first.empty() || last.empty())
    throw std::runtime_error("PCI endpoints do not have independent paths");
  first.insert(first.end(), last.rbegin(), last.rend());
  return first;
}

/// Derive generation and encoded bandwidth for a negotiated Gen1 through Gen5 link, throwing on
/// unsupported rates or lane counts.
[[nodiscard]] inline PcieHop negotiated_pcie_hop(std::string pci, unsigned width, double rate_gt) {
  constexpr std::array rates{2.5, 5.0, 8.0, 16.0, 32.0};
  const auto entry = std::ranges::find(rates, rate_gt);
  if (entry == rates.end() || (width != 1 && width != 2 && width != 4 && width != 8 &&
                               width != 12 && width != 16 && width != 32))
    throw std::runtime_error("unqualified negotiated PCIe link at " + pci);
  const auto generation = 1U + static_cast<unsigned>(entry - rates.begin());
  const double encoding = generation <= 2 ? 8.0 / 10.0 : 128.0 / 130.0;
  return {std::move(pci), generation, width, rate_gt, rate_gt * 1e9 * encoding * width / 8.0};
}

/// Read each hop's current speed and width from sysfs or throw. Actual traffic must be measured
/// separately.
[[nodiscard]] inline PciePath negotiated_pcie_path(std::string_view from, std::string_view to) {
  PciePath result;
  for (const auto& path : pcie_route(from, to)) {
    PcieHop hop{path.filename().string()};
    std::string unit;
    if (!(std::ifstream(path / "current_link_speed") >> hop.rate_gt >> unit) || unit != "GT/s" ||
        !(std::ifstream(path / "current_link_width") >> hop.width))
      throw std::runtime_error("missing negotiated PCIe link at " + hop.pci);
    hop = negotiated_pcie_hop(std::move(hop.pci), hop.width, hop.rate_gt);
    result.bottleneck = std::min(result.bottleneck, hop.bytes_per_second);
    result.hops.push_back(std::move(hop));
  }
  return result;
}
}  // namespace mmltk::common::system
