#include "gpu_dma_host.hpp"
#include "common/io/file_digest.h"
#include "test_support/filesystem_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <catch2/internal/catch_test_failure_exception.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>
#include <pybind11/embed.h>
#include <cstdlib>
#include <optional>
#include <stdexcept>

namespace dma_fixture {
using namespace py::literals;
using mmltk::testsupport::read_text_file;

fs::path checkout() {
  const auto* root = std::getenv("MMLTK_REPO_ROOT");
  if (!root || !*root)
    throw std::runtime_error("GPU DMA inventory requires the checkout mount");
  return root;
}

fs::path package() {
  return checkout() / "platform/gpu-dma";
}

namespace {
class DmaInterpreter final : public Catch::EventListenerBase {
  inline static std::optional<py::scoped_interpreter> interpreter_;

public:
  using EventListenerBase::EventListenerBase;

  // Native extensions such as _ctypes retain process state across Py_Finalize.
  // Finalize once at session exit, before the pybind11 registries are destroyed.
  static void EnsureStarted() {
    if (interpreter_)
      return;
    PyConfig config;
    PyConfig_InitIsolatedConfig(&config);
    config.write_bytecode = 0;
    config.site_import = 0;
    interpreter_.emplace(&config, 0, nullptr, false);
  }

  ~DmaInterpreter() override { interpreter_.reset(); }
};
CATCH_REGISTER_LISTENER(DmaInterpreter)
}  // namespace

void isolated(void (*scenario)(const fs::path&)) {
  const mmltk::testsupport::ScopedTempDir root("dma-host");
  DmaInterpreter::EnsureStarted();
  py::object output;
  auto report_output = [&](bool already_reported) noexcept {
    try {
      if (!output)
        return;
      const auto captured = output.attr("getvalue")().cast<std::string>();
      if (captured.empty())
        return;
      // REQUIRE has already reported its failure. Other exceptions are
      // reported by Catch after the test unwinds, so attach owned text there.
      if (already_reported) {
        WARN(captured);
      } else {
        UNSCOPED_INFO(captured);
      }
    } catch (...) {
      // A closed stream or a formatting error must not replace the failure.
    }
  };
  try {
    const auto sys = py::module_::import("sys");
    output = py::module_::import("io").attr("StringIO")();
    const ScopedAttribute out(sys, "stdout", output), err(sys, "stderr", output);
    // All command boundaries must be supplied by the scenario.
    const ScopedAttribute popen(py::module_::import("subprocess"), "Popen",
                                py::cpp_function([](py::args, py::kwargs) {
                                  throw py::value_error("unexpected host subprocess");
                                }));
    const ScopedAttribute sync(py::module_::import("os"), "sync", py::cpp_function([] {}));
    scenario(fs::canonical(root.path()));
  } catch (const Catch::TestFailureException&) {
    report_output(true);
    throw;
  } catch (const py::error_already_set& error) {
    // Keep fixture tracebacks out of the next scenario.
    const std::runtime_error failure(error.what());
    report_output(false);
    throw failure;
  } catch (...) {
    report_output(false);
    throw;
  }
}

namespace {
py::object source_loader(const fs::path& file) {
  return py::module_::import("importlib.machinery")
      .attr("SourceFileLoader")("dma_fixture", file.string());
}
}  // namespace

py::dict host(const fs::path& root, std::initializer_list<const char*> components) {
  const auto module = py::module_::import("types").attr("ModuleType")("dma_fixture");
  py::dict globals = module.attr("__dict__");
  const py::cpp_function path([root](const fs::path& name) {
    if (!name.is_absolute())
      return name;
    const auto relative = name.lexically_normal().lexically_relative(root);
    if (relative.empty())
      throw py::value_error("ambiguous host path");
    return *relative.begin() == ".." ? root / name.lexically_normal().relative_path() : name;
  });
  for (const auto* component : components) {
    const auto file = package() / component;
    globals["__file__"] = file.string();
    source_loader(file).attr("exec_module")(module);
    // verify binds its default procfs and sysfs paths at definition time.
    // install imports pathlib.Path again, so restore custody after every load.
    globals["Path"] = path;
  }
  const auto boot = root / "boot", bls = boot / "loader/entries";
  globals.attr("update")("BASE"_a = root, "LIVE"_a = root / "run",
                         "ARMING"_a = root / "arming.json", "CHECKING"_a = root / "checking.json",
                         "IDENTITY"_a = std::string(64, 'a'), "UBUNTU"_a = false,
                         "MAINTENANCE"_a = root / "maintenance", "PREFIX"_a = root / "package",
                         "BOOT_ROOT"_a = boot, "MACHINE_ID"_a = root / "machine-id", "BLS"_a = bls,
                         "TRIAL_ENTRY"_a = bls / "mmltk-dma.conf");
  return globals;
}

py::dict kernel_reuse() {
  const auto file = package() / "build-package";
  const auto code = source_loader(file).attr("get_code")("dma_fixture");
  py::dict globals("Path"_a = py::module_::import("pathlib").attr("Path"));
  for (const auto* name : {"hashlib", "json", "shutil"})
    globals[name] = py::module_::import(name);
  const auto types = py::module_::import("types");
  // The builder has unconditional top-level work. Bind only its three
  // closure-free functions, never execute the module code object.
  std::string recipe_end;
  for (const auto constant : code.attr("co_consts")) {
    if (py::isinstance<py::str>(constant) && text(constant).contains("depmod"))
      recipe_end = text(constant);
    if (!py::isinstance(constant, types.attr("CodeType")))
      continue;
    const auto name = text(constant.attr("co_name"));
    if (name == "digest" || name == "require" || name == "reuse_kernel")
      globals[py::str(name)] = types.attr("FunctionType")(constant, globals);
  }
  const auto source = read_text_file(file);
  REQUIRE_FALSE(recipe_end.empty());
  const auto end = source.find(recipe_end);
  REQUIRE(end != std::string::npos);
  globals["kernel_recipe"] = mmltk::common::io::sha256_text_hex(
      std::string_view(source).substr(0, end + recipe_end.size()));
  return globals;
}

std::string text(py::handle value) {
  return py::str(value);
}

std::string dumps(py::handle value) {
  return py::module_::import("json").attr("dumps")(value).cast<std::string>();
}

py::dict load_json(const fs::path& file) {
  return py::module_::import("json").attr("loads")(read_text_file(file));
}

fs::path put(const fs::path& path, std::string_view contents) {
  mmltk::testsupport::write_text_file(path, contents);
  return path;
}

void refuses(std::function_ref<void()> operation, std::string_view reason, PyObject* type) {
  INFO(reason);
  try {
    operation();
  } catch (const py::error_already_set& error) {
    if (type ? !error.matches(type)
             : !(error.matches(PyExc_RuntimeError) || error.matches(PyExc_FileNotFoundError)))
      throw;
    const auto message = text(error.value());
    INFO(message);
    REQUIRE(message.contains(reason));
    return;
  }
  FAIL("unexpected acceptance");
}
}  // namespace dma_fixture
