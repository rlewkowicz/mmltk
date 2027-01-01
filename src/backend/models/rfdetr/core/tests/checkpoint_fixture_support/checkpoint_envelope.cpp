#include <pybind11/embed.h>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include "checkpoint_envelope.h"

namespace {
namespace py = pybind11;
using mmltk::backend::models::rfdetr::testsupport::CheckpointEnvelope;
using namespace pybind11::literals;

// Preserve Python's ordered state and tensor aliases when round-tripping real archives.
py::object rewrap(py::dict checkpoint, CheckpointEnvelope envelope, py::object metadata) {
  const py::dict model = checkpoint["model"];
  auto arguments = checkpoint.attr("get")("args", py::dict());
  arguments.attr("update")(metadata);
  switch (envelope) {
    case CheckpointEnvelope::Legacy:
      checkpoint["args"] = arguments;
      return checkpoint;
    case CheckpointEnvelope::Raw:
      return model;
    case CheckpointEnvelope::RawStateDict:
      return py::dict("state_dict"_a = model, "args"_a = arguments);
    case CheckpointEnvelope::Lightning:
    case CheckpointEnvelope::CompiledLightning:
    case CheckpointEnvelope::Collision: {
      py::dict state;
      const auto prefix =
          envelope == CheckpointEnvelope::CompiledLightning ? "model._orig_mod." : "model.";
      for (auto [key, tensor] : model)
        state[py::str(prefix + key.cast<std::string>())] = tensor;
      const auto torch = py::module_::import("torch");
      state["model._kp_active_mask"] = torch.attr("zeros")(0, 0, "dtype"_a = torch.attr("bool"));
      if (envelope == CheckpointEnvelope::Collision) {
        if (model.empty())
          throw std::invalid_argument("cannot create a collision without weights");
        auto [key, tensor] = *model.begin();
        state[py::str("model._orig_mod." + key.cast<std::string>())] = tensor;
      }
      py::dict result("state_dict"_a = state, "hyper_parameters"_a = arguments);
      if (checkpoint.contains("class_layout"))
        result["class_layout"] = checkpoint["class_layout"];
      return result;
    }
  }
  throw std::invalid_argument("unrecognized checkpoint envelope");
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 5)
    return 2;
  py::scoped_interpreter interpreter(false, 0, nullptr, false);
  try {
    const auto torch = py::module_::import("torch");
    auto checkpoint =
        torch.attr("load")(argv[1], "map_location"_a = "cpu", "weights_only"_a = false);
    auto metadata = py::module_::import("json").attr("loads")(argv[4]);
    torch.attr("save")(
        rewrap(checkpoint, static_cast<CheckpointEnvelope>(std::stoi(argv[3])), metadata), argv[2]);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
