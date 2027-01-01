#include "backend/media/capture/screen/pipewire_support.h"
#include "backend/media/capture/screen_capture_session.h"
#include "screen_producer.h"
#include "screen_producer_gpu.h"
#include <pipewire/pipewire.h>
#include <sys/eventfd.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/buffers.h>
#include <spa/pod/builder.h>
#include <spa/utils/result.h>
#include <gbm.h>
#include <drm_fourcc.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <mutex>
#include <map>
#include <stdexcept>
#include <utility>
#include <vector>
#include "common/io/event_fd.h"

namespace mmltk::backend::media::capture::test_support {
namespace {
using common::io::ScopedFd;

void check(bool success, const char* operation) {
  if (!success)
    throw std::runtime_error(std::string("screen fixture: ") + operation);
}

struct LoopLock {
  pw_thread_loop* loop;

  explicit LoopLock(pw_thread_loop* l) : loop(l) { pw_thread_loop_lock(loop); }

  ~LoopLock() { pw_thread_loop_unlock(loop); }
};

struct Buffer {
  std::unique_ptr<ScreenProducerGpu::Image> image;

  int primary_fd() const { return image ? image->layout().planes[0].fd : fd.get(); }

  ScopedFd fd;
  std::uint8_t* bytes{};
  std::size_t size{};
  unsigned pitch{};
  MonitorPattern pattern;
  std::uint64_t submissions{};
  ino_t inode{};
  dev_t device{};

  ~Buffer() {
    if (bytes)
      munmap(bytes, size);
  }
};
}  // namespace

MonitorPixelLayout MonitorPattern::layout() const {
  switch (fourth) {
    case FourthChannel::Absent:
      return rgb ? MonitorPixelLayout{SPA_VIDEO_FORMAT_RGB, DRM_FORMAT_BGR888, 3}
                 : MonitorPixelLayout{SPA_VIDEO_FORMAT_BGR, DRM_FORMAT_RGB888, 3};
    case FourthChannel::Alpha:
      return rgb ? MonitorPixelLayout{SPA_VIDEO_FORMAT_RGBA, DRM_FORMAT_ABGR8888, 4}
                 : MonitorPixelLayout{SPA_VIDEO_FORMAT_BGRA, DRM_FORMAT_ARGB8888, 4};
    case FourthChannel::Padding:
      return rgb ? MonitorPixelLayout{SPA_VIDEO_FORMAT_RGBx, DRM_FORMAT_XBGR8888, 4}
                 : MonitorPixelLayout{SPA_VIDEO_FORMAT_BGRx, DRM_FORMAT_XRGB8888, 4};
  }
  throw std::invalid_argument("unknown monitor fourth channel");
}

void ScreenFixtureNegotiation::finalize(ScreenFixtureFormat format) {
  if (format_current && last_format->format == format)
    return;
  last_format = ScreenFixtureMode{format, 0};
  format_current = true;
  ++changes;
}

void ScreenFixtureNegotiation::withdraw() {
  if (!format_current)
    return;
  format_current = false;
  ++changes;
}

void ScreenFixtureNegotiation::grant(unsigned planes) {
  if (!format_current || !planes || last_format->planes == planes)
    return;
  if (last_format->planes)
    ++changes;
  last_format->planes = planes;
  last_granted = last_format;
}

struct ScreenProducer::Impl {
  MonitorPattern pattern;
  std::filesystem::path socket;
  pw_thread_loop* loop{};
  pw_context* context{};
  pw_core* core{};
  pw_registry* registry{};
  pw_stream* stream{};
  pw_proxy* link{};
  pw_node* consumer{};
  unsigned consumer_id = PW_ID_ANY, input_port = PW_ID_ANY;
  int relink_sync = -1;
  std::optional<std::uint32_t> consumer_format_flags;
  unsigned format_offers{};
  bool targeted{};
  std::atomic_bool serial_route{}, registered{};
  spa_source* cadence{};
  SourceRate negotiated_rate{};
  ScreenFixtureNegotiation negotiation;
  spa_hook registry_hook{}, stream_hook{}, core_hook{}, link_hook{}, consumer_hook{};
  std::mutex mutex;
  std::condition_variable ready;
  unsigned id = PW_ID_ANY;
  std::uint64_t object_serial{};
  std::string error;
  std::atomic_uint64_t published{}, recycled{};
  ScopedFd render;
  gbm_device* gbm{};
  std::unique_ptr<ScreenProducerGpu> renderer;
  std::unique_ptr<Buffer> first_dma;
  std::optional<std::uint64_t> modifier;
  bool modifier_selected{};
  spa_video_format selected_format = SPA_VIDEO_FORMAT_UNKNOWN;
  unsigned plane_count{1}, dma_pitch{};
  std::uint64_t tick{}, allocations{}, served_ticks{};
  std::optional<std::uint64_t> last_published_tick;
  ScopedFd measured;
  std::optional<ScreenProductionWindow> window;
  std::size_t measured_count{};
  std::vector<Buffer*> buffers;
  std::map<std::pair<dev_t, ino_t>, std::uint64_t> retired;
  NeutralSignal neutral{};
  bool started{}, retiring{}, stationary_frame_sent{};
  std::atomic_bool dma{};

  explicit Impl(MonitorPattern value) : pattern(std::move(value)) {}

  void fail(std::string reason) {
    std::lock_guard lock(mutex);
    if (error.empty())
      error = std::move(reason);
    ready.notify_all();
  }

  template <class F>
  static void handle(void* data, F operation) noexcept {
    auto& self = *static_cast<Impl*>(data);
    try {
      operation(self);
    } catch (const std::exception& e) {
      self.fail(e.what());
    }
  }

  ScopedFd connect() const {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    check(socket.string().size() < sizeof(addr.sun_path), "socket path too long");
    std::strcpy(addr.sun_path, socket.c_str());
    ScopedFd fd(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    check(
        fd.get() >= 0 && ::connect(fd.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
        "connect private PipeWire socket");
    return fd;
  }

  const spa_pod* format(spa_pod_builder& b, bool with_modifier, spa_video_format packed,
                        bool fixed = false) {
    spa_pod_frame frame{};
    spa_pod_builder_push_object(&b, &frame, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    const spa_rectangle size{pattern.width, pattern.height};
    const spa_fraction rate{pattern.rate.numerator, pattern.rate.denominator}, low{0, 1};
    spa_pod_builder_add(&b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
                        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
                        SPA_FORMAT_VIDEO_format, SPA_POD_Id(packed), SPA_FORMAT_VIDEO_size,
                        SPA_POD_Rectangle(&size), 0);
    if (pattern.variable_rate)
      spa_pod_builder_add(&b, SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&low),
                          SPA_FORMAT_VIDEO_maxFramerate,
                          SPA_POD_CHOICE_RANGE_Fraction(&rate, &low, &rate), 0);
    else
      spa_pod_builder_add(&b, SPA_FORMAT_VIDEO_framerate,
                          SPA_POD_CHOICE_RANGE_Fraction(&rate, &low, &rate), 0);
    if (with_modifier) {
      const auto selected = modifier.value_or(pattern.select_modifier ? DRM_FORMAT_MOD_INVALID
                                                                      : DRM_FORMAT_MOD_LINEAR);
      const bool selecting = pattern.select_modifier && !fixed;
      spa_pod_builder_prop(
          &b, SPA_FORMAT_VIDEO_modifier,
          SPA_POD_PROP_FLAG_MANDATORY | (selecting ? SPA_POD_PROP_FLAG_DONT_FIXATE : 0));
      if (selecting) {
        spa_pod_frame choice{};
        spa_pod_builder_push_choice(&b, &choice, SPA_CHOICE_Enum, 0);
        spa_pod_builder_long(&b, selected);
        spa_pod_builder_long(&b, selected);
        spa_pod_builder_pop(&b, &choice);
      } else {
        spa_pod_builder_long(&b, selected);
      }
    }
    return static_cast<const spa_pod*>(spa_pod_builder_pop(&b, &frame));
  }

  int offer(bool initial) {
    alignas(8) std::array<std::uint8_t, 1024> bytes{};
    spa_pod_builder b = SPA_POD_BUILDER_INIT(bytes.data(), bytes.size());
    const spa_pod* params[3]{};
    unsigned count{};
    const auto packed = static_cast<spa_video_format>(pattern.layout().spa_format);
    // Fixation adds the preferred format ahead of the original capabilities;
    // replacing them withdraws the still-negotiating format from the graph.
    if (modifier_selected)
      params[count++] = format(b, true, selected_format, true);
    if (pattern.offers == FixtureFormats::NegotiationOnly) {
      // Only the native negotiation tests request these offers. They exercise
      // descriptor and rejection sequencing without reading or importing pixels.
      params[count++] = format(b, true, SPA_VIDEO_FORMAT_BGRx);
      params[count++] = format(b, true, SPA_VIDEO_FORMAT_RGBx);
    } else {
      if (gbm)
        params[count++] = format(b, true, packed);
      params[count++] =
          format(b, false,
                 pattern.offers == FixtureFormats::Incompatible ? SPA_VIDEO_FORMAT_YUY2 : packed);
    }
    if (initial)
      return pw_stream_connect(
          stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
          static_cast<pw_stream_flags>(PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_ALLOC_BUFFERS),
          params, count);
    return pw_stream_update_params(stream, params, count);
  }

  void remove_link() {
    if (link)
      pw_proxy_destroy(std::exchange(link, nullptr));
    negotiation.withdraw();
  }

  void replace_format() {
    // Retire the link's allocation before publishing a replacement format.
    // Reusing it can deliver skeleton descriptors before allocator callbacks.
    // The monitor, authorized remote and borrowed backing remain unchanged.
    remove_link();
    check(offer(false) >= 0, "change fixture monitor format");
    relink_sync = pw_core_sync(core, PW_ID_CORE, 0);
    check(relink_sync >= 0, "synchronize fixture format before relinking");
  }

  void configure(const spa_pod* param) {
    if (!param) {
      negotiation.withdraw();
      return;
    }
    stationary_frame_sent = false;
    spa_video_info_raw raw{};
    check(spa_format_video_raw_parse(param, &raw) >= 0, "read fixture negotiated rate");
    if (raw.flags & SPA_VIDEO_FLAG_MODIFIER_FIXATION_REQUIRED) {
      // Complete this format callback by publishing the selected offer. A core
      // round trip here acknowledges the provisional format before its replacement
      // and lets the daemon allocate buffers without valid buffer parameters.
      selected_format = raw.format;
      modifier_selected = true;
      replace_format();
      return;
    }
    const auto offered = raw.framerate.num ? raw.framerate : raw.max_framerate;
    const bool use_dma = spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_modifier) != nullptr;
    const auto rate = SourceRate::from(offered.num, offered.denom);
    negotiation.finalize({raw.format, raw.size.width, raw.size.height,
                          use_dma ? std::optional{raw.modifier} : std::nullopt, rate});
    negotiated_rate = rate;
    dma = use_dma;
    pw_log_debug("{\"event\":\"test.screen.fixture.format\",\"width\":%u,\"height\":%u,\"dma\":%u}",
                 raw.size.width, raw.size.height, unsigned(dma.load()));
    alignas(8) std::array<std::uint8_t, 1024> storage{};
    spa_pod_builder b = SPA_POD_BUILDER_INIT(storage.data(), storage.size());
    if (dma && renderer)
      check(modifier && raw.modifier == *modifier, "unexpected negotiated DMA modifier");
    const unsigned stride =
        dma && renderer ? dma_pitch : pattern.width * pattern.layout().bytes + 16;
    auto* buffer_parameters = static_cast<spa_pod*>(spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers,
        SPA_POD_CHOICE_RANGE_Int(4, 3, 8), SPA_PARAM_BUFFERS_blocks,
        SPA_POD_Int(dma ? plane_count : 1), SPA_PARAM_BUFFERS_size,
        SPA_POD_Int(stride * pattern.height + 16), SPA_PARAM_BUFFERS_stride, SPA_POD_Int(stride),
        SPA_PARAM_BUFFERS_dataType,
        SPA_POD_CHOICE_FLAGS_Int(1 << (dma ? SPA_DATA_DmaBuf : SPA_DATA_MemFd))));
    const spa_pod* params[]{
      buffer_parameters, detail::metadata_parameter(b, SPA_META_VideoCrop, sizeof(spa_meta_region)),
      detail::metadata_parameter(b, SPA_META_VideoTransform, sizeof(spa_meta_videotransform)),
      detail::metadata_parameter(b, SPA_META_Header, sizeof(spa_meta_header))};
    check(pw_stream_update_params(stream, params, std::size(params)) >= 0,
          "configure producer buffers");
  }

  std::unique_ptr<Buffer> allocate_storage(bool use_dma) {
    auto b = std::make_unique<Buffer>();
    b->pattern = pattern;
    if (use_dma) {
      b->image = renderer->allocate(pattern, modifier);
      const auto& image = b->image->layout();
      modifier = image.format.modifier;
      plane_count = image.plane_count;
      dma_pitch = image.planes[0].stride;
      return b;
    }
    const auto layout = pattern.layout();
    b->pitch = pattern.width * layout.bytes + 16;
    b->size = 16 + static_cast<std::size_t>(b->pitch) * pattern.height;
    b->fd.reset(memfd_create("screen-fixture", MFD_CLOEXEC));
    check(b->fd.get() >= 0 && ftruncate(b->fd.get(), b->size) == 0, "allocate fixture SHM");
    void* p = mmap(nullptr, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, b->fd.get(), 0);
    check(p != MAP_FAILED, "map fixture SHM");
    b->bytes = static_cast<std::uint8_t*>(p);
    for (unsigned y = 0; y < pattern.height; ++y) {
      auto* row =
          b->bytes + 16 +
          static_cast<std::size_t>(pattern.bottom_up ? pattern.height - 1 - y : y) * b->pitch;
      for (unsigned x = 0; x < pattern.width; ++x) {
        const auto color = pattern.pixel(x, y);
        auto* pixel = row + x * layout.bytes;
        pixel[0] = color[pattern.rgb ? 2 : 0];
        pixel[1] = color[1];
        pixel[2] = color[pattern.rgb ? 0 : 2];
        if (layout.bytes == 4)
          pixel[3] =
              pattern.fourth == FourthChannel::Alpha ? static_cast<std::uint8_t>(x + y) : 255;
      }
    }
    return b;
  }

  void allocate(pw_buffer* handle) {
    // The negotiation fixture passes FD-backed stand-ins only to source/lease
    // tests. The GPU path exclusively uses an actual GBM DMA-BUF allocation.
    auto b = dma && first_dma
                 ? std::move(first_dma)
                 : allocate_storage(dma && pattern.offers != FixtureFormats::NegotiationOnly);
    const auto planes = b->image ? b->image->layout().plane_count : 1U;
    check(handle->buffer->n_datas == planes, "negotiated plane count does not match allocation");
    for (unsigned i = 0; i < planes; ++i) {
      auto& d = handle->buffer->datas[i];
      d.type = dma ? SPA_DATA_DmaBuf : SPA_DATA_MemFd;
      d.fd = b->image ? b->image->layout().planes[i].fd : b->fd.get();
      d.mapoffset = 0;
      check(b->size <= UINT32_MAX, "fixture buffer exceeds PipeWire size limit");
      if (b->image) {
        const auto bytes = ::lseek(static_cast<int>(d.fd), 0, SEEK_END);
        check(bytes >= 0 && static_cast<std::uint64_t>(bytes) <= UINT32_MAX,
              "read exported DMA plane capacity");
        d.maxsize = static_cast<std::uint32_t>(bytes);
      } else
        d.maxsize = static_cast<std::uint32_t>(b->size);
      d.data = b->bytes;
      d.flags = SPA_DATA_FLAG_READABLE;
    }
    ++allocations;
    struct stat identity{};
    check(fstat(b->primary_fd(), &identity) == 0, "identify published fixture buffer");
    b->inode = identity.st_ino;
    b->device = identity.st_dev;
    buffers.push_back(b.get());
    handle->user_data = b.release();
    negotiation.grant(handle->buffer->n_datas);
  }

  void produce() {
    if (!pattern.producing || (pattern.stationary && stationary_frame_sent))
      return;
    pw_buffer* handle = pw_stream_dequeue_buffer(stream);
    if (!handle)
      return;
    auto* storage = static_cast<Buffer*>(handle->user_data);
    if (!storage) {
      pw_stream_queue_buffer(stream, handle);
      return;
    }
    if (storage->submissions) {
      std::lock_guard lock(mutex);
      ++recycled;
      ready.notify_all();
    }
    auto& spa = *handle->buffer;
    auto& chunk = *spa.datas[0].chunk;
    const auto sequence = published.load();
    const auto& p = storage->pattern;
    if (p.sequence_marker) {
      const auto position = p.marker_position();
      check(p.marker_size && position[0] < p.width && position[1] < p.height &&
                p.marker_size <= p.width - position[0] && p.marker_size <= p.height - position[1],
            "invalid sequence marker bounds");
      if (storage->image)
        renderer->marker(*storage->image, p, sequence);
      else {
        const auto bgr = MonitorPattern::marker_color(sequence);
        const auto bytes = p.layout().bytes;
        for (unsigned y = position[1]; y < position[1] + p.marker_size; ++y) {
          auto* row = storage->bytes + 16 + (p.bottom_up ? p.height - 1 - y : y) * storage->pitch;
          for (unsigned x = position[0]; x < position[0] + p.marker_size; ++x)
            for (unsigned c = 0; c < 3; ++c)
              row[bytes * x + c] = bgr[p.rgb ? 2 - c : c];
        }
      }
    }
    for (unsigned i = 0; i < spa.n_datas; ++i) {
      auto& plane = *spa.datas[i].chunk;
      plane.offset = storage->image ? storage->image->layout().planes[i].offset : 16;
      plane.size = storage->image ? 0 : static_cast<std::uint32_t>(storage->size - plane.offset);
      plane.stride = storage->image ? storage->image->layout().planes[i].stride
                     : p.bottom_up  ? -static_cast<int>(storage->pitch)
                                    : static_cast<int>(storage->pitch);
      plane.flags = neutral == NeutralSignal::EmptyChunk ? SPA_CHUNK_FLAG_EMPTY : 0;
    }
    const auto produced_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
    auto* header = static_cast<spa_meta_header*>(
        spa_buffer_find_meta_data(&spa, SPA_META_Header, sizeof(spa_meta_header)));
    if (p.sequence_marker)
      check(header && produced_ns > 0, "sequence-marked frame requires a writable producer PTS");
    if (header) {
      header->flags = neutral == NeutralSignal::HeaderGap ? SPA_META_HEADER_FLAG_GAP : 0;
      header->seq = sequence;
      header->pts = produced_ns;
    }
    if (auto* crop = static_cast<spa_meta_region*>(
            spa_buffer_find_meta_data(&spa, SPA_META_VideoCrop, sizeof(spa_meta_region)))) {
      crop->region = {{static_cast<int>(p.inset), static_cast<int>(p.inset)},
                      {p.width - 2 * p.inset, p.height - 2 * p.inset}};
    }
    if (auto* t = static_cast<spa_meta_videotransform*>(spa_buffer_find_meta_data(
            &spa, SPA_META_VideoTransform, sizeof(spa_meta_videotransform))))
      t->transform = storage->pattern.transform;
    switch (storage->pattern.invalid) {
      case InvalidLayout::None:
        break;
      case InvalidLayout::ShortChunk:
        chunk.size = 1;
        break;
      case InvalidLayout::ExcessOffset:
        chunk.offset = spa.datas[0].maxsize - 1;
        break;
      case InvalidLayout::ShortStride:
        chunk.stride = 1;
        break;
      case InvalidLayout::ExcessCrop:
        if (auto* crop = static_cast<spa_meta_region*>(
                spa_buffer_find_meta_data(&spa, SPA_META_VideoCrop, sizeof(spa_meta_region))))
          crop->region.size.width = storage->pattern.width + 1;
        break;
    }
    check(pw_stream_queue_buffer(stream, handle) >= 0, "publish fixture frame");
    ++storage->submissions;
    ++published;
    if (tick && (!last_published_tick || tick != *last_published_tick))
      ++served_ticks;
    last_published_tick = tick;
    if (window && measured_count < window->frames.size()) {
      window->frames[measured_count++] = {sequence, static_cast<std::uint64_t>(produced_ns), tick};
      if (measured_count == window->frames.size()) {
        window->mode_changes_after = negotiation.changes;
        check(common::io::signal_event_fd(measured.get()), "signal completed production interval");
      }
    }
    stationary_frame_sent = true;
  }

  void link_consumer() {
    if (!stream || link || relink_sync != -1 || !targeted || input_port == PW_ID_ANY)
      return;
    pw_properties* route = pw_properties_new(nullptr, nullptr);
    pw_properties_setf(route, PW_KEY_LINK_INPUT_NODE, "%u", consumer_id);
    pw_properties_setf(route, PW_KEY_LINK_INPUT_PORT, "%u", input_port);
    pw_properties_setf(route, PW_KEY_LINK_OUTPUT_NODE, "%u", id);
    link = static_cast<pw_proxy*>(pw_core_create_object(
        core, "link-factory", PW_TYPE_INTERFACE_Link, PW_VERSION_LINK, &route->dict, 0));
    pw_properties_free(route);
    check(link != nullptr, "link private source to consumer");
    static const auto events = [] {
      pw_proxy_events callbacks{};
      callbacks.version = PW_VERSION_PROXY_EVENTS;
      callbacks.removed = [](void* data) {
        static_cast<Impl*>(data)->remove_link();
      };
      return callbacks;
    }();
    pw_proxy_add_listener(link, &link_hook, &events, this);
  }

  void global(unsigned global, const char* type, const spa_dict* props) {
    if (!props)
      return;
    if (std::strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
      const char* name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
      const char* serial = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL);
      if (name && serial && std::strcmp(name, "mmltk-test-monitor") == 0) {
        std::lock_guard lock(mutex);
        id = global;
        object_serial = std::stoull(serial);
        registered = true;
        ready.notify_all();
      }
      const char* category = spa_dict_lookup(props, PW_KEY_MEDIA_CATEGORY);
      if (!category || std::strcmp(category, "Capture") != 0 || consumer)
        return;
      consumer = static_cast<pw_node*>(
          pw_registry_bind(registry, global, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0));
      check(consumer != nullptr, "inspect requested monitor route");
      consumer_id = global;
      static const auto events = [] {
        pw_node_events callbacks{};
        callbacks.version = PW_VERSION_NODE_EVENTS;
        callbacks.info = [](void* data, const pw_node_info* info) {
          handle(data, [&](Impl& s) {
            if (info->change_mask & PW_NODE_CHANGE_MASK_PARAMS) {
              for (unsigned i = 0; i < info->n_params; ++i) {
                const auto& param = info->params[i];
                if (param.id != SPA_PARAM_EnumFormat || s.consumer_format_flags == param.flags)
                  continue;
                s.consumer_format_flags = param.flags;
                ++s.format_offers;
              }
            }
            if (!(info->change_mask & PW_NODE_CHANGE_MASK_PROPS) || !info->props)
              return;
            const char* target = spa_dict_lookup(info->props, PW_KEY_TARGET_OBJECT);
            const char* legacy = spa_dict_lookup(info->props, PW_KEY_NODE_TARGET);
            pw_log_debug(
                "{\"event\":\"test.screen.fixture.route\",\"change_mask\":%llu,\"target\":\"%s\","
                "\"legacy\":\"%s\",\"serial\":%llu,\"node\":%u}",
                static_cast<unsigned long long>(info->change_mask), target ? target : "",
                legacy ? legacy : "", static_cast<unsigned long long>(s.object_serial), s.id);
            s.serial_route = target && target == std::to_string(s.object_serial);
            s.targeted = target ? s.serial_route.load() : legacy && legacy == std::to_string(s.id);
            s.link_consumer();
          });
        };
        return callbacks;
      }();
      pw_node_add_listener(consumer, &consumer_hook, &events, this);
    } else if (std::strcmp(type, PW_TYPE_INTERFACE_Port) == 0) {
      const char* direction = spa_dict_lookup(props, PW_KEY_PORT_DIRECTION);
      const char* node = spa_dict_lookup(props, PW_KEY_NODE_ID);
      if (direction && node && std::strcmp(direction, "in") == 0 &&
          node == std::to_string(consumer_id)) {
        input_port = global;
        link_consumer();
      }
    }
  }

  void remove_consumer() {
    remove_link();
    if (consumer)
      pw_proxy_destroy(reinterpret_cast<pw_proxy*>(std::exchange(consumer, nullptr)));
    consumer_id = input_port = PW_ID_ANY;
    consumer_format_flags.reset();
    targeted = false;
  }

  void start(const std::filesystem::path& dir) {
    check(pattern.width && pattern.height && pattern.width <= 8192 && pattern.height <= 8192 &&
              pattern.inset <= (std::min(pattern.width, pattern.height) - 1) / 2 &&
              pattern.transform < 8,
          "invalid producer geometry");
    pw_init(nullptr, nullptr);
    socket = dir / "pipewire";
    const auto config = dir / "daemon.conf";
    {
      std::ofstream f(config);
      f << "context.properties = { core.daemon = true }\n"
           "context.spa-libs = { support.* = support/libspa-support }\n"
           "context.modules = [ { name = libpipewire-module-protocol-native args = { sockets = [ { "
           "name = \""
        << socket.string()
        << "\" } ] } } "
           "{ name = libpipewire-module-client-node } { name = libpipewire-module-link-factory } { "
           "name = libpipewire-module-access args = { access.legacy = true } } ]\n";
      check(static_cast<bool>(f), "write private daemon configuration");
    }
    if (!pattern.render_node.empty()) {
      render.reset(::open(pattern.render_node.c_str(), O_RDWR | O_CLOEXEC));
      if (render.get() < 0)
        throw FixtureDmaUnavailable("cannot open fixture DRM node " + pattern.render_node);
      gbm = gbm_create_device(render.get());
      if (!gbm)
        throw FixtureDmaUnavailable("cannot create GBM fixture device on " + pattern.render_node);
      renderer = std::make_unique<ScreenProducerGpu>(gbm);
      first_dma = allocate_storage(true);
    }
    measured.reset(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
    check(measured.get() >= 0, "create fixture measurement event");
    loop = pw_thread_loop_new("screen-test", nullptr);
    check(loop != nullptr, "create producer loop");
    auto* pw = pw_thread_loop_get_loop(loop);
    context = pw_context_new(pw, pw_properties_new(PW_KEY_CONFIG_NAME, config.c_str(), nullptr), 0);
    check(context != nullptr, "start private PipeWire server");
    core = pw_context_connect_self(context, nullptr, 0);
    check(core != nullptr, "attach fixture producer");
    static const auto core_events = [] {
      pw_core_events callbacks{};
      callbacks.version = PW_VERSION_CORE_EVENTS;
      callbacks.done = [](void* data, unsigned core_id, int sequence) {
        handle(data, [&](Impl& s) {
          if (core_id != PW_ID_CORE)
            return;
          if (sequence != s.relink_sync)
            return;
          s.relink_sync = -1;
          s.link_consumer();
        });
      };
      callbacks.error = [](void* data, unsigned, int, int res, const char* why) {
        handle(data, [&](Impl& s) {
          if (!s.retiring)
            s.fail(std::string(why ? why : "producer core error") + ": " + spa_strerror(res));
        });
      };
      return callbacks;
    }();
    // CLEANUP-OFF: These independent C listener registrations bind different callback tables and loop owners.
    pw_core_add_listener(core, &core_hook, &core_events, this);
    registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
    // CLEANUP-ON
    check(registry != nullptr, "open fixture registry");
    static const pw_registry_events registry_events{
      .version = PW_VERSION_REGISTRY_EVENTS,
      .global =
          [](void* data, unsigned global_id, unsigned, const char* type, unsigned,
             const spa_dict* props) {
            handle(data, [&](Impl& s) { s.global(global_id, type, props); });
          },
      .global_remove =
          [](void* data, unsigned removed_id) {
            auto& s = *static_cast<Impl*>(data);
            if (removed_id == s.id)
              s.registered = false;
            if (removed_id == s.consumer_id)
              s.remove_consumer();
          }};
    pw_registry_add_listener(registry, &registry_hook, &registry_events, this);
    cadence = pw_loop_add_timer(
        pw,
        +[](void* data, std::uint64_t expirations) {
          auto& s = *static_cast<Impl*>(data);
          s.tick += expirations;
          if (s.stream)
            pw_stream_trigger_process(s.stream);
        },
        this);
    check(cadence != nullptr, "create fixture frame clock");
    stream = pw_stream_new(core, "Fixture monitor",
                           pw_properties_new(PW_KEY_NODE_NAME, "mmltk-test-monitor",
                                             PW_KEY_MEDIA_CLASS, "Video/Source", nullptr));
    check(stream != nullptr, "create fixture monitor");
    static const auto events = [] {
      pw_stream_events callbacks{};
      callbacks.version = PW_VERSION_STREAM_EVENTS;
      callbacks.state_changed = [](void* data, pw_stream_state, pw_stream_state state,
                                   const char* stream_error) {
        handle(data, [&](Impl& s) {
          if (state == PW_STREAM_STATE_ERROR && !s.retiring)
            s.fail(stream_error ? stream_error : "producer failed");
          const auto rate = s.negotiated_rate.numerator ? s.negotiated_rate : s.pattern.rate;
          const auto ns = (1000000000ULL * rate.denominator) / rate.numerator;
          const timespec start{0, 1},
              interval{static_cast<time_t>(ns / 1000000000), static_cast<long>(ns % 1000000000)};
          bool running = state == PW_STREAM_STATE_STREAMING;
          pw_loop_update_timer(pw_thread_loop_get_loop(s.loop), s.cadence,
                               running ? const_cast<timespec*>(&start) : nullptr,
                               running ? const_cast<timespec*>(&interval) : nullptr, false);
        });
      };
      callbacks.param_changed = [](void* data, unsigned parameter_id, const spa_pod* param) {
        if (parameter_id == SPA_PARAM_Format)
          handle(data, [&](Impl& s) { s.configure(param); });
      };
      callbacks.add_buffer = [](void* data, pw_buffer* b) {
        handle(data, [&](Impl& s) { s.allocate(b); });
      };
      callbacks.remove_buffer = [](void* data, pw_buffer* b) {
        auto* buffer = static_cast<Buffer*>(std::exchange(b->user_data, nullptr));
        if (!buffer)
          return;
        auto& s = *static_cast<Impl*>(data);
        std::erase(s.buffers, buffer);
        {
          std::lock_guard lock(s.mutex);
          s.retired[{buffer->device, buffer->inode}] = buffer->submissions;
          s.ready.notify_all();
        }
        delete buffer;
      };
      callbacks.process = [](void* data) {
        handle(data, [](Impl& s) { s.produce(); });
      };
      return callbacks;
    }();
    pw_stream_add_listener(stream, &stream_hook, &events, this);
    check(offer(true) >= 0, "connect producer node");
    check(pw_thread_loop_start(loop) >= 0, "start private monitor loop");
    started = true;
    std::unique_lock lock(mutex);
    check(ready.wait_for(lock, std::chrono::seconds(5),
                         [&] { return object_serial || !error.empty(); }),
          "private source registration timeout");
    if (!error.empty())
      throw std::runtime_error(error);
  }

  void remove() {
    retiring = true;
    remove_consumer();
    if (stream)
      pw_stream_destroy(std::exchange(stream, nullptr));
  }

  ~Impl() {
    if (started)
      pw_thread_loop_stop(loop);
    remove();
    if (cadence)
      pw_loop_destroy_source(pw_thread_loop_get_loop(loop), cadence);
    detail::disconnect_pipewire(registry, core, context);
    if (loop)
      pw_thread_loop_destroy(loop);
    first_dma.reset();
    renderer.reset();
    if (gbm)
      gbm_device_destroy(gbm);
  }
};

ScreenProducer::ScreenProducer(const std::filesystem::path& dir, MonitorPattern p)
    : impl_(std::make_unique<Impl>(std::move(p))) {
  impl_->start(dir);
}

ScreenProducer::~ScreenProducer() = default;

ScopedFd ScreenProducer::connect() const {
  return impl_->connect();
}

unsigned ScreenProducer::node() const {
  std::lock_guard lock(impl_->mutex);
  return impl_->id;
}

std::uint64_t ScreenProducer::serial() const {
  std::lock_guard lock(impl_->mutex);
  return impl_->object_serial;
}

void ScreenProducer::observe(ScreenFixtureObservations& out) const {
  LoopLock lock(impl_->loop);
  out.format_offers = impl_->format_offers;
  out.negotiation = impl_->negotiation;
  out.allocations = impl_->allocations;
  out.published = impl_->published;
  // The current tick can still produce a frame. Account only closed intervals,
  // including empty intervals at the tail, without waiting for another frame.
  out.source_ticks = impl_->tick ? impl_->tick - 1 : 0;
  const auto current_served = impl_->tick && impl_->last_published_tick == impl_->tick;
  out.served_ticks = impl_->served_ticks - static_cast<std::uint64_t>(current_served);
  out.missed_ticks = out.source_ticks - out.served_ticks;
  out.recycled = impl_->recycled;
  out.targeted_by_serial = impl_->serial_route;
  out.producer_registered = impl_->registered;
  out.producer_streaming =
      impl_->stream && pw_stream_get_state(impl_->stream, nullptr) == PW_STREAM_STATE_STREAMING;
  std::lock_guard observed(impl_->mutex);
  out.producer_error = impl_->error;
}

std::uint64_t ScreenProducer::submissions(int fd) const {
  struct stat identity{};
  check(fstat(fd, &identity) == 0, "identify borrowed fixture FD");
  LoopLock lock(impl_->loop);
  for (const auto* b : impl_->buffers)
    if (b->device == identity.st_dev && b->inode == identity.st_ino)
      return b->submissions;
  std::lock_guard observed(impl_->mutex);
  return impl_->retired.at({identity.st_dev, identity.st_ino});
}

bool ScreenProducer::wait_for_recycle(std::chrono::milliseconds timeout) const {
  std::unique_lock lock(impl_->mutex);
  const auto before = impl_->recycled.load();
  return impl_->ready.wait_for(lock, timeout, [&] { return impl_->recycled.load() > before; });
}

void ScreenProducer::set_neutral(NeutralSignal signal) {
  LoopLock lock(impl_->loop);
  impl_->neutral = signal;
}

bool ScreenProducer::wait_for_retirement(int fd, std::chrono::milliseconds timeout) const {
  struct stat identity{};
  check(fstat(fd, &identity) == 0, "identify retiring fixture buffer");
  std::unique_lock lock(impl_->mutex);
  return impl_->ready.wait_for(
      lock, timeout, [&] { return impl_->retired.contains({identity.st_dev, identity.st_ino}); });
}

void ScreenProducer::begin_measurement() {
  LoopLock lock(impl_->loop);
  const auto& mode = impl_->negotiation.last_format;
  {
    std::lock_guard observed(impl_->mutex);
    if (!impl_->error.empty())
      throw std::runtime_error(impl_->error);
  }
  check(!impl_->window && impl_->stream &&
            pw_stream_get_state(impl_->stream, nullptr) == PW_STREAM_STATE_STREAMING &&
            impl_->negotiation.format_current && mode && mode->planes &&
            mode->format.rate.numerator,
        "measurement requires a streaming, granted fixed-rate source");
  auto& interval = impl_->window.emplace();
  interval.mode = *mode;
  interval.mode_changes_before = impl_->negotiation.changes;
  interval.allocations_before = impl_->allocations;
  impl_->measured_count = 0;
}

int ScreenProducer::measurement_fd() const {
  return impl_->measured.get();
}

ScreenProductionWindow ScreenProducer::finish_measurement() {
  LoopLock lock(impl_->loop);
  check(impl_->window && impl_->measured_count == impl_->window->frames.size(),
        "read completed source measurement");
  const auto signal = common::io::read_counter_fd(impl_->measured.get());
  check(signal.bytes == static_cast<ssize_t>(sizeof(signal.count)) && signal.count == 1,
        "read completed source measurement signal");
  impl_->window->allocations_after = impl_->allocations;
  auto result = std::move(*impl_->window);
  impl_->window.reset();
  return result;
}

void ScreenProducer::remove() {
  LoopLock lock(impl_->loop);
  impl_->remove();
}

void ScreenProducer::change(MonitorPattern p) {
  check(p.width && p.height && p.width <= 8192 && p.height <= 8192 &&
            2 * p.inset < std::min(p.width, p.height),
        "invalid fixture geometry");
  LoopLock lock(impl_->loop);
  check(impl_->stream != nullptr && p.render_node == impl_->pattern.render_node,
        "invalid fixture stream change");
  impl_->pattern = std::move(p);
  impl_->modifier_selected = false;
  if (impl_->renderer) {
    impl_->modifier.reset();
    impl_->first_dma = impl_->allocate_storage(true);
  }
  pw_log_debug("{\"event\":\"test.screen.fixture.change\",\"width\":%u,\"height\":%u}",
               impl_->pattern.width, impl_->pattern.height);
  impl_->replace_format();
}
}  // namespace mmltk::backend::media::capture::test_support
