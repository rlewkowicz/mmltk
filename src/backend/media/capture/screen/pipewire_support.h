#pragma once
// SPA includes C standard headers inside C linkage; establish their C++ declarations first.
#include <cstdlib>
#include <pipewire/pipewire.h>
#include <spa/param/buffers.h>
#include <spa/pod/builder.h>
#include <utility>

namespace mmltk::backend::media::capture::detail {
/// Release registry, core and context in order after callbacks and dependent proxies have retired,
/// clearing each pointer.
inline void disconnect_pipewire(pw_registry*& registry, pw_core*& core, pw_context*& context) {
  if (registry)
    pw_proxy_destroy(reinterpret_cast<pw_proxy*>(std::exchange(registry, nullptr)));
  if (core)
    pw_core_disconnect(std::exchange(core, nullptr));
  if (context)
    pw_context_destroy(std::exchange(context, nullptr));
}

/// Append a typed metadata request with a byte size to the supplied SPA builder.
inline const spa_pod* metadata_parameter(spa_pod_builder& builder, unsigned type, int size) {
  return static_cast<const spa_pod*>(spa_pod_builder_add_object(
      &builder, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(type),
      SPA_PARAM_META_size, SPA_POD_Int(size)));
}
}  // namespace mmltk::backend::media::capture::detail
