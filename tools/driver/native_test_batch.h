#pragma once
#include <array>
#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// Share command dispatch, build support and process ownership across standalone tools.
namespace mmltk::tools {
/// Derive matching execution jobs and receipt expectations on host and container.
class NativeTestBatch {
public:
  /// Keep each selection or command argument as a separate string.
  using Arguments = std::vector<std::string>;
  /// Map executable names to verified completion statuses.
  using Outcomes = std::map<std::string, int>;
  /// Identify tensor worker limits shared by parallel test launches.
  static constexpr std::array tensor_threads{"OMP_NUM_THREADS", "MKL_NUM_THREADS"};
  /// Validate distinct executables and a positive worker limit, respecting external selection.
  NativeTestBatch(Arguments names, Arguments arguments, std::size_t limit,
                  bool external_selection = false);
  /// Return a supported Wayland batch with at most four workers or no selection.
  static std::optional<NativeTestBatch> headless(const Arguments& arguments, std::size_t limit);

  /// Report the concurrency limit after capping it by job count.
  std::size_t workers() const { return workers_; }

  /// Indicate whether any selected program needs dataset access.
  bool uses_dataset() const { return uses_dataset_; }

  /// Pair a host receipt path with its corresponding container invocation.
  struct Launch {
    /// Borrow the originating batch through result verification.
    const NativeTestBatch& batch;
    /// Locate the ordered receipt in the host checkout.
    std::string report;
    /// Carry the command using paths visible inside the workspace.
    Arguments command;
  };

  /// Prepare a host receipt path and container command borrowing this batch until results are
  /// verified.
  Launch launch(const std::string& directory, const std::string& repo,
                const std::string& owner_tag) const&;
  /// Reject temporary batches whose returned launch would dangle.
  Launch launch(const std::string&, const std::string&, const std::string&) const&& = delete;
  /// Encode the worker limit, selection strategy and test arguments for execution.
  Arguments command(const std::string& directory, const std::string& report,
                    std::string_view driver = {}) const;
  /// Validate published rows against job logs before returning the first failure.
  int read_results(const std::filesystem::path& report, Outcomes& outcomes) const;
  /// Decode a native batch request and execute its validated job selection.
  static int entry(int argc, char** argv);

private:
  /// Allow internal construction of a specialized Wayland batch.
  NativeTestBatch() = default;

  /// Describe one independently scheduled executable, shard or workflow group.
  struct Job {
    /// Index the executable in the batch’s retained name list.
    std::size_t program;
    /// Select a zero-based shard or use minus one for whole-program execution.
    int shard;
    /// Schedule lower values earlier when worker slots are scarce.
    int priority;
    /// Mark jobs that require the dataset environment.
    bool dataset;
    /// Distinguish job logs and completion rows across repeated executable launches.
    std::string key;
    /// Limit this launch to designated test cases.
    Arguments filters{};
    /// Restrict Wayland execution to the selected scenario group.
    std::string workflows{};
  };
  struct Receipt;
  /// Reconstruct ordered outcomes from the completion evidence in the log directory.
  Receipt aggregate(const std::filesystem::path& logs) const;
  /// Schedule jobs under the worker limit and publish an ordered receipt.
  int run(const std::filesystem::path& directory, const std::filesystem::path& report) const;
  /// Retain selected program names in the caller’s order.
  Arguments names_;
  /// Preserve shared arguments for reconstruction inside the container.
  Arguments arguments_;
  /// Hold the expanded launch plan including any automatic shards.
  std::vector<Job> jobs_;
  /// Bound simultaneous test processes after applying selection limits.
  std::size_t workers_;
  /// Cache whether dataset grants are required anywhere in this batch.
  bool uses_dataset_ = false;
  /// Select specialized Wayland job construction and execution.
  bool headless_ = false;
};
}  // namespace mmltk::tools
