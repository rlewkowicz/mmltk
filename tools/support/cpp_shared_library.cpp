module;
#include <dlfcn.h>
/// Load optional diagnostic libraries and resolve their entrypoints at runtime.
export module mmltk.tools.cpp_shared_library;
import std;
import mmltk.tools.cpp_support;
export {
  namespace mmltk::tools {
  /// Own a local dynamic loader reference for the lifetime of resolved symbols.
  class SharedLibrary {
  public:
    /// Resolve dependencies immediately and throw the loader error on failure.
    explicit SharedLibrary(const char* name) : handle_(::dlopen(name, RTLD_NOW | RTLD_LOCAL)) {
      if (!handle_)
        throw ToolError(::dlerror());
    }

    /// Release the dynamic loader reference when the owner is destroyed.
    ~SharedLibrary() { ::dlclose(handle_); }

    /// Prevent two owners from closing the same loader reference.
    SharedLibrary(const SharedLibrary&) = delete;
    /// Keep the loaded object fixed for this owner’s lifetime.
    SharedLibrary& operator=(const SharedLibrary&) = delete;

    /// Resolve a typed symbol and optionally reject a null address.
    template <class Function = void*>
    Function symbol(const char* name, bool require_address = false) const {
      ::dlerror();
      auto* address = ::dlsym(handle_, name);
      if (const auto* error = ::dlerror())
        throw ToolError(error);
      if (require_address && !address)
        throw ToolError(std::string(name) + " resolved to a null address");
      return reinterpret_cast<Function>(address);
    }

  private:
    /// Retain the native loader handle until explicit scope teardown.
    void* handle_;
  };
  }  // namespace mmltk::tools
}
