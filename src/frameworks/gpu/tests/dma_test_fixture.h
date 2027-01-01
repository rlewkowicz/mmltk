#pragma once
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/memory/gdr_mapped_buffer.h"
#include "frameworks/gpu/memory/detail/gdr_buffer_backend.h"
#include <memory>
#include <catch2/catch_test_macros.hpp>

namespace mmltk::frameworks::gpu::test_support {
// Only the capability probe may report an unavailable route. Allocation,
// pinning, mapping, transfer and retirement errors remain test failures.
[[nodiscard]] inline bool probe_gdr_dmabuf() {
  const auto api = detail::gdr_buffer_backend();
  const auto retire = [api](void* handle) noexcept {
    (void)api->close(handle);
  };
  std::unique_ptr<void, decltype(retire)> handle{nullptr, retire};
  const auto close_preflight = [&] {
    if (!handle)
      return;
    const auto result = api->close(handle.get());
    if (result == 0)
      static_cast<void>(handle.release());
    REQUIRE(result == 0);
  };
  bool dmabuf{};
  try {
    handle.reset(api->open());
    dmabuf = api->uses_dmabuf(handle.get());
    api->require_device_support(dmabuf, api->current_device());
  } catch (const GdrTransportUnavailable&) {
    close_preflight();
    throw;
  }
  close_preflight();
  return dmabuf;
}

inline void require_external_dma(const DeviceDmaPool& pool) {
  if (pool.backing().kind == SourceBacking::CudaAllocation)
    SKIP("External GPU DMA unavailable, using CUDA storage: " << pool.capability().reason);
}

inline void wait_for_restored_slot(const DeviceDmaPool& pool, const DmaTicket& original) {
  for (;;) {
    const auto progress = pool.progress();
    if (const auto current = pool.Latest(); current && current.grant().ticket.slot == original.slot)
      return;
    REQUIRE(pool.WaitProgress(progress));
  }
}

inline DeviceDmaPool& bound_dma_pool(DeviceDmaSession& session, int device = 0) {
  auto* pool = session.Find(device);
  REQUIRE(pool);
  pool->context().Bind();
  return *pool;
}

struct DmaPoolFixture final {
  DeviceDmaSession session;
  DeviceDmaPool& pool;

  explicit DmaPoolFixture(int device = 0) : pool(bound_dma_pool(session, device)) {}
};
}  // namespace mmltk::frameworks::gpu::test_support
