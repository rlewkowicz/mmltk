#pragma once
#include <pybind11/pybind11.h>
#include <pybind11/stl/filesystem.h>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>

namespace dma_fixture {
namespace py = pybind11;
namespace fs = std::filesystem;

class [[gnu::visibility("hidden")]] ScopedAttribute final {
  py::object owner_;
  const char* name_;
  py::object original_;

public:
  ScopedAttribute(py::object owner, const char* name, py::object value)
      : owner_(std::move(owner)), name_(name), original_(owner_.attr(name)) {
    owner_.attr(name_) = value;
  }

  ~ScopedAttribute() { owner_.attr(name_) = original_; }

  ScopedAttribute(const ScopedAttribute&) = delete;
  ScopedAttribute& operator=(const ScopedAttribute&) = delete;
};

fs::path checkout();
fs::path package();
void isolated(void (*scenario)(const fs::path&));
py::dict host(const fs::path& root, std::initializer_list<const char*> components);
py::dict kernel_reuse();
std::string text(py::handle value);
std::string dumps(py::handle value);
py::dict load_json(const fs::path& file);
fs::path put(const fs::path& path, std::string_view contents);
void refuses(std::function_ref<void()> operation, std::string_view reason = {},
             PyObject* type = nullptr);

template <class... Values>
py::list items(Values&&... values) {
  return py::list(py::make_tuple(std::forward<Values>(values)...));
}

template <class Value>
py::dict field(const std::string& key, Value&& value) {
  py::dict result;
  result[py::str(key)] = std::forward<Value>(value);
  return result;
}
}  // namespace dma_fixture
