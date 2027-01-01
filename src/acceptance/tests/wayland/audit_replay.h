#pragma once
#include <array>
#include <concepts>
#include <meta>
#include <type_traits>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <stdexcept>
#include <vector>
#include <utility>
#include <unistd.h>
#include <nlohmann/json.hpp>

namespace mmltk::acceptance::wayland {
// An index into a temporary replay file. Each bucket holds the offset of its
// latest entry. Collisions compare the complete key, including 64-bit identities
// which cannot be represented exactly as JSON floating-point numbers.
class AuditReplay final {
public:
  using Key = std::array<std::uint64_t, 3>;

  AuditReplay() : file_(std::tmpfile()) {
    if (!file_ || ::ftruncate(::fileno(file_.get()), bucket_count * sizeof(std::uint64_t)) != 0)
      throw std::runtime_error("cannot create acceptance replay index");
  }

  void write(Key key, const nlohmann::json& value) {
    const auto bucket = bucket_offset(key);
    Header header{key, read_at<std::uint64_t>(bucket), 0};
    const auto bytes = value.dump();
    header.size = bytes.size();
    if (std::fseek(file_.get(), 0, SEEK_END) != 0)
      fail();
    const auto offset = std::ftell(file_.get());
    if (offset < 0)
      fail();
    write_bytes(&header, sizeof(header));
    write_bytes(bytes.data(), bytes.size());
    seek(bucket);
    const auto head = static_cast<std::uint64_t>(offset);
    write_bytes(&head, sizeof(head));
  }

  [[nodiscard]] std::optional<nlohmann::json> read(Key key) const {
    auto offset = read_at<std::uint64_t>(bucket_offset(key));
    while (offset) {
      const auto entry = read_at<Header>(offset);
      if (entry.key == key) {
        std::vector<std::uint8_t> bytes(entry.size);
        if (std::fread(bytes.data(), 1, bytes.size(), file_.get()) != bytes.size())
          fail();
        return std::optional<nlohmann::json>{std::in_place, nlohmann::json::parse(bytes)};
      }
      offset = entry.previous;
    }
    return {};
  }

private:
  static constexpr std::size_t bucket_count = 65536;

  struct Header {
    Key key;
    std::uint64_t previous, size;
  };

  [[noreturn]] static void fail() {
    throw std::runtime_error("acceptance evidence replay I/O failed");
  }

  static std::size_t bucket_offset(Key key) {
    const auto hash = (key[0] * 0x9e3779b97f4a7c15ULL) ^
                      std::rotl(key[1] * 0xbf58476d1ce4e5b9ULL, 23) ^
                      (key[2] * 0x94d049bb133111ebULL);
    return ((hash ^ (hash >> 32)) % bucket_count) * sizeof(std::uint64_t);
  }

  void seek(std::uint64_t offset) const {
    if (::fseeko(file_.get(), static_cast<off_t>(offset), SEEK_SET) != 0)
      fail();
  }

  template <class T>
  T read_at(std::uint64_t offset) const {
    seek(offset);
    T value;
    if (std::fread(&value, sizeof(value), 1, file_.get()) != 1)
      fail();
    return value;
  }

  void write_bytes(const void* data, std::size_t size) {
    if (std::fwrite(data, 1, size, file_.get()) != size)
      fail();
  }

  std::unique_ptr<std::FILE, decltype([](std::FILE* file) noexcept { std::fclose(file); })> file_;
};
// Replay includes maps with composite keys and nested optional records.
// Opt in only the archived values, never their owning audit or file.
template <class T>
concept ReplayRecord = std::same_as<typename T::ReplayStorage, AuditReplay>;

template <ReplayRecord Record, class Visitor>
void visit_replay_fields(Record& record, Visitor&& visit) {
  using T = std::remove_cv_t<Record>;
  template for (constexpr auto member :
                std::define_static_array(std::meta::nonstatic_data_members_of(
                    ^^T, std::meta::access_context::current()))) {
    visit(std::define_static_string(std::meta::identifier_of(member)), record.[:member:]);
  }
}

template <class Field>
void write_replay_field(nlohmann::json& json, const Field& value) {
  json = value;
}

template <class Field>
void read_replay_field(const nlohmann::json& json, Field& value) {
  json.get_to(value);
}

template <ReplayRecord T>
void to_json(nlohmann::json& json, const T& record) {
  visit_replay_fields(
      record, [&](const char* key, const auto& value) { write_replay_field(json[key], value); });
}

template <ReplayRecord T>
void from_json(const nlohmann::json& json, T& record) {
  visit_replay_fields(
      record, [&](const char* key, auto& value) { read_replay_field(json.at(key), value); });
}
}  // namespace mmltk::acceptance::wayland
