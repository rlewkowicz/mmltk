#pragma once
#include <nlohmann/json.hpp>
#include <string_view>
#include "cbor_wire.h"

namespace mmltk::frameworks::serialization {
/// Parse one JSON document, counting each container, object key and scalar as an item.
/// The depth limit is capped at the wire maximum. JSON parser exceptions propagate.
/// @throws std::runtime_error for a duplicate key in one object or an exceeded byte,
/// depth or item limit.
[[nodiscard]] nlohmann::json parse_bounded_json(std::string_view text, wire::Limits limits);

/// Decode one bounded CBOR value from two consecutive borrowed byte ranges.
/// @return An owned JSON tree with CBOR byte strings represented as binary nodes.
/// @throws std::runtime_error with the byte offset, error code and path on decode failure.
[[nodiscard]] nlohmann::json json_from_cbor(wire::ByteSegments bytes, wire::Limits limits);

/// Parse bounded JSON and encode its dynamic value into a new CBOR buffer.
/// The same limits apply separately to parsing and encoding. Parse errors propagate.
/// @throws std::runtime_error if the parsed document violates native wire constraints.
[[nodiscard]] wire::ByteBuffer json_to_cbor(std::string_view text, wire::Limits limits);
}  // namespace mmltk::frameworks::serialization
