#include "compile_execution.h"
#include "benchmark_json.h"
#include "benchmark_annotations.h"
#include "pch_std.h"
#include "pch_linux.h"

namespace mmltk::backend::data::benchmark_internal {
/// Provides cooperative scheduling during structural scans of mapped input.
using detail::CompileExecution;
/// Classifies the CPU work used to discover annotation ranges.
using mmltk::backend::data::detail::CompileTaskKind;
/// Attaches operating system diagnostics to mapping failures.
using mmltk::common::io::errno_error;
/// Retains a read-only file descriptor while annotation bytes are mapped.
using mmltk::common::io::FileHandle;

[[nodiscard]] bool consume_json_string_token(const char token, bool& in_string,
                                             bool& escaped) noexcept {
  if (!in_string) {
    if (token == '"') {
      in_string = true;
      return true;
    }
    return false;
  }
  if (escaped) {
    escaped = false;
  } else if (token == '\\') {
    escaped = true;
  } else if (token == '"') {
    in_string = false;
  }
  return true;
}

PaddedMappedFile::PaddedMappedFile(const std::filesystem::path& path)
    : file_(FileHandle::open_readonly(path.string())) {
  size_ = file_.size();
  if (size_ == 0U) {
    throw AnnotationDocumentRejected("benchmark annotation file is empty: " + path.string());
  }
  if (size_ > std::numeric_limits<std::size_t>::max() - simdjson::SIMDJSON_PADDING) {
    throw std::overflow_error("benchmark annotation mapping size overflow");
  }
  capacity_ = size_ + simdjson::SIMDJSON_PADDING;
  void* reservation = ::mmap(nullptr, capacity_, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (reservation == MAP_FAILED) {
    throw errno_error("cannot reserve padded benchmark annotation mapping", path.string());
  }
  data_ = static_cast<const char*>(reservation);
  void* mapped = ::mmap(reservation, size_, PROT_READ, MAP_PRIVATE | MAP_FIXED, file_.get(), 0);
  if (mapped == MAP_FAILED) {
    const int saved_errno = errno;
    (void)::munmap(reservation, capacity_);
    data_ = nullptr;
    errno = saved_errno;
    throw errno_error("cannot map benchmark annotation file", path.string());
  }
}

PaddedMappedFile::~PaddedMappedFile() {
  if (data_ != nullptr) {
    (void)::munmap(const_cast<char*>(data_), capacity_);
  }
}

std::size_t PaddedMappedFile::capacity_from(const std::size_t offset) const {
  if (offset > capacity_) {
    throw std::runtime_error("benchmark annotation mapping offset is out of bounds");
  }
  return capacity_ - offset;
}

[[noreturn]] void reject_json_document(const simdjson::simdjson_error& error) {
  // Only errors that describe source syntax or source values are optional-source
  // rejection. Allocation, parser capacity/setup and API misuse retain their type.
  switch (error.error()) {
    case simdjson::TAPE_ERROR:
    case simdjson::DEPTH_ERROR:
    case simdjson::STRING_ERROR:
    case simdjson::T_ATOM_ERROR:
    case simdjson::F_ATOM_ERROR:
    case simdjson::N_ATOM_ERROR:
    case simdjson::NUMBER_ERROR:
    case simdjson::UTF8_ERROR:
    case simdjson::EMPTY:
    case simdjson::UNESCAPED_CHARS:
    case simdjson::UNCLOSED_STRING:
    case simdjson::INCORRECT_TYPE:
    case simdjson::NUMBER_OUT_OF_RANGE:
    case simdjson::BIGINT_ERROR:
    case simdjson::NO_SUCH_FIELD:
    case simdjson::INCOMPLETE_ARRAY_OR_OBJECT:
    case simdjson::TRAILING_CONTENT:
      throw AnnotationDocumentRejected(error.what());
    default:
      throw;
  }
}

namespace {
/// Discovers offsets for deferred row parsing and checks syntax and depth of ignored strict-mode
/// values.
class JsonStructure final {
  /// Borrows the padded document throughout structural discovery.
  const PaddedMappedFile& input_;
  /// Allows long scans to stop between bounded byte intervals.
  mmltk::common::concurrency::CancellationObservation cancellation_;
  /// Borrows the optional scheduler for cooperative progress.
  CompileExecution* execution_;
  /// Restricts whitespace to the JSON grammar when strict discovery is required.
  bool strict_;
  /// Marks the next byte position for cancellation and scheduler checks.
  std::size_t checkpoint_ = 0;

public:
  /// Tracks the next unread byte in the original mapping.
  std::size_t position = 0;

  /// Binds borrowed input and scan controls with the selected whitespace policy.
  JsonStructure(const PaddedMappedFile& input,
                mmltk::common::concurrency::CancellationObservation cancellation,
                CompileExecution* execution, bool strict)
      : input_(input), cancellation_(cancellation), execution_(execution), strict_(strict) {}

  /// Rejects malformed envelope structure as a source document error.
  [[noreturn]] static void fail() {
    throw AnnotationDocumentRejected("invalid benchmark JSON envelope");
  }

  /// Returns the next byte without advancing or a null sentinel at end of input.
  char peek() const { return position < input_.size() ? input_.data()[position] : '\0'; }

  /// Consumes one required byte and checks cancellation and cooperation at 64 KiB intervals.
  char take() {
    if (position == input_.size())
      fail();
    if (position >= checkpoint_) {
      if (cancellation_.requested())
        throw std::runtime_error("benchmark dataset compilation cancelled");
      if (execution_)
        execution_->cooperate();
      checkpoint_ = position > SIZE_MAX - 65536 ? SIZE_MAX : position + 65536;
    }
    return input_.data()[position++];
  }

  /// Skips whitespace allowed by the active parsing policy.
  void space() {
    while (peek() && (strict_ ? peek() == ' ' || peek() == '\n' || peek() == '\r' || peek() == '\t'
                              : static_cast<unsigned char>(peek()) <= ' '))
      take();
  }

  /// Consumes a required delimiter or rejects the document.
  void expect(char token) {
    if (take() != token)
      fail();
  }

  /// Decodes four required hexadecimal digits from a Unicode escape.
  unsigned hex4() {
    unsigned value = 0;
    for (int i = 0; i < 4; ++i) {
      const auto token = take();
      const auto digit = token >= '0' && token <= '9'   ? token - '0'
                         : token >= 'a' && token <= 'f' ? token - 'a' + 10
                         : token >= 'A' && token <= 'F' ? token - 'A' + 10
                                                        : -1;
      if (digit < 0)
        fail();
      value = value * 16 + static_cast<unsigned>(digit);
    }
    return value;
  }

  /// Validates the full string while retaining only complete ASCII keys within the requested
  /// capture length.
  std::string string(std::size_t capture = 0) {
    expect('"');
    std::string result;
    result.reserve(capture);
    bool retained = true;
    for (;;) {
      unsigned code = static_cast<unsigned char>(take());
      if (code == '"')
        return result;
      if (code < 32)
        fail();
      if (code == '\\') {
        const auto escaped = take();
        switch (escaped) {
          case '"':
          case '\\':
          case '/':
            code = escaped;
            break;
          case 'b':
            code = '\b';
            break;
          case 'f':
            code = '\f';
            break;
          case 'n':
            code = '\n';
            break;
          case 'r':
            code = '\r';
            break;
          case 't':
            code = '\t';
            break;
          case 'u': {
            code = hex4();
            if (code >= 0xd800 && code <= 0xdbff) {
              expect('\\');
              expect('u');
              const auto low = hex4();
              if (low < 0xdc00 || low > 0xdfff)
                fail();
              code = 0x10000 + (code - 0xd800) * 1024 + low - 0xdc00;
            } else if (code >= 0xdc00 && code <= 0xdfff)
              fail();
            break;
          }
          default:
            fail();
        }
      } else if (code >= 128) {
        const auto first = code;
        const unsigned count = first >= 0xc2 && first <= 0xdf   ? 1
                               : first <= 0xef && first >= 0xe0 ? 2
                               : first >= 0xf0 && first <= 0xf4 ? 3
                                                                : 0;
        if (!count)
          fail();
        code &= (1U << (6 - count)) - 1;
        for (unsigned i = 0; i < count; ++i) {
          const auto next = static_cast<unsigned char>(take());
          if ((next & 0xc0) != 0x80)
            fail();
          code = (code << 6) | (next & 63);
        }
        if ((count == 2 && code < 0x800) || (count == 3 && code < 0x10000) || code > 0x10ffff ||
            (code >= 0xd800 && code <= 0xdfff))
          fail();
      }
      if (retained && capture) {
        if (code >= 128 || result.size() == capture) {
          result.clear();
          retained = false;
        } else
          result.push_back(static_cast<char>(code));
      }
    }
  }

  /// Checks the syntax and finite numeric values of a skipped strict-mode value with nesting
  /// limited to depth sixteen.
  void value(unsigned depth) {
    if (depth > 16)
      throw AnnotationDocumentRejected("annotation JSON nesting exceeds admission");
    space();
    const auto token = peek();
    if (token == '"') {
      (void)string();
      return;
    }
    if (token == '{' || token == '[') {
      take();
      space();
      const auto closing = token == '{' ? '}' : ']';
      if (peek() == closing) {
        take();
        return;
      }
      for (;;) {
        if (token == '{') {
          (void)string();
          space();
          expect(':');
        }
        value(depth + 1);
        space();
        if (peek() == closing) {
          take();
          return;
        }
        expect(',');
        space();
      }
    }
    for (auto literal :
         {std::string_view{"true"}, std::string_view{"false"}, std::string_view{"null"}})
      if (token == literal.front()) {
        for (char character : literal)
          expect(character);
        return;
      }
    const auto begin = position;
    if (peek() == '-')
      take();
    const auto digit = [&] {
      return peek() >= '0' && peek() <= '9';
    };
    if (peek() == '0')
      take();
    else {
      if (!digit())
        fail();
      while (digit())
        take();
    }
    if (peek() == '.') {
      take();
      if (!digit())
        fail();
      while (digit())
        take();
    }
    if (peek() == 'e' || peek() == 'E') {
      take();
      if (peek() == '+' || peek() == '-')
        take();
      if (!digit())
        fail();
      while (digit())
        take();
    }
    // strtod preserves the document parser's finite-overflow/underflow policy.
    // The token ends at a structural delimiter in the padded mapping.
    char* end = nullptr;
    const auto number = std::strtod(input_.data() + begin, &end);
    if (end != input_.data() + position || !std::isfinite(number))
      fail();
  }

  /// Finds a selected COCONut row's safe extent by balancing quoted delimiters and nesting, leaving
  /// scalar validation to its parser.
  void selected_row() {
    std::array<char, 15> closing{};  // The root row is already at document depth 2.
    std::size_t depth = 1;
    closing[0] = '}';
    expect('{');
    bool in_string = false, escaped = false;
    while (depth) {
      const auto token = take();
      if (consume_json_string_token(token, in_string, escaped))
        continue;
      if (token == '{' || token == '[') {
        if (depth == closing.size())
          throw AnnotationDocumentRejected("annotation JSON nesting exceeds admission");
        closing[depth++] = token == '{' ? '}' : ']';
      } else if (token == '}' || token == ']') {
        if (closing[depth - 1] != token)
          fail();
        --depth;
      }
    }
  }

  /// Balances stock containers with separate counts while deferring record semantics to the row
  /// parser.
  void stock_value() {
    std::size_t objects = 0, arrays = 0;
    bool in_string = false, escaped = false;
    const auto begin = position;
    for (;;) {
      const auto token = peek();
      if (!token) {
        if (objects || arrays || in_string)
          fail();
        return;
      }
      if (!in_string && !objects && !arrays && position != begin && (token == ',' || token == '}'))
        return;
      take();
      if (consume_json_string_token(token, in_string, escaped))
        continue;
      if (token == '{')
        ++objects;
      else if (token == '[')
        ++arrays;
      else if (token == '}') {
        if (!objects)
          fail();
        --objects;
      } else if (token == ']') {
        if (!arrays)
          fail();
        --arrays;
      }
      if (!objects && !arrays && (token == '}' || token == ']'))
        return;
    }
  }
};
}  // namespace

void discover_json_arrays(
    const PaddedMappedFile& file, std::span<const std::string_view> names, bool reject_duplicates,
    const std::function<void(std::size_t, std::span<const ByteRange>, bool)>& consume,
    mmltk::common::concurrency::CancellationObservation cancellation, CompileExecution* execution,
    const std::function<void(const std::function<void()>&)>& metadata_work) {
  JsonStructure input(file, cancellation, execution, reject_duplicates);
  std::vector<bool> found(names.size());
  std::size_t key_limit = 0;
  for (auto name : names)
    key_limit = std::max(key_limit, name.size());
  std::optional<std::size_t> active;
  bool started = false, done = false, after_value = false, need_separator = false;
  std::vector<ByteRange> rows;
  const auto lanes = execution ? execution->workers() : std::size_t{1};
  const auto row_limit = lanes * 1024;
  const auto byte_limit = lanes * (256U << 10);
  rows.reserve(row_limit);
  while (!done) {
    rows.clear();
    std::optional<std::size_t> published;
    bool complete = false;
    const auto scan = [&](std::size_t) {
      if (!started) {
        if (reject_duplicates && file.size() >= 3 &&
            static_cast<unsigned char>(file.data()[0]) == 0xef &&
            static_cast<unsigned char>(file.data()[1]) == 0xbb &&
            static_cast<unsigned char>(file.data()[2]) == 0xbf) {
          input.take();
          input.take();
          input.take();
        }
        input.space();
        input.expect('{');
        input.space();
        started = true;
      }
      for (;;) {
        if (active) {
          published = active;
          while (input.peek() != ']') {
            if (need_separator) {
              input.expect(',');
              input.space();
            }
            if (!reject_duplicates)
              while (input.peek() == ',') {
                input.take();
                input.space();
              }
            if (!reject_duplicates && input.peek() == ']')
              break;
            if (input.peek() != '{')
              throw AnnotationDocumentRejected(
                  "benchmark annotation array contains a non-object value");
            const auto begin = input.position;
            if (reject_duplicates)
              input.selected_row();
            else
              input.stock_value();
            rows.push_back({begin, input.position});
            input.space();
            need_separator = reject_duplicates;
            if (input.peek() == ']')
              break;
            if (rows.size() == row_limit || rows.back().end - rows.front().begin >= byte_limit)
              return;
          }
          input.expect(']');
          active.reset();
          after_value = true;
          complete = true;
          return;
        }
        input.space();
        if (after_value) {
          if (input.peek() != '}') {
            input.expect(',');
            input.space();
            if (reject_duplicates && input.peek() == '}')
              JsonStructure::fail();
          }
          after_value = false;
        }
        if (input.peek() == '}') {
          input.take();
          input.space();
          if (input.position != file.size())
            JsonStructure::fail();
          for (std::size_t i = 0; i < names.size(); ++i)
            if (!found[i])
              throw AnnotationDocumentRejected("benchmark annotation JSON is missing array '" +
                                               std::string(names[i]) + "'");
          done = true;
          return;
        }
        const auto key = input.string(key_limit);
        const auto match = std::ranges::find(names, key);
        const auto selected = static_cast<std::size_t>(match - names.begin());
        input.space();
        input.expect(':');
        input.space();
        const bool wanted = selected < names.size();
        if (wanted && found[selected] && reject_duplicates)
          throw AnnotationDocumentRejected("duplicate panoptic envelope field");
        if (wanted && !found[selected]) {
          if (input.peek() != '[')
            throw AnnotationDocumentRejected("benchmark annotation JSON field is not an array");
          input.take();
          input.space();
          found[selected] = true;
          active = selected;
          need_separator = false;
        } else {
          if (reject_duplicates)
            input.value(1);
          else
            input.stock_value();
          after_value = true;
        }
      }
    };
    const auto work = [&] {
      if (execution)
        execution->run(CompileTaskKind::Metadata, {65536, 0}, scan);
      else
        scan(0);
    };
    if (metadata_work)
      metadata_work(work);
    else
      work();
    if (published)
      consume(*published, rows, complete);
  }
}
}  // namespace mmltk::backend::data::benchmark_internal
