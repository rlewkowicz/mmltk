#include "controller/contracts/application_boundary.h"
#include "controller/application_systems.h"
#include "frameworks/transport/tests/support/browser_assets.h"
#include "support/websocket_test_utils.hpp"
#include "test_support/async/async_test_utils.hpp"
#include "controller/subsystems/annotation/tests/support/annotation_test_utils.hpp"
#include "controller/browser/application_browser_host.h"
#include "controller/browser/application_event_publisher.h"
#include "controller/browser/visual_control_delivery.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <future>
#include <memory>
#include <meta>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>
#include "common/io/scoped_fd.h"
#include "controller/browser/application_materializer.h"
#include "controller/browser/schema/schema_fingerprint.h"
#include "controller/presentation/presentation_system.h"
#include "controller/services/diagnostics/diagnostics_client.h"
#include "controller/services/file_dialog/file_dialog_system.h"
#include "controller/services/diagnostics/runtime_diagnostics.h"
#include "controller/services/settings/settings_system.h"
#include "controller/subsystems/annotation/annotation_system.h"
#include "test_support/filesystem_test_utils.hpp"
#include "controller/contracts/integration_control.h"
#include "controller/subsystems/explore/explore_acceptance_gate.h"
#include "controller/subsystems/explore/explore_system.h"
#include "controller/subsystems/live/live_system.h"
#include "controller/subsystems/validate/validation_system.h"
#include "controller/subsystems/export/export_system.h"
#include "controller/subsystems/system/prediction/predict_system.h"
#include "controller/subsystems/system/dataset_system.h"
#include "controller/subsystems/system/model_system.h"
#include "controller/subsystems/train/training_system.h"
#include "controller/subsystems/upscale/upscale_system.h"
#include "frameworks/gpu/tests/fake_image_backend.h"

namespace mmltk::controller::browser {
namespace {
namespace test = mmltk::testsupport;
using std::chrono_literals::operator""s;
namespace transport = mmltk::frameworks::transport;
using contracts::reflection::EventDelivery;

template <class Composition, class SystemCell>
[[nodiscard]] consteval bool append_reflected_event_ids(std::vector<std::uint64_t>& identities) {
  bool matched = true;
  using Events = typename SystemCell::type::event_type;
  application_schema_detail::Variant<Events>::Visit([&]<class Event>() {
    using Identity = ApplicationEventIdentity<Composition, SystemCell::pointer, Event>;
    matched = matched && Identity::system_id == SystemCell::stable_id && Identity::event_id != 0U;
    identities.push_back(Identity::event_id);
  });
  return matched;
}

template <class Composition>
[[nodiscard]] consteval bool reflected_application_ids_match_members() {
  std::size_t count = 0U;
  bool matched = true;
  template for (constexpr auto reflected_member :
                std::define_static_array(std::meta::nonstatic_data_members_of(
                    ^^Composition, std::meta::access_context::unchecked()))) {
    using Reflected = ReflectedSystem<Composition, reflected_member>;
    matched = matched && application_system_stable_id<Composition, Reflected::pointer>() ==
                             Reflected::stable_id;
    ++count;
  }
  return matched && count == 13U;
}

template <class Composition>
[[nodiscard]] consteval bool reflected_event_ids_are_exhaustive() {
  std::vector<std::uint64_t> identities;
  std::size_t system_count = 0U;
  // CLEANUP-IGNORE: Stable system IDs and exhaustive event IDs are independent compile-time oracles over different facts.
  bool matched = true;
  template for (constexpr auto reflected_member :
                std::define_static_array(std::meta::nonstatic_data_members_of(
                    ^^Composition, std::meta::access_context::unchecked()))) {
    using SystemCell = ReflectedSystem<Composition, reflected_member>;
    matched = matched && append_reflected_event_ids<Composition, SystemCell>(identities);
    ++system_count;
  }
  for (std::size_t left = 0U; left < identities.size(); ++left)
    for (std::size_t right = left + 1U; right < identities.size(); ++right)
      matched = matched && identities[left] != identities[right];
  return matched && system_count == 13U && identities.size() >= system_count;
}

TEST_CASE(
    "A stalled visual control consumer preserves native publication and reports essential overflow",
    "[controller][browser][presentation]") {
  using namespace mmltk::controller;
  using namespace mmltk::controller::browser;
  const bool essential = GENERATE(false, true);
  test::TestGate blocked{"deferred logical encoder"};
  std::promise<std::uint64_t> loss;
  VisualControlDelivery delivery([](auto, SystemEvent) {},
                                 [&](auto generation) { loss.set_value(generation); });
  delivery.BeginPeer(1U);
  const auto release = release_on_exit(blocked);
  delivery.Submit(1U, EventDelivery::Critical,
                  [gate = blocked.receipt()] { gate.ArriveAndWait(); });
  REQUIRE(blocked.WaitEntered(2s));
  // Fill the bounded consumer without consuming an image or entering the wire encoder.
  delivery.Submit(1U, EventDelivery::Transient, [&] { loss.set_value(0U); });
  for (unsigned index = 0; index < 128U; ++index)
    delivery.Submit(1U, EventDelivery::Transient, [] {});
  std::size_t wakes = 0U;
  std::function<void(SystemEvent)> sink = [](SystemEvent) {
  };
  ApplicationEventPublisher<&ApplicationSystems::live> live(
      sink, {},
      [&](auto source) {
        if (source == LiveSystem::visual_source::identity)
          ++wakes;
      },
      &delivery);
  LiveOutputObservation output{};
  for (unsigned sequence = 1; sequence <= 8U; ++sequence) {
    output.frame = visual_frame(LiveSystem::visual_source::identity, {8U, 4U}, sequence);
    live(LiveSystem::event_type{output});
  }
  CHECK(wakes == 8U);
  if (!essential) {
    blocked.Release();
    CHECK(test::await_test_promise(loss, "transient control overflow") == 0U);
    return;
  }
  ApplicationEventPublisher<&ApplicationSystems::presentation> presentation(sink, {}, {},
                                                                            &delivery);
  presentation(PresentationSystem::event_type{PresentationFailed{}});
  live(LiveSystem::event_type{LiveFailed{}});
  CHECK(wakes == 9U);
  delivery.EndPeer();
  live(LiveSystem::event_type{output});
  CHECK(wakes == 10U);
  presentation(PresentationSystem::event_type{PresentationFailed{}});
  blocked.Release();
  CHECK(test::await_test_promise(loss, "essential control overflow") == 1U);
  delivery.BeginPeer(2U);
  CHECK(delivery.peer() == 2U);
  delivery.EndPeer();
}

TEST_CASE("deferred publication tolerates transient sink failure and invalidates essential work",
          "[controller][browser][presentation]") {
  const bool latest = GENERATE(false, true);
  std::promise<std::uint64_t> loss;
  std::promise<void> recovered;
  std::vector<EventDelivery> attempted;
  VisualControlDelivery delivery(
      [&](auto, SystemEvent event) {
        attempted.push_back(event.delivery);
        throw std::runtime_error("deferred sink failed");
      },
      [&](auto generation) {
        loss.set_value(generation);
        throw std::runtime_error("deferred close failed");
      });
  delivery.BeginPeer(3U);
  std::function<void(SystemEvent)> sink = [](SystemEvent) {
  };
  ApplicationEventPublisher<&ApplicationSystems::live> telemetry(sink, {}, {}, &delivery);
  ApplicationEventPublisher<&ApplicationSystems::explore> explore(sink, {}, {}, &delivery);
  telemetry(LiveSystem::event_type{LiveTelemetry{}});
  if (latest)
    explore(ExploreSystem::event_type{ExploreChanged{}});
  else
    explore(ExploreSystem::event_type{ExploreFailed{}});
  REQUIRE(test::await_test_promise(loss, "essential publication failed") == 3U);
  CHECK(attempted == std::vector{EventDelivery::Transient,
                                 latest ? EventDelivery::LatestState : EventDelivery::Critical});
  delivery.BeginPeer(4U);
  delivery.Submit(4U, EventDelivery::Critical, [&] { recovered.set_value(); });
  test::await_test_promise(recovered, "successor after throwing close");
}

TEST_CASE("a replacement during source notification never receives its predecessor's event",
          "[controller][browser][presentation]") {
  std::promise<void> settled;
  std::atomic_bool leaked{};
  VisualControlDelivery delivery([&](auto, SystemEvent) { leaked.store(true); },
                                 [&](auto) { leaked.store(true); });
  delivery.BeginPeer(1U);
  std::function<void(SystemEvent)> sink = [](SystemEvent) {
  };
  ApplicationEventPublisher<&ApplicationSystems::explore> publisher(
      sink, {}, [&](auto) { delivery.BeginPeer(2U); }, &delivery);
  publisher(ExploreSystem::event_type{ExploreChanged{}});
  REQUIRE(delivery.peer() == 2U);
  delivery.Submit(2U, EventDelivery::Critical, [&] { settled.set_value(); });
  test::await_test_promise(settled, "replacement control queue");
  CHECK_FALSE(leaked.load());
}

TEST_CASE("host event identities derive from every application member") {
  STATIC_REQUIRE(reflected_application_ids_match_members<ApplicationSystems>());
  STATIC_REQUIRE(reflected_event_ids_are_exhaustive<ApplicationSystems>());
}
enum class OpenPressure : std::uint8_t {
  None,
  Transient,
  Critical,
  LatestState,
  Activation,
  BeforeAdmission,
};

struct HostCallbackContext final {
  transport::BrowserServer::Callbacks host;
  ApplicationBrowserHost* owner = nullptr;
  transport::BrowserServer* server = nullptr;
  std::uint64_t epoch = 0U;
  OpenPressure pressure = OpenPressure::None;
  std::atomic<std::uint64_t> before_admission_peer{}, before_admission_transport{};
  std::atomic_bool ran_before_admission{};
  std::mutex mutex;
  std::condition_variable changed;
  std::array<std::size_t,
             static_cast<std::size_t>(transport::BrowserServerEvent::WriteDrained) + 1U>
      diagnostics{};

  static void Opened(void* opaque) noexcept {
    auto& self = *static_cast<HostCallbackContext*>(opaque);
    ++self.epoch;
    if (self.pressure == OpenPressure::BeforeAdmission) {
      auto& delivery = self.owner->visual_events();
      const auto admitted = delivery.peer();
      self.before_admission_peer.store(admitted);
      self.before_admission_transport.store(self.server->output_generation());
      delivery.Submit(admitted, EventDelivery::Critical,
                      [&self] { self.ran_before_admission.store(true); });
    }
    self.host.opened(self.host.context.get());
    if (self.pressure == OpenPressure::None || self.pressure == OpenPressure::Activation ||
        self.pressure == OpenPressure::BeforeAdmission)
      return;
    const auto delivery = self.pressure == OpenPressure::LatestState
                              ? contracts::reflection::EventDelivery::LatestState
                          : self.pressure == OpenPressure::Critical
                              ? contracts::reflection::EventDelivery::Critical
                              : contracts::reflection::EventDelivery::Transient;
    for (std::size_t index = 0U; index < transport::kBrowserRecordRingCapacity; ++index) {
      self.owner->publish(SystemEvent{
        .system_id = 1U,
        // Repeated discrete events share an identity but must retain every edge.
        .event_id = 1U,
        .delivery = delivery,
        .state_revision = index + 1U,
        .value = wire::Value(
            wire::Value::Object{{"revision", wire::Value(static_cast<std::uint64_t>(index + 1U))}}),
      });
    }
  }

  static void Activated(void* opaque) noexcept {
    auto& self = *static_cast<HostCallbackContext*>(opaque);
    if (self.host.activated)
      self.host.activated(self.host.context.get());
    if (self.pressure != OpenPressure::Activation)
      return;
    wire::ByteBuffer bytes;
    if (!encode_server_record(
            ServerRecord{InteractionRejected{
              .endpoint_id = self.epoch,
              .error = {.category = contracts::ApplicationErrorCategory::Unavailable,
                        .detail = "activation"}}},
            bytes)) {
      self.server->close_peer();
      return;
    }
    static_cast<void>(self.server->publish(
        {.bytes = std::move(bytes), .priority = transport::BrowserRecordPriority::Critical}));
  }

  static bool Record(void* opaque, const std::span<const std::byte> bytes) noexcept {
    auto& self = *static_cast<HostCallbackContext*>(opaque);
    return self.host.record(self.host.context.get(), bytes);
  }

  static void Closed(void* opaque) noexcept {
    auto& self = *static_cast<HostCallbackContext*>(opaque);
    self.host.closed(self.host.context.get());
  }

  static void Diagnostic(void* opaque, const transport::BrowserServerEvent event,
                         const std::size_t value) noexcept {
    auto& self = *static_cast<HostCallbackContext*>(opaque);
    {
      std::scoped_lock lock(self.mutex);
      self.diagnostics[static_cast<std::size_t>(event)] += value == 0U ? 1U : value;
    }
    self.changed.notify_all();
    if (self.host.diagnostic != nullptr)
      self.host.diagnostic(self.host.context.get(), event, value);
  }

  [[nodiscard]] bool await(const transport::BrowserServerEvent event) {
    std::unique_lock lock(mutex);
    return changed.wait_for(lock, 2s,
                            [&] { return diagnostics[static_cast<std::size_t>(event)] != 0U; });
  }
};

class RunningHost final {
public:
  explicit RunningHost(const OpenPressure pressure, bool diagnostics = true)
      : owner_([this, pressure, diagnostics] {
          transport::BrowserServer server;
          ApplicationBrowserHost host{server};
          SettingsSystem settings;
          ApplicationSystems systems{.settings = &settings};
          auto context = std::make_shared<HostCallbackContext>();
          context->host = host.callbacks();
          context->owner = &host;
          context->server = &server;
          context->pressure = pressure;
          const transport::BrowserServer::Callbacks callbacks{
            .context = context,
            .opened = &HostCallbackContext::Opened,
            .activated = &HostCallbackContext::Activated,
            .record = &HostCallbackContext::Record,
            .closed = &HostCallbackContext::Closed,
            .diagnostic = diagnostics ? &HostCallbackContext::Diagnostic : nullptr,
          };
          const bool installed = host.install(systems);
          const bool started = installed && server.start({.asset_root = assets_.path(),
                                                          .session_token = "test-capability"},
                                                         callbacks);
          {
            std::scoped_lock lock(mutex_);
            server_ = &server;
            context_ = context;
            websocket_ = started ? server.websocket_url().value_or("") : std::string{};
            ready_ = true;
          }
          changed_.notify_all();
          if (started)
            server.run();
          {
            std::scoped_lock lock(mutex_);
            server_ = nullptr;
          }
        }) {
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [&] { return ready_; });
  }

  ~RunningHost() {
    {
      std::scoped_lock lock(mutex_);
      if (server_ != nullptr)
        server_->stop();
    }
    owner_.join();
  }

  [[nodiscard]] const std::string& websocket() const noexcept { return websocket_; }

  [[nodiscard]] std::shared_ptr<HostCallbackContext> context() const {
    std::scoped_lock lock(mutex_);
    return context_;
  }

private:
  test::BrowserAssetDirectory assets_{"mmltk-direct-browser"};
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  transport::BrowserServer* server_ = nullptr;
  std::shared_ptr<HostCallbackContext> context_;
  std::string websocket_;
  bool ready_ = false;
  std::thread owner_;
};

class HostAnnotationAlgorithm final : public AnnotationAlgorithm {
public:
  void Open(mmltk::frameworks::gpu::ImagePlaneView, VisualRegion, VisualExtent) override {}

  contracts::AnnotationColor Sample(contracts::AnnotationPoint) override { return {}; }

  void Render(const AnnotationRenderState&, const mmltk::frameworks::gpu::ImagePlaneView source,
              const mmltk::frameworks::gpu::ImagePlaneView clean,
              const mmltk::frameworks::gpu::ImagePlaneView semantic,
              std::uintptr_t) const override {
    if (source.valid())
      mmltk::frameworks::gpu::test_support::CopyImagePlane(clean, source);
    mmltk::frameworks::gpu::test_support::Fill(semantic, 0);
  }
};

class ReadyHostAnnotation final {
public:
  ReadyHostAnnotation()
      : backend_(std::make_shared<mmltk::frameworks::gpu::test_support::FakeImageBackend>()),
        source_(std::make_unique<mmltk::frameworks::gpu::SystemImageRuntime>(
            mmltk::frameworks::gpu::SystemImageRuntimeConfig{.device = 0, .backend = backend_})),
        annotation_(
            {.device = 0, .maximum_width = 64U, .maximum_height = 64U},
            [backend = backend_](auto revisions) {
              return std::make_unique<mmltk::frameworks::gpu::SystemImageRuntime>(
                  mmltk::frameworks::gpu::SystemImageRuntimeConfig{
                    .device = 0,
                    .backend = backend,
                    .model = std::make_unique<HostAnnotationAlgorithm>(),
                    .input_layout = mmltk::frameworks::gpu::ImageProductLayout::Clean,
                    .output_layout = mmltk::frameworks::gpu::ImageProductLayout::CleanAndSemantic,
                    .product_revisions = std::move(revisions),
                  });
            },
            [this](const VisualFrame& frame) {
              if (frame.source != identity_)
                return VisualDocumentRead{};
              auto document = std::make_shared<VisualDocument>();
              document->scene.document = contracts::WorkspaceResource::From("test://image", 1U);
              document->scene.categories.push_back({.value = "object"});
              return VisualDocumentRead{borrow_matching_visual_product(frame, source_->Borrow()),
                                        std::move(document)};
            },
            {},
            [this](AnnotationSystem::event_type event) {
              {
                std::scoped_lock lock(mutex_);
                if (const auto* failed = std::get_if<AnnotationFailed>(&event))
                  failure_ = failed->detail;
                ++events_;
              }
              changed_.notify_all();
            },
            test::annotation_render_evidence()) {
    source_->Publish(16U, 16U, [](auto, auto, auto) {});
    static_cast<void>(annotation_.Open(
        {.source = visual_frame(identity_, {16U, 16U}, source_->OutputFacts().revision),
         .crop = {0U, 0U, 16U, 16U},
         .target = {16U, 16U}}));
    const bool ready = Wait([this] {
      return (annotation_.snapshot().ready && annotation_.snapshot().frame.valid()) ||
             !failure_.empty();
    });
    INFO("Annotation startup failure: " << failure_);
    REQUIRE(ready);
    REQUIRE(failure_.empty());
  }

  [[nodiscard]] AnnotationSystem& system() noexcept { return annotation_; }

  void Flush() {
    const auto before = annotation_.snapshot();
    INFO("Annotation ready: " << before.ready << ", frame valid: " << before.frame.valid()
                              << ", UI valid: " << before.ui.valid());
    REQUIRE(before.ready);
    REQUIRE(before.frame.valid());
    REQUIRE(before.ui.valid());
    const auto admitted = annotation_.Edit({.edit = {.value = AnnotationUndoEdit{}}});
    REQUIRE(Wait([this, revision = admitted.revision] {
      const auto state = annotation_.snapshot();
      return !state.busy && state.revision > revision;
    }));
  }

  template <class Predicate>
  [[nodiscard]] bool Wait(Predicate predicate) {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, 2s, std::move(predicate));
  }

private:
  std::shared_ptr<mmltk::frameworks::gpu::test_support::FakeImageBackend> backend_;
  std::unique_ptr<mmltk::frameworks::gpu::SystemImageRuntime> source_;
  PresentationSourceIdentity identity_{PresentationSourceKind::Explore, 1U};
  std::mutex mutex_;
  std::condition_variable changed_;
  std::size_t events_ = 0U;
  std::string failure_;
  AnnotationSystem annotation_;
};

struct WebSocketFrame final {
  std::uint8_t opcode = 0U;
  std::vector<std::byte> payload;
};
enum class HandshakePolicy : std::uint8_t {
  RequireUpgrade,
  AllowPeerClose,
};

class LoopbackWebSocket final {
public:
  explicit LoopbackWebSocket(const std::string& url,
                             const HandshakePolicy handshake = HandshakePolicy::RequireUpgrade) {
    const auto authority = url.find("://") + 3U;
    const auto slash = url.find('/', authority);
    const auto colon = url.find(':', authority);
    REQUIRE(authority != std::string::npos);
    REQUIRE(slash != std::string::npos);
    REQUIRE(colon != std::string::npos);
    const auto port =
        static_cast<std::uint16_t>(std::stoul(url.substr(colon + 1U, slash - colon - 1U)));
    descriptor_ = mmltk::common::io::ScopedFd{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    REQUIRE(descriptor_.get() >= 0);
    timeval timeout{.tv_sec = 2, .tv_usec = 0};
    REQUIRE(::setsockopt(descriptor_.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ==
            0);
    REQUIRE(::setsockopt(descriptor_.get(), SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) ==
            0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::connect(descriptor_.get(), reinterpret_cast<const sockaddr*>(&address),
                      sizeof(address)) == 0);
    const std::string origin = "http://127.0.0.1:" + std::to_string(port);
    const std::string request = "GET " + url.substr(slash) +
                                " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) +
                                "\r\nOrigin: " + origin +
                                "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                "Sec-WebSocket-Version: 13\r\n\r\n";
    write_exact(request);
    std::string response;
    while (response.find("\r\n\r\n") == std::string::npos) {
      char byte = '\0';
      ssize_t received;
      do {
        received = ::recv(descriptor_.get(), &byte, sizeof(byte), 0);
      } while (received < 0 && errno == EINTR);
      if (received == 0) {
        REQUIRE(response.empty());
        REQUIRE(handshake == HandshakePolicy::AllowPeerClose);
        return;
      }
      REQUIRE(received == static_cast<ssize_t>(sizeof(byte)));
      response.push_back(byte);
    }
    REQUIRE(response.starts_with("HTTP/1.1 101"));
  }

  [[nodiscard]] std::optional<WebSocketFrame> receive() {
    std::array<std::byte, 2U> header{};
    if (!read_exact(header, true))
      return std::nullopt;
    WebSocketFrame frame{
      .opcode = static_cast<std::uint8_t>(std::to_integer<unsigned int>(header[0]) & 0x0fU),
      .payload = {},
    };
    std::uint64_t size = std::to_integer<unsigned int>(header[1]) & 0x7fU;
    if (size == 126U) {
      std::array<std::byte, 2U> extended{};
      REQUIRE(read_exact(extended));
      size = (std::to_integer<std::uint64_t>(extended[0]) << 8U) |
             std::to_integer<std::uint64_t>(extended[1]);
    } else if (size == 127U) {
      std::array<std::byte, 8U> extended{};
      REQUIRE(read_exact(extended));
      size = 0U;
      for (const auto byte : extended)
        size = (size << 8U) | std::to_integer<std::uint64_t>(byte);
    }
    REQUIRE(size <= kMaxRecordWireBytes);
    frame.payload.resize(static_cast<std::size_t>(size));
    REQUIRE(read_exact(frame.payload));
    return frame;
  }

  void send_binary(const std::span<const std::byte> payload) {
    write_exact(test::masked_websocket_frame(2U, payload));
  }

private:
  void write_exact(std::string_view bytes) {
    while (!bytes.empty()) {
      const auto count = ::send(descriptor_.get(), bytes.data(), bytes.size(), MSG_NOSIGNAL);
      if (count < 0 && errno == EINTR)
        continue;
      if (count <= 0)
        throw std::runtime_error("WebSocket write failed: " + std::string(std::strerror(errno)));
      bytes.remove_prefix(static_cast<std::size_t>(count));
    }
  }

  template <std::ranges::contiguous_range Range>
  [[nodiscard]] bool read_exact(Range&& destination, bool allow_clean_eof = false) {
    auto bytes = std::as_writable_bytes(std::span{destination});
    std::size_t offset = 0U;
    while (offset != bytes.size()) {
      const auto count = ::recv(descriptor_.get(), bytes.data() + offset, bytes.size() - offset, 0);
      if (count < 0 && errno == EINTR)
        continue;
      if (count == 0) {
        if (allow_clean_eof && offset == 0U)
          return false;
        throw std::runtime_error("WebSocket frame truncated");
      }
      if (count < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
          throw std::runtime_error("WebSocket receive deadline expired");
        throw std::runtime_error("WebSocket receive failed: " + std::string(std::strerror(errno)));
      }
      offset += static_cast<std::size_t>(count);
    }
    return true;
  }

  mmltk::common::io::ScopedFd descriptor_;
};

[[nodiscard]] ServerRecord decode(const WebSocketFrame& frame) {
  REQUIRE(frame.opcode == 2U);
  const auto bytes = std::span<const std::byte>{frame.payload};
  auto decoded = decode_server_record({.first = bytes});
  REQUIRE(decoded);
  return std::move(*decoded);
}

[[nodiscard]] ServerRecord receive_record(LoopbackWebSocket& peer) {
  const auto frame = peer.receive();
  REQUIRE(frame);
  return decode(*frame);
}

ServerRecord exchange_intent(LoopbackWebSocket& peer, std::span<const std::byte> intent) {
  peer.send_binary(intent);
  auto reply = receive_record(peer);
  REQUIRE(std::holds_alternative<IntentReply>(reply));
  return reply;
}

auto receive_retired_event(RunningHost& server, LoopbackWebSocket& peer, SystemEvent& event) {
  server.context()->owner->publish(std::move(event));
  event = {};
  auto frame = peer.receive();
  REQUIRE(frame);
  return frame;
}

[[nodiscard]] std::uint64_t settings_reset_endpoint() {
  std::uint64_t result = 0U;
  ApplicationIntentSurface<ApplicationSystems>::Visit([&]<class Endpoint>() {
    if constexpr (std::same_as<typename Endpoint::signature::owner_type, SettingsSystem> &&
                  Endpoint::name == "Reset")
      result = Endpoint::stable_id;
  });
  return result;
}

[[nodiscard]] Interaction explore_viewport_interaction() {
  wire::ByteBuffer bytes(
      mmltk::frameworks::serialization::compact_maximum_cbor_bytes<ExploreViewportUpdate>());
  mmltk::frameworks::serialization::FixedCborEncoder writer(bytes);
  REQUIRE(mmltk::frameworks::serialization::encode_compact(writer, ExploreViewportUpdate{}));
  bytes.resize(writer.size());
  return {.endpoint_id = application_stable_id("explore", "UpdateViewport"),
          .value = std::move(bytes)};
}

TEST_CASE("direct host emits Bootstrap and dispatches intent on a real peer") {
  RunningHost server{OpenPressure::Activation};
  REQUIRE_FALSE(server.websocket().empty());
  LoopbackWebSocket peer{server.websocket()};
  auto first = peer.receive();
  REQUIRE(first);
  REQUIRE(std::holds_alternative<Bootstrap>(decode(*first)));
  CHECK(std::get<Bootstrap>(decode(*first)).input_epoch != 0U);
  // CLEANUP-IGNORE: Bootstrap traffic and application interaction rejection independently inspect their expected wire alternative before distinct endpoint assertions.
  const auto progress = receive_record(peer);
  REQUIRE(std::holds_alternative<InteractionRejected>(progress));
  CHECK(std::get<InteractionRejected>(progress).endpoint_id ==
        std::get<Bootstrap>(decode(*first)).input_epoch);
  const auto endpoint = settings_reset_endpoint();
  REQUIRE(endpoint != 0U);
  wire::ByteBuffer intent;
  REQUIRE(encode_client_record(ClientRecord{Intent{
                                 .correlation = 7U,
                                 .endpoint_id = endpoint,
                                 .fields = {},
                               }},
                               intent));
  const auto reply = exchange_intent(peer, intent);
  CHECK(std::get<IntentReply>(reply).correlation == 7U);
  CHECK(std::get<IntentReply>(reply).error.has_value());
  for (auto id :
       {application_stable_id("explore", "UpdateViewport"),
        application_stable_id("missing", "Command"), application_stable_id("explore", "Open")}) {
    REQUIRE(
        encode_client_record(Intent{.correlation = 8U, .endpoint_id = id, .fields = {}}, intent));
    const auto response = exchange_intent(peer, intent);
    const auto& refused = std::get<IntentReply>(response);
    CHECK(refused.correlation == 8U);
    REQUIRE(refused.error);
    CHECK(refused.error->category == (id == application_stable_id("explore", "Open")
                                          ? contracts::ApplicationErrorCategory::Unavailable
                                          : contracts::ApplicationErrorCategory::InvalidIntent));
  }
  // CLEANUP-IGNORE: Replacement and failure-reconnect peers have distinct lifetimes and independently require Bootstrap before different epoch and schema checks.
  LoopbackWebSocket replacement{server.websocket()};
  const auto bootstrap = receive_record(replacement);
  REQUIRE(std::holds_alternative<Bootstrap>(bootstrap));
  CHECK(std::get<Bootstrap>(bootstrap).input_epoch >
        std::get<Bootstrap>(decode(*first)).input_epoch);
  const auto replacement_progress = replacement.receive();
  REQUIRE(replacement_progress);
  REQUIRE(std::holds_alternative<InteractionRejected>(decode(*replacement_progress)));
  CHECK(std::get<InteractionRejected>(decode(*replacement_progress)).endpoint_id ==
        std::get<Bootstrap>(bootstrap).input_epoch);
}

TEST_CASE("deferred encoding from a replaced real peer cannot publish to or close its successor") {
  const bool invalid = GENERATE(false, true);
  std::atomic_bool ran_retired{};
  test::TestGate encoder{"admitted old peer encoder"};
  const bool diagnostics = GENERATE(false, true);
  RunningHost server{OpenPressure::BeforeAdmission, diagnostics};
  LoopbackWebSocket first{server.websocket()};
  const auto initial = receive_record(first);
  REQUIRE(std::holds_alternative<Bootstrap>(initial));
  auto& delivery = server.context()->owner->visual_events();
  const auto old = delivery.peer();
  REQUIRE(old != 0U);
  CHECK(server.context()->before_admission_peer == 0U);
  CHECK(server.context()->before_admission_transport == old);
  const auto release = release_on_exit(encoder);
  delivery.Submit(
      old, EventDelivery::Critical, [&delivery, old, invalid, receipt = encoder.receipt()] {
        receipt.ArriveAndWait();
        ExploreFailed failure{.detail = invalid ? std::string(kVisualFailureByteCapacity + 1U, 'x')
                                                : "retired encoder"};
        delivery.PublishEvent(old, encode_system_event<&ApplicationSystems::explore>(failure));
      });
  REQUIRE(encoder.WaitEntered(2s));
  for (unsigned index = 0; index < 64; ++index)
    delivery.Submit(old, EventDelivery::Critical, [&] { ran_retired.store(true); });
  LoopbackWebSocket next{server.websocket()};
  const auto replacement = receive_record(next);
  REQUIRE(std::holds_alternative<Bootstrap>(replacement));
  CHECK(std::get<Bootstrap>(replacement).input_epoch > std::get<Bootstrap>(initial).input_epoch);
  const auto current = delivery.peer();
  REQUIRE(current > old);
  CHECK(server.context()->before_admission_peer == 0U);
  CHECK(server.context()->before_admission_transport == current);
  constexpr std::array details{"current peer first", "current peer second"};
  for (const auto* detail : details) {
    delivery.Submit(current, EventDelivery::Critical, [&delivery, current, detail] {
      delivery.PublishEvent(current, encode_system_event<&ApplicationSystems::explore>(
                                         ExploreFailed{.detail = detail}));
    });
  }
  encoder.Release();
  for (const auto* detail : details) {
    const auto result = receive_record(next);
    REQUIRE(std::holds_alternative<SystemEvent>(result));
    const auto expected =
        encode_system_event<&ApplicationSystems::explore>(ExploreFailed{.detail = detail});
    CHECK(std::get<SystemEvent>(result) == expected);
  }
  CHECK_FALSE(ran_retired.load());
  CHECK_FALSE(server.context()->ran_before_admission.load());
}

TEST_CASE("direct host closes a real peer on malformed Protocol-17 input") {
  RunningHost server{OpenPressure::None};
  LoopbackWebSocket peer{server.websocket()};
  REQUIRE(peer.receive());
  wire::ByteBuffer malformed{std::byte{0xff}};
  SECTION("unrecognized named frame") {
  }
  SECTION("trailing item after compact input") {
    REQUIRE(encode_client_record(explore_viewport_interaction(), malformed));
    malformed.push_back(std::byte{0xf6});
  }
  SECTION("valid envelope with a malformed compact payload") {
    auto interaction = explore_viewport_interaction();
    interaction.value = {std::byte{0xf6}};
    REQUIRE(encode_client_record(interaction, malformed));
  }
  peer.send_binary(malformed);
  const auto terminal = peer.receive();
  CHECK((!terminal || terminal->opcode == 8U));
}

TEST_CASE("ordinary browser host rejects explicit integration control",
          "[controller][browser][protocol]") {
  using Kind = mmltk::controller::contracts::IntegrationControlKind;
  const auto kind =
      GENERATE(Kind::Settled, Kind::CapacityArmRequested, Kind::VisibleReadArmRequested);
  RunningHost server{OpenPressure::None};
  LoopbackWebSocket peer{server.websocket()};
  REQUIRE(peer.receive());
  wire::ByteBuffer encoded;
  REQUIRE(encode_client_record(
      ClientRecord{IntegrationControl{.receipt = {.kind = kind, .sequence = 1U}}}, encoded));
  peer.send_binary(encoded);
  const auto terminal = peer.receive();
  CHECK((!terminal || terminal->opcode == 8U));
}

TEST_CASE("direct host keeps a real peer after decoded application interaction rejection") {
  RunningHost server{OpenPressure::None};
  LoopbackWebSocket peer{server.websocket()};
  REQUIRE(peer.receive());
  wire::ByteBuffer interaction;
  REQUIRE(encode_client_record(ClientRecord{explore_viewport_interaction()}, interaction));
  peer.send_binary(interaction);
  // CLEANUP-IGNORE: Bootstrap traffic and application interaction rejection independently inspect their expected wire alternative before distinct endpoint assertions.
  const auto rejected = receive_record(peer);
  REQUIRE(std::holds_alternative<InteractionRejected>(rejected));
  CHECK(std::get<InteractionRejected>(rejected).endpoint_id ==
        application_stable_id("explore", "UpdateViewport"));
  CHECK(std::get<InteractionRejected>(rejected).error.category ==
        contracts::ApplicationErrorCategory::Unavailable);
  wire::ByteBuffer later_intent;
  REQUIRE(encode_client_record(ClientRecord{Intent{
                                 .correlation = 29U,
                                 .endpoint_id = settings_reset_endpoint(),
                                 .fields = {},
                               }},
                               later_intent));
  const auto reply = exchange_intent(peer, later_intent);
  CHECK(std::get<IntentReply>(reply).correlation == 29U);
}

TEST_CASE("application interaction rejection emits bounded endpoint and error diagnostics") {
  int descriptors[2]{-1, -1};
  REQUIRE(::pipe2(descriptors, O_CLOEXEC) == 0);
  mmltk::common::io::ScopedFd reader{descriptors[0]};
  services::DiagnosticsClient diagnostics{mmltk::common::io::ScopedFd{descriptors[1]},
                                          services::DiagnosticsExecutionPolicy::CallerDriven};
  services::RuntimeDiagnostics runtime{diagnostics.producer()};
  transport::BrowserServer server;
  ApplicationBrowserHost host{server, runtime.target()};
  SettingsSystem settings;
  ApplicationSystems systems{.settings = &settings};
  REQUIRE(host.install(systems));
  wire::ByteBuffer interaction;
  REQUIRE(encode_client_record(ClientRecord{explore_viewport_interaction()}, interaction));
  const auto callbacks = host.callbacks();
  CHECK(callbacks.record(callbacks.context.get(), interaction));
  diagnostics.flush();
  // CLEANUP-IGNORE: Interaction diagnostics and benchmark diagnostics own separate pipe records.
  std::array<char, services::DiagnosticsClient::kRecordCapacity> record{};
  const ssize_t size = ::read(reader.get(), record.data(), record.size());
  REQUIRE(size > 0);
  const std::string_view jsonl{record.data(), static_cast<std::size_t>(size)};
  CHECK(jsonl.contains(R"("event":"browser.interaction.rejected")"));
  CHECK(jsonl.contains(R"("participant":"UpdateViewport")"));
  CHECK(
      jsonl.contains("\"sequence\":" + std::to_string(explore_viewport_interaction().endpoint_id)));
  CHECK(jsonl.contains("\"value\":" + std::to_string(static_cast<std::uint64_t>(
                                          contracts::ApplicationErrorCategory::Unavailable))));
  CHECK(jsonl.contains(R"("message":"application system is unavailable")"));
  wire::ByteBuffer wrong_kind;
  REQUIRE(encode_client_record(Intent{.correlation = 31U,
                                      .endpoint_id = explore_viewport_interaction().endpoint_id,
                                      .fields = {}},
                               wrong_kind));
  CHECK_FALSE(callbacks.record(callbacks.context.get(), wrong_kind));
  diagnostics.flush();
  const auto count = ::read(reader.get(), record.data(), record.size());
  REQUIRE(count > 0);
  const std::string_view receipt(record.data(), count);
  const auto received = receipt.find("browser.intent.received");
  const auto rejected = receipt.find("browser.intent.rejected");
  REQUIRE(received != std::string_view::npos);
  REQUIRE(rejected != std::string_view::npos);
  CHECK(received < rejected);
  CHECK(receipt.substr(received, rejected - received).contains("explore.UpdateViewport"));
  CHECK(receipt.substr(rejected).contains("explore.UpdateViewport"));
  diagnostics.close(services::DiagnosticsCloseMode::Discard);
}

TEST_CASE("direct host closes a real peer when an interaction endpoint is unknown") {
  // CLEANUP-IGNORE: This peer setup precedes deliberate opcode corruption; the other scenario checks a valid rejected interaction.
  RunningHost server{OpenPressure::None};
  LoopbackWebSocket peer{server.websocket()};
  REQUIRE(peer.receive());
  wire::ByteBuffer interaction;
  REQUIRE(encode_client_record(ClientRecord{explore_viewport_interaction()}, interaction));
  // The canonical encoder rejects unknown endpoints. Send an invalid compact
  // opcode directly to exercise the untrusted peer's ingress path.
  interaction[1] = std::byte{0x17};
  peer.send_binary(interaction);
  const auto terminal = peer.receive();
  CHECK((!terminal || terminal->opcode == 8U));
}

TEST_CASE("browser admission gates Annotation peer-terminal notification") {
  transport::BrowserServer server;
  ApplicationBrowserHost host{server};
  ReadyHostAnnotation ready;
  ApplicationSystems systems{.annotation = &ready.system()};
  REQUIRE(host.install(systems));
  const auto callbacks = host.callbacks();
  auto& annotation = ready.system();
  const auto edit =
      annotation.Edit({.edit = {.value = AnnotationToolEdit{contracts::AnnotationTool::Box}}});
  test::await_annotation_command(annotation, ready, edit.revision);
  test::await_annotation_render(annotation, ready);
  annotation.SetInputPeer(1U);
  const auto gesture = [&](std::uint64_t peer, contracts::AnnotationPointerPhase phase,
                           std::uint64_t, std::uint64_t sequence) {
    const auto kind = phase == contracts::AnnotationPointerPhase::Begin
                          ? WorkspaceMouseKind::Press
                          : WorkspaceMouseKind::Release;
    annotation.Input(test::annotation_mouse(annotation, peer, kind,
                                            {float(sequence + 1U), float(sequence + 2U)}));
  };
  auto rendered = annotation.snapshot().frame.revision;
  const auto begin_and_wait = [&] {
    gesture(1U, contracts::AnnotationPointerPhase::Begin, 1U, 1U);
    REQUIRE(ready.Wait([&] { return annotation.snapshot().frame.revision > rendered; }));
  };
  begin_and_wait();
  rendered = annotation.snapshot().frame.revision;
  callbacks.closed(callbacks.context.get());
  REQUIRE(ready.Wait([&] { return annotation.snapshot().frame.revision > rendered; }));
  CHECK(annotation.snapshot().ui.scene.objects.empty());
  annotation.SetInputPeer(1U);
  rendered = annotation.snapshot().frame.revision;
  begin_and_wait();
  host.close_admission();
  callbacks.closed(callbacks.context.get());
  gesture(1U, contracts::AnnotationPointerPhase::End, 2U, 2U);
  REQUIRE(ready.Wait([&] { return annotation.snapshot().ui.scene.objects.size() == 1U; }));
}

TEST_CASE("browser admission settles acceptance redraw callbacks before releasing systems") {
  std::array<int, 2U> sockets{};
  REQUIRE(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets.data()) == 0);
  mmltk::common::io::ScopedFd commands{sockets[0]};
  auto gate = std::make_shared<ExploreAcceptanceGate>(sockets[1]);
  transport::BrowserServer server;
  ApplicationBrowserHost host{server};
  host.install_integration(gate);
  test::TestGate callback{"acceptance redraw callback"};
  std::atomic_bool settled = false;
  gate->SetRedrawCommand([receipt = callback.receipt(), &settled] {
    receipt.ArriveAndWait();
    settled.store(true, std::memory_order_release);
    return true;
  });
  std::future<void> closing;
  std::future<ExploreAcceptanceGate::WaitResult> initial;
  test::ScopedTestCleanup cleanup{[&] {
    callback.Release();
    host.close_admission();
    if (closing.valid())
      closing.wait();
  }};
  const auto redraw = ExploreAcceptanceGate::ControlCommand::Redraw;
  REQUIRE(::send(commands.get(), &redraw, sizeof(redraw), MSG_NOSIGNAL) == sizeof(redraw));
  REQUIRE(callback.WaitEntered(2s));
  initial = test::launch_async([&] { return gate->AwaitInitialRelease(0U); });
  closing = test::launch_async([&] { host.close_admission(); });
  CHECK(test::await_test_future(initial, "acceptance stopped read") ==
        ExploreAcceptanceGate::WaitResult::Stale);
  CHECK(closing.wait_for(0s) != std::future_status::ready);
  CHECK_FALSE(settled.load(std::memory_order_acquire));
  callback.Release();
  test::await_test_future(closing, "acceptance reader shutdown");
  CHECK(settled.load(std::memory_order_acquire));
  CHECK(gate->AwaitInitialRelease(0U) == ExploreAcceptanceGate::WaitResult::Stale);
  CHECK_FALSE(host.accepting());
}

TEST_CASE("direct host retains nested event bytes after publisher ownership ends") {
  RunningHost server{OpenPressure::None};
  LoopbackWebSocket peer{server.websocket()};
  REQUIRE(peer.receive());
  for (const std::size_t size : {0U, 65535U, 65536U, 65537U}) {
    SystemEvent event{
      .system_id = 1U,
      .event_id = 2U,
      .delivery = contracts::reflection::EventDelivery::Critical,
      .state_revision = size + 1U,
      .value = wire::Value(wire::Value::Object{
        {"nested",
         wire::Value(wire::Value::Array{wire::Value(std::string(size, 'x')),
                                        wire::Value(wire::ByteBuffer(size, std::byte{0xa5}))})}}),
    };
    wire::ByteBuffer expected;
    REQUIRE(encode_server_record(ServerRecord{event}, expected));
    const auto frame = receive_retired_event(server, peer, event);
    CHECK(frame->payload == expected);
  }
}

TEST_CASE("direct host queues exact 64 KiB neighboring records with retired publisher storage") {
  RunningHost server{OpenPressure::None};
  LoopbackWebSocket peer{server.websocket()};
  REQUIRE(peer.receive());
  for (const std::size_t target : {65535U, 65536U, 65537U}) {
    const auto payload = [](std::size_t text_size) {
      return wire::Value(wire::Value::Array{wire::Value(std::string(text_size, 'x')),
                                            wire::Value(wire::ByteBuffer(31U, std::byte{0xa5}))});
    };
    SystemEvent event{.system_id = 1U,
                      .event_id = 2U,
                      .delivery = contracts::reflection::EventDelivery::Critical,
                      .state_revision = 7U,
                      .value = payload(32768U)};
    wire::ByteBuffer expected;
    REQUIRE(encode_server_record(ServerRecord{event}, expected));
    REQUIRE(expected.size() < target);
    const auto text_size = 32768U + target - expected.size();
    REQUIRE(text_size <= 65535U);
    event.value = payload(text_size);
    REQUIRE(encode_server_record(ServerRecord{event}, expected));
    REQUIRE(expected.size() == target);
    const auto frame = receive_retired_event(server, peer, event);
    REQUIRE(frame->payload.size() == target);
    CHECK(frame->payload == expected);
  }
}

TEST_CASE("direct host drops transient pressure in the real open epoch") {
  const bool diagnostics = GENERATE(false, true);
  RunningHost server{OpenPressure::Transient, diagnostics};
  LoopbackWebSocket peer{server.websocket()};
  REQUIRE(peer.receive());
  for (std::size_t id = 1U; id < transport::kBrowserRecordRingCapacity; ++id) {
    const auto record = receive_record(peer);
    REQUIRE(std::holds_alternative<SystemEvent>(record));
    CHECK(std::get<SystemEvent>(record).state_revision == id);
  }
  if (diagnostics)
    REQUIRE(server.context()->await(transport::BrowserServerEvent::TransientDropped));
}

TEST_CASE("direct host closes critical pressure in the real open epoch") {
  const bool diagnostics = GENERATE(false, true);
  RunningHost server{OpenPressure::Critical, diagnostics};
  LoopbackWebSocket peer{server.websocket(), HandshakePolicy::AllowPeerClose};
  const auto terminal = peer.receive();
  CHECK((!terminal || terminal->opcode == 8U));
  if (diagnostics)
    REQUIRE(server.context()->await(transport::BrowserServerEvent::CriticalCapacityClosed));
}

TEST_CASE("invalid transport bytes drop transient output and wake an off-owner essential close") {
  const bool diagnostics = GENERATE(false, true);
  RunningHost server{OpenPressure::None, diagnostics};
  LoopbackWebSocket peer{server.websocket()};
  REQUIRE(peer.receive());
  const auto context = server.context();
  const auto generation = context->server->output_generation();
  REQUIRE(generation != 0U);
  const auto reject = [&](transport::BrowserRecordPriority priority, std::uint64_t expected) {
    return context->server->publish({.bytes = {}, .priority = priority}, expected);
  };
  CHECK(reject(transport::BrowserRecordPriority::Critical, generation + 1U) ==
        transport::BrowserRecordPush::Dropped);
  CHECK(reject(transport::BrowserRecordPriority::Transient, generation) ==
        transport::BrowserRecordPush::Dropped);
  if (diagnostics) {
    REQUIRE(context->await(transport::BrowserServerEvent::InvalidMessage));
    REQUIRE(context->await(transport::BrowserServerEvent::TransientDropped));
  }
  const auto marker = encode_system_event<&ApplicationSystems::explore>(
      ExploreFailed{.detail = "after transient rejection"});
  context->owner->publish(marker);
  CHECK(receive_record(peer) == ServerRecord{marker});
  CHECK(reject(transport::BrowserRecordPriority::Critical, generation) ==
        transport::BrowserRecordPush::ClosePeer);
  const auto terminal = peer.receive();
  CHECK((!terminal || terminal->opcode == 8U));
  if (diagnostics) {
    REQUIRE(context->await(transport::BrowserServerEvent::CriticalCapacityClosed));
    std::scoped_lock lock(context->mutex);
    CHECK(context->diagnostics[static_cast<std::size_t>(
              transport::BrowserServerEvent::InvalidMessage)] == 2U);
  }
}

TEST_CASE("direct host closes the peer when essential state continuity is lost") {
  RunningHost server{OpenPressure::None};
  LoopbackWebSocket peer{server.websocket(), HandshakePolicy::AllowPeerClose};
  REQUIRE(peer.receive());
  server.context()->owner->continuity_lost();
  const auto terminal = peer.receive();
  CHECK((!terminal || terminal->opcode == 8U));
}

TEST_CASE("essential typed encoding failure closes once and reconnect restores bootstrap") {
  RunningHost server{OpenPressure::None};
  std::size_t failures = 0U;
  std::function<void(SystemEvent)> sink = [&](SystemEvent event) {
    server.context()->owner->publish(std::move(event));
  };
  ApplicationEventPublisher<&ApplicationSystems::explore> publisher(sink, [&] {
    ++failures;
    server.context()->owner->continuity_lost();
  });
  {
    LoopbackWebSocket peer{server.websocket(), HandshakePolicy::AllowPeerClose};
    REQUIRE(peer.receive());
    publisher(ExploreSystem::event_type{ExploreFailed{
      .detail = std::string(kVisualFailureByteCapacity + 1U, 'x'),
    }});
    const auto terminal = peer.receive();
    CHECK((!terminal || terminal->opcode == 8U));
    CHECK(failures == 1U);
  }
  // CLEANUP-IGNORE: Replacement and failure-reconnect peers have distinct lifetimes and independently require Bootstrap before different epoch and schema checks.
  LoopbackWebSocket reconnected{server.websocket()};
  const auto record = receive_record(reconnected);
  REQUIRE(std::holds_alternative<Bootstrap>(record));
  CHECK(std::get<Bootstrap>(record).schema_fingerprint ==
        application_schema_fingerprint<ApplicationSystems>().words);
  REQUIRE(std::get<Bootstrap>(record).snapshots.size() == 1U);
  CHECK(std::get<Bootstrap>(record).snapshots.front().system_id ==
        application_system_stable_id<&ApplicationSystems::settings>());
}

TEST_CASE("direct host preserves the final complete state across a snapshot burst") {
  const bool diagnostics = GENERATE(false, true);
  RunningHost server{OpenPressure::LatestState, diagnostics};
  LoopbackWebSocket peer{server.websocket()};
  const auto bootstrap = peer.receive();
  REQUIRE(bootstrap);
  CHECK(std::holds_alternative<Bootstrap>(decode(*bootstrap)));
  const auto record = receive_record(peer);
  REQUIRE(std::holds_alternative<SystemEvent>(record));
  const auto& event = std::get<SystemEvent>(record);
  CHECK(event.delivery == contracts::reflection::EventDelivery::LatestState);
  CHECK(event.event_id == 1U);
  if (diagnostics)
    REQUIRE(server.context()->await(transport::BrowserServerEvent::RecordCoalesced));
  if (diagnostics)
    REQUIRE(server.context()->await(transport::BrowserServerEvent::QueueHighWater));
  CHECK(event.value ==
        wire::Value(wire::Value::Object{{"revision", wire::Value(std::uint64_t{64U})}}));
}
}  // namespace
}  // namespace mmltk::controller::browser
