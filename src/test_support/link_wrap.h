#pragma once
// Keep the linker's spelling literal, even when a CUDA header remaps the API.
// The real entry and the test definition must have exactly the same C type.
#define MMLTK_DECLARE_TEST_WRAP(symbol, signature) \
  using mmltk_wrap_type_##symbol = signature;      \
  extern "C" mmltk_wrap_type_##symbol __real_##symbol, __wrap_##symbol
