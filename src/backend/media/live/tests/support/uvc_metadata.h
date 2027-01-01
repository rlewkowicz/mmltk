#pragma once
#include "common/io/scoped_fd.h"
#include "common/system/time_utils.h"
#include <linux/usb/video.h>
#include <linux/uvcvideo.h>
#include <linux/videodev2.h>
#include <fcntl.h>
#include <poll.h>
#include <map>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <cstring>
#include <filesystem>
#include <span>
#include <system_error>
#include <vector>
#include <nlohmann/json.hpp>

namespace mmltk::backend::media::live::test_support {
// Runs only inside the physical camera fixture, concurrently with its own
// stream. Keep the metadata node within the very same UVC interface.
class UvcMetadata final {
  struct Mapping {
    void* bytes{};
    std::size_t size{};
  };

  common::io::ScopedFd node_;
  std::array<Mapping, 4> buffers_{};
  bool streaming_{};
  std::string path_;

  int call(unsigned long request, void* value) const {
    int rc;
    do {
      rc = ::ioctl(node_.get(), request, value);
    } while (rc < 0 && errno == EINTR);
    return rc;
  }

  static nlohmann::json payloads(std::span<const unsigned char> bytes) {
    auto result = nlohmann::json::array();
    const auto le32 = [](const unsigned char* p) {
      return std::uint32_t{p[0]} | (std::uint32_t{p[1]} << 8) | (std::uint32_t{p[2]} << 16) |
             (std::uint32_t{p[3]} << 24);
    };
    constexpr auto prefix = offsetof(uvc_meta_buf, length);
    while (!bytes.empty()) {
      if (bytes.size() < sizeof(uvc_meta_buf))
        throw std::runtime_error("Truncated UVCH block");
      uvc_meta_buf block{};
      std::memcpy(&block, bytes.data(), sizeof(block));
      const bool pts = block.flags & UVC_STREAM_PTS, scr = block.flags & UVC_STREAM_SCR;
      const std::size_t payload_size = 2U + 4U * pts + 6U * scr;
      if (block.length < payload_size || prefix + payload_size > bytes.size())
        throw std::runtime_error("Invalid UVCH block length");
      const auto* p = bytes.data() + sizeof(block);
      nlohmann::json row{{"advertised_header_bytes", static_cast<unsigned>(block.length)},
                         {"stored_header_bytes", payload_size},
                         {"driver_payload_ns", static_cast<std::uint64_t>(block.ns)},
                         {"host_sof", static_cast<unsigned>(block.sof)},
                         {"flags", static_cast<unsigned>(block.flags)}};
      if (pts) {
        row["pts_device_ticks"] = le32(p);
        p += 4;
      }
      if (scr) {
        row["scr_device_ticks"] = le32(p);
        row["scr_sof"] = (p[4] | (unsigned(p[5]) << 8)) & 0x7ffU;
      }
      result.push_back(std::move(row));
      bytes = bytes.subspan(prefix + payload_size);
    }
    return result;
  }

public:
  struct CaptureRecord {
    std::uint32_t sequence{}, flags{}, bytes{};
    timeval timestamp{};
    std::uint64_t reap_ns{};
    CaptureRecord() = default;

    explicit CaptureRecord(const v4l2_buffer& b)
        : sequence(b.sequence),
          flags(b.flags),
          bytes(b.bytesused),
          timestamp(b.timestamp),
          reap_ns(common::system::steady_clock_now_ns()) {}

    nlohmann::json json() const {
      return {{"device_sequence", sequence},
              {"flags", flags},
              {"bytesused", bytes},
              {"timestamp_sec", timestamp.tv_sec},
              {"timestamp_usec", timestamp.tv_usec},
              {"timestamp_clock_flags", flags & V4L2_BUF_FLAG_TIMESTAMP_MASK},
              {"timestamp_source_flags", flags & V4L2_BUF_FLAG_TSTAMP_SRC_MASK},
              {"host_reap_ns", reap_ns}};
    }
  };

  static void correlate(nlohmann::json& evidence, std::span<const CaptureRecord> video,
                        std::size_t overflow, unsigned run) {
    auto& videos = evidence["video"] = nlohmann::json::array();
    auto& metadata = evidence["frames"];
    if (metadata.is_null())
      metadata = nlohmann::json::array();
    std::map<std::uint32_t, std::vector<std::size_t>> video_indices, metadata_indices;
    for (const auto& record : video) {
      video_indices[record.sequence].push_back(videos.size());
      videos.push_back(record.json());
    }
    for (std::size_t i = 0; i < metadata.size(); ++i)
      metadata_indices[metadata[i].at("device_sequence").get<std::uint32_t>()].push_back(i);
    std::size_t matched{}, invalid{}, duplicate_video{}, duplicate_metadata{}, no_video{},
        no_metadata{}, empty_video{}, error_video{}, empty_metadata{}, error_metadata{},
        malformed_metadata{};
    for (const auto& frame : video) {
      empty_video += frame.bytes == 0;
      error_video += (frame.flags & V4L2_BUF_FLAG_ERROR) != 0;
    }
    for (const auto& row : metadata) {
      empty_metadata += row.at("bytesused") == 0;
      error_metadata += (row.at("flags").get<unsigned>() & V4L2_BUF_FLAG_ERROR) != 0;
      malformed_metadata += row.contains("parse_error");
    }
    for (const auto& [sequence, indices] : video_indices) {
      if (indices.size() > 1)
        duplicate_video += indices.size();
      if (!metadata_indices.contains(sequence))
        no_metadata += indices.size();
    }
    for (const auto& [sequence, indices] : metadata_indices) {
      if (indices.size() > 1)
        duplicate_metadata += indices.size();
      auto found = video_indices.find(sequence);
      if (found == video_indices.end()) {
        no_video += indices.size();
        continue;
      }
      if (overflow || indices.size() != 1 || found->second.size() != 1)
        continue;
      auto& row = metadata[indices.front()];
      const auto& frame = video[found->second.front()];
      if (!frame.bytes || (frame.flags & V4L2_BUF_FLAG_ERROR) ||
          (row.at("flags").get<unsigned>() & V4L2_BUF_FLAG_ERROR) || row.contains("parse_error") ||
          row.at("blocks").empty() || std::ranges::any_of(row.at("blocks"), [](const auto& block) {
            return (block.at("flags").template get<unsigned>() & UVC_STREAM_ERR) != 0;
          })) {
        ++invalid;
        continue;
      }
      row["matched_video_index"] = found->second.front();
      ++matched;
    }
    evidence.update({{"run", run},
                     {"video_records", video.size()},
                     {"video_overflow", overflow},
                     {"duplicate_video_records", duplicate_video},
                     {"duplicate_metadata_records", duplicate_metadata},
                     {"video_without_metadata", no_metadata},
                     {"metadata_without_video", no_video},
                     {"empty_video", empty_video},
                     {"error_video", error_video},
                     {"empty_metadata", empty_metadata},
                     {"error_metadata", error_metadata},
                     {"malformed_metadata", malformed_metadata},
                     {"invalid_unique_pairs", invalid},
                     {"usable_sequence_pairs", matched},
                     {"console_frame_identity", nullptr},
                     {"kernel_buffer_done_ns", nullptr}});
    if (!matched && !evidence.contains("unavailable"))
      evidence["unavailable"] =
          overflow ? "video record capacity exceeded; sequence uniqueness unknown"
                   : "no usable unique video and metadata sequence pair in this restart";
  }

  UvcMetadata() = default;
  UvcMetadata(const UvcMetadata&) = delete;
  UvcMetadata& operator=(const UvcMetadata&) = delete;

  ~UvcMetadata() {
    auto type = V4L2_BUF_TYPE_META_CAPTURE;
    if (streaming_)
      call(VIDIOC_STREAMOFF, &type);
    for (auto mapped : buffers_)
      if (mapped.bytes)
        ::munmap(mapped.bytes, mapped.size);
  }

  std::string start(const std::filesystem::path& video) {
    namespace fs = std::filesystem;
    const fs::path root = "/sys/class/video4linux";
    std::error_code ec;
    const auto interface = fs::canonical(root / video.filename() / "device", ec);
    if (ec)
      return "video interface unavailable: " + ec.message();
    for (fs::directory_iterator i(root, ec), end; !ec && i != end; i.increment(ec)) {
      std::error_code resolve_error;
      if (fs::canonical(i->path() / "device", resolve_error) != interface || resolve_error ||
          i->path().filename() == video.filename())
        continue;
      const auto path = video.parent_path() / i->path().filename();
      common::io::ScopedFd candidate{::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC)};
      v4l2_format fmt{};
      fmt.type = V4L2_BUF_TYPE_META_CAPTURE;
      if (candidate.get() < 0 || ::ioctl(candidate.get(), VIDIOC_G_FMT, &fmt) < 0 ||
          fmt.fmt.meta.dataformat != V4L2_META_FMT_UVC)
        continue;
      if (node_.get() >= 0)
        return "ambiguous sibling UVCH streams";
      node_ = std::move(candidate);
      path_ = path.string();
    }
    if (node_.get() < 0)
      return "no accessible sibling UVCH stream";
    v4l2_requestbuffers pool{};
    pool.count = static_cast<__u32>(buffers_.size());
    pool.type = V4L2_BUF_TYPE_META_CAPTURE;
    pool.memory = V4L2_MEMORY_MMAP;
    if (call(VIDIOC_REQBUFS, &pool) < 0)
      return std::generic_category().message(errno);
    if (!pool.count || pool.count > buffers_.size())
      return "unsupported metadata queue capacity";
    for (unsigned i = 0; i < pool.count; ++i) {
      v4l2_buffer buffer{};
      buffer.type = pool.type;
      buffer.memory = pool.memory;
      buffer.index = i;
      if (call(VIDIOC_QUERYBUF, &buffer) < 0)
        return std::generic_category().message(errno);
      auto* mapped = ::mmap(nullptr, buffer.length, PROT_READ | PROT_WRITE, MAP_SHARED, node_.get(),
                            buffer.m.offset);
      if (mapped == MAP_FAILED)
        return std::generic_category().message(errno);
      buffers_[i] = {mapped, buffer.length};
      if (call(VIDIOC_QBUF, &buffer) < 0)
        return std::generic_category().message(errno);
    }
    auto type = V4L2_BUF_TYPE_META_CAPTURE;
    if (call(VIDIOC_STREAMON, &type) < 0)
      return std::generic_category().message(errno);
    streaming_ = true;
    return {};
  }

  nlohmann::json read() const {
    nlohmann::json result{{"node", path_}, {"frames", nlohmann::json::array()}};
    auto& rows = result["frames"];
    const auto deadline = common::system::steady_clock_now_ns() + 1'000'000'000;
    while (rows.size() < 32) {
      const auto now = common::system::steady_clock_now_ns();
      if (now >= deadline)
        break;
      pollfd wait{node_.get(), POLLIN, 0};
      const auto rc = ::poll(&wait, 1, static_cast<int>((deadline - now + 999999) / 1000000));
      if (rc < 0 && errno == EINTR)
        continue;
      if (!rc)
        break;
      if (rc < 0 || !(wait.revents & POLLIN))
        throw std::runtime_error("UVCH metadata stream poll failed");
      v4l2_buffer buffer{};
      buffer.type = V4L2_BUF_TYPE_META_CAPTURE;
      buffer.memory = V4L2_MEMORY_MMAP;
      if (call(VIDIOC_DQBUF, &buffer) < 0) {
        if (errno == EAGAIN)
          continue;
        throw std::system_error(errno, std::generic_category(), "UVCH dequeue");
      }
      const CaptureRecord record{buffer};
      const auto& mapping = buffers_.at(buffer.index);
      if (!mapping.bytes || buffer.bytesused > mapping.size)
        throw std::runtime_error("Invalid UVCH bytesused");
      auto row = record.json();
      try {
        row["blocks"] =
            payloads({static_cast<const unsigned char*>(mapping.bytes), buffer.bytesused});
      } catch (const std::runtime_error& error) {
        row["blocks"] = nlohmann::json::array();
        row["parse_error"] = error.what();
      }
      rows.push_back(std::move(row));
      if (call(VIDIOC_QBUF, &buffer) < 0)
        throw std::system_error(errno, std::generic_category(), "UVCH requeue");
    }
    result["bounded_sample_limit"] = 32;
    result["reached_sample_limit"] = rows.size() == 32;
    if (rows.empty())
      result["unavailable"] = "no metadata buffer during one second of video streaming";
    return result;
  }
};
}  // namespace mmltk::backend::media::live::test_support
