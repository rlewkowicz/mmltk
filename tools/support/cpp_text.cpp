/// Share text normalization and parsing rules among native command-line tools.
export module mmltk.tools.cpp_text;
import std;
export {
  /// Keep lexical conventions consistent across diagnostics and report generators.
  namespace mmltk::tools::text {
  /// Test whether a spelling equals any supplied alternative.
  inline bool oneOf(std::string_view value, std::initializer_list<std::string_view> choices) {
    return std::find(choices.begin(), choices.end(), value) != choices.end();
  }

  /// Track quoted JSON text while scanning a serialized document bytewise.
  class JsonStringState {
  public:
    /// Return true for bytes inside a string including its delimiting quotes.
    bool consume(char value) {
      const bool inside = quoted_ || value == '"';
      if (quoted_) {
        if (escaped_)
          escaped_ = false;
        else if (value == '\\')
          escaped_ = true;
        else if (value == '"')
          quoted_ = false;
      } else if (value == '"')
        quoted_ = true;
      return inside;
    }

    /// Report whether the next byte lies inside an open string.
    bool quoted() const { return quoted_; }

  private:
    /// Remember whether an unescaped opening quote remains unmatched.
    bool quoted_ = false;
    /// Prevent a backslash-escaped quote from closing the current string.
    bool escaped_ = false;
  };

  /// Recognize ASCII decimal digits in decoded source.
  constexpr bool digit(char16_t ch) {
    return ch >= u'0' && ch <= u'9';
  }

  /// Accept uppercase and lowercase ASCII letters.
  constexpr bool letter(char16_t ch) {
    return (ch >= u'a' && ch <= u'z') || (ch >= u'A' && ch <= u'Z');
  }

  /// Match ASCII letters, digits and underscores in identifier scans.
  constexpr bool word(char16_t ch) {
    return letter(ch) || digit(ch) || ch == u'_';
  }

  /// Apply ECMAScript whitespace rules including the byte order mark.
  constexpr bool whitespace(char16_t ch) {
    return ch == u' ' || (ch >= u'\t' && ch <= u'\r') || ch == 0x00a0 || ch == 0x1680 ||
           (ch >= 0x2000 && ch <= 0x200a) || ch == 0x2028 || ch == 0x2029 || ch == 0x202f ||
           ch == 0x205f || ch == 0x3000 || ch == 0xfeff;
  }

  /// Borrow a UTF-16 view without surrounding Unicode whitespace.
  inline std::u16string_view trimUnits(std::u16string_view value) {
    while (!value.empty() && whitespace(value.front()))
      value.remove_prefix(1);
    while (!value.empty() && whitespace(value.back()))
      value.remove_suffix(1);
    return value;
  }

  /// Index the first code unit and each position following a newline.
  template <class Char>
  std::vector<std::size_t> lineStarts(std::basic_string_view<Char> source) {
    std::vector<std::size_t> result{0};
    for (std::size_t i = 0; i < source.size(); ++i)
      if (source[i] == '\n')
        result.push_back(i + 1);
    return result;
  }

  /// Remove trailing line feeds while preserving other whitespace.
  inline std::string trim_newlines(std::string value) {
    while (!value.empty() && value.back() == '\n')
      value.pop_back();
    return value;
  }

  /// Replace malformed UTF-8 and optionally normalize carriage returns to line feeds.
  inline std::string decode_utf8(std::string_view bytes, bool universal_newlines = false) {
    std::string result;
    result.reserve(bytes.size());
    for (std::size_t i = 0; i < bytes.size();) {
      const auto first = static_cast<unsigned char>(bytes[i]);
      if (universal_newlines && first == '\r') {
        result += '\n';
        i += i + 1 < bytes.size() && bytes[i + 1] == '\n' ? 2 : 1;
        continue;
      }
      const std::size_t count = first < 0x80                     ? 1
                                : first >= 0xc2 && first <= 0xdf ? 2
                                : first >= 0xe0 && first <= 0xef ? 3
                                : first >= 0xf0 && first <= 0xf4 ? 4
                                                                 : 0;
      if (count == 1) {
        result += bytes[i++];
        continue;
      }
      std::size_t valid = 1;
      while (count && valid < count && i + valid < bytes.size()) {
        const auto next = static_cast<unsigned char>(bytes[i + valid]);
        if (next < 0x80 || next > 0xbf ||
            (valid == 1 && ((first == 0xe0 && next < 0xa0) || (first == 0xed && next > 0x9f) ||
                            (first == 0xf0 && next < 0x90) || (first == 0xf4 && next > 0x8f))))
          break;
        ++valid;
      }
      if (count && valid == count)
        result.append(bytes.substr(i, count));
      else
        result += "\xef\xbf\xbd";
      i += valid;
    }
    return result;
  }

  /// Choose the string delimiter that avoids unnecessary single-quote escaping.
  inline char repr_quote(std::string_view value) {
    return value.find('\'') != std::string_view::npos && value.find('"') == std::string_view::npos
               ? '"'
               : '\'';
  }

  /// Append an escape for a special character and report whether handled.
  inline bool append_repr_escape(std::string& result, std::uint32_t ch, char quote) {
    if (ch == static_cast<unsigned char>(quote) || ch == '\\') {
      result += '\\';
      result += static_cast<char>(ch);
    } else if (ch == '\n')
      result += "\\n";
    else if (ch == '\r')
      result += "\\r";
    else if (ch == '\t')
      result += "\\t";
    else
      return false;
    return true;
  }

  /// Quote byte strings and optionally escape all non-ASCII bytes.
  inline std::string byte_repr(std::string_view value, bool escape_non_ascii = false) {
    const char quote = repr_quote(value);
    std::string result(1, quote);
    constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char ch : value) {
      if (append_repr_escape(result, ch, quote))
        continue;
      if (ch < 32 || ch == 127 || (escape_non_ascii && ch >= 128)) {
        result += "\\x";
        result += hex[ch >> 4];
        result += hex[ch & 15];
      } else
        result += static_cast<char>(ch);
    }
    return result + quote;
  }

  /// Normalize a signed decimal selector without imposing a machine integer limit.
  inline std::optional<std::string> decimal_integer(std::string_view text) {
    std::string digits;
    std::size_t index = 0;
    const bool negative = !text.empty() && text.front() == '-';
    if (!text.empty() && (text.front() == '-' || text.front() == '+'))
      ++index;
    bool previous_digit = false;
    for (; index < text.size(); ++index) {
      const auto ch = static_cast<unsigned char>(text[index]);
      if (digit(ch)) {
        digits += static_cast<char>(ch);
        previous_digit = true;
      } else if (ch == '_' && previous_digit && index + 1 < text.size() &&
                 digit(static_cast<unsigned char>(text[index + 1])))
        previous_digit = false;
      else
        return std::nullopt;
    }
    if (digits.empty())
      return std::nullopt;
    const auto first = digits.find_first_not_of('0');
    if (first == std::string::npos)
      return "0";
    return (negative ? "-" : "") + digits.substr(first);
  }
  }  // namespace mmltk::tools::text
}
