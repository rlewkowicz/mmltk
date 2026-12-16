#pragma once
#include "src/frameworks/gpu/memory/device_dma_session.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include <catch2/catch_test_macros.hpp>
namespace mmltk::frameworks::gpu::test_support {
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
