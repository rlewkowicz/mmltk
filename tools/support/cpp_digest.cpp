module;
#include <openssl/evp.h>
/// Compute reproducible content fingerprints for tool inputs and published evidence.
export module mmltk.tools.cpp_digest;
import std;
import mmltk.tools.cpp_support;
export {
  namespace mmltk::tools {
  /// Render each byte as two lowercase hexadecimal digits.
  inline std::string hex_bytes(std::span<const unsigned char> bytes) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string result(bytes.size() * 2, '0');
    for (std::size_t i = 0; i < bytes.size(); ++i) {
      result[i * 2] = digits[bytes[i] >> 4];
      result[i * 2 + 1] = digits[bytes[i] & 15];
    }
    return result;
  }

  /// Maintain incremental SHA-256 state across a sequence of input chunks.
  class Sha256 {
  public:
    /// Allocate and initialize a digest context or throw a tool error.
    Sha256() : context_(EVP_MD_CTX_new(), EVP_MD_CTX_free) {
      if (!context_)
        throw ToolError("cannot allocate SHA256 context");
      reset();
    }

    /// Discard the prior digest state before processing new input.
    void reset() {
      if (EVP_DigestInit_ex(context_.get(), EVP_sha256(), nullptr) != 1)
        throw ToolError("cannot initialize SHA256");
    }

    /// Hash the supplied bytes and attach optional context to failures.
    void append(std::string_view bytes, std::string_view context = {}) {
      if (EVP_DigestUpdate(context_.get(), bytes.data(), bytes.size()) != 1)
        throw ToolError("cannot update SHA256" + std::string(context));
    }

    /// Append a field followed by a single NUL separator.
    void field(std::string_view bytes) {
      append(bytes);
      append(std::string_view("\0", 1));
    }

    /// Return 64 lowercase hexadecimal digits. Call reset before appending the next message.
    std::string finish(std::string_view context = {}) {
      std::array<unsigned char, EVP_MAX_MD_SIZE> bytes{};
      unsigned length = 0;
      if (EVP_DigestFinal_ex(context_.get(), bytes.data(), &length) != 1 || length != 32)
        throw ToolError("cannot finish SHA256" + std::string(context));
      return hex_bytes({bytes.data(), length});
    }

  private:
    /// Own the OpenSSL context through its matching release function.
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context_;
  };

  /// Hash an in-memory byte span or report the supplied failure message.
  inline std::string sha256(std::span<const unsigned char> bytes, std::string_view failure) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned size = 0;
    if (EVP_Digest(bytes.data(), bytes.size(), digest.data(), &size, EVP_sha256(), nullptr) != 1 ||
        size != 32)
      throw ToolError(std::string(failure));
    return hex_bytes({digest.data(), size});
  }

  /// Reuse one read buffer and digest context across sequential file hashes.
  class FileHasher {
  public:
    /// Supply a nonzero read buffer size in bytes, defaulting to 64 KiB.
    explicit FileHasher(std::size_t buffer_size = 65536) : buffer_(buffer_size) {}

    /// Hash a file in chunks with an optional checkpoint before each read.
    std::string operator()(const fs::path& path, const std::function<void()>& checkpoint = {}) {
      digest_.reset();
      std::ifstream stream(path, std::ios::binary);
      if (!stream)
        throw ToolError("cannot read " + path.string());
      const auto context = " for " + path.string();
      while (stream) {
        if (checkpoint)
          checkpoint();
        stream.read(buffer_.data(), static_cast<std::streamsize>(buffer_.size()));
        if (stream.gcount())
          digest_.append({buffer_.data(), static_cast<std::size_t>(stream.gcount())}, context);
      }
      if (stream.bad() || !stream.eof())
        throw ToolError("read failed: " + path.string());
      return digest_.finish(context);
    }

  private:
    /// Reset this incremental digest at the beginning of each file.
    Sha256 digest_;
    /// Retain byte storage across file reads to avoid repeated allocation.
    std::vector<char> buffer_;
  };
  }  // namespace mmltk::tools
}
