#pragma once

namespace mmltk::backend::models::rfdetr::precision {
/// Appends a metadata key before invoking the value encoder, leaving the new entry present if
/// encoding throws.
template <class Message, class Encode>
  requires requires(Message& message, const char* key, const Encode& encode) {
    message.add_metadata_props()->set_key(key);
    message.add_metadata_props()->set_value(encode());
  }
void append_onnx_metadata(Message& message, const char* key, const Encode& encode) {
  auto* entry = message.add_metadata_props();
  entry->set_key(key);
  entry->set_value(encode());
}
}  // namespace mmltk::backend::models::rfdetr::precision
