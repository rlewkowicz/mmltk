#pragma once
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <meta>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include "controller/presentation/abi/workspace_surface_import_abi.h"
#include "controller/presentation/abi/workspace_frame_signal.h"
#include "controller/presentation/workspace_presentation_types.h"
#include "frameworks/gpu/image/image_workspace_access.h"
#include "frameworks/gpu/image/image_geometry.h"
#include "frameworks/gpu/memory/dma_backing.h"

namespace mmltk::controller::browser {
/// Project fixed-width workspace layouts into Rust, keeping untrusted enum fields as integers until
/// validated.
class ApplicationWorkspaceAbiEmitter final {
  /// Compile-time member sequence shared by layout assertions and wire conversions.
  template <class T>
  static constexpr auto kMembers = std::define_static_array(
      std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::current()));

public:
  /// Borrow the output stream for one graphics projection pass.
  explicit ApplicationWorkspaceAbiEmitter(std::ostream& output) : output_(output) {}

  /// Emit sampling declarations and WGSL after proving the native layout has consecutive four-byte
  /// scalar offsets.
  void EmitApplicationSampling() {
    SamplingRecords();
    /// Host sampling record required to match the shader uniform exactly.
    using presentation::detail::SourceSampling;
    constexpr auto name = std::meta::identifier_of(^^presentation::detail::SourceSampling);
    // WGSL lays out scalar u32 fields at consecutive four-byte offsets.
    static_assert(
        []() consteval {
          std::size_t offset = 0;
          for (const auto field : kMembers<SourceSampling>) {
            if (static_cast<std::size_t>(std::meta::offset_of(field).bytes) != offset)
              return false;
            offset += sizeof(std::uint32_t);
          }
          return alignof(SourceSampling) == 4U && sizeof(SourceSampling) == offset;
        }(),
        "SourceSampling must have the exact packed WGSL uniform layout");
    output_ << "impl " << name << " {\npub const WGSL: &'static str = r#\"struct " << name
            << " {\n";
    [this]<class Sampling>() {
      template for (constexpr auto field : kMembers<Sampling>) {
        /// Reflected sampling member checked for natural four-byte alignment and unsigned width.
        using Field = [:std::meta::type_of(field):];
        static_assert(std::is_same_v<Field, std::uint32_t> && sizeof(Field) == 4U &&
                          !std::meta::is_bit_field(field) && std::meta::alignment_of(field) == 4U,
                      "SourceSampling fields must be naturally aligned WGSL u32 scalars");
        constexpr auto identifier = std::meta::identifier_of(field);
        static_assert(identifier.find_first_not_of(
                          "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") ==
                          std::string_view::npos,
                      "SourceSampling requires portable shader field names");
        output_ << "    src_" << identifier << ": u32,\n";
      }
    }.template operator()<SourceSampling>();
    output_ << "}\n\"#;\n}\n";
  }

  /// Generate graphics protocol constants, transfer layouts and shared image access signals.
  void Emit() {
    /// Use the workspace import declarations for native codes and message layout.
    namespace abi = presentation::detail::workspace_surface_import;
    output_ << "// Generated from native graphics declarations. Do not edit.\n";
    Constant("ABI_VERSION", "u32", abi::kAbiVersion);
    Constant("MODIFIER_LINEAR", "u64", abi::kModifierLinear);
    Constant("READY_MEMORY_DESCRIPTOR", "usize", abi::kReadyMemoryDescriptor);
    Constant("ALLOCATE_FRAME_EDGE_DESCRIPTOR", "usize", abi::kAllocateFrameEdgeDescriptor);
    Constant("ALLOCATE_FRAME_SIGNAL_DESCRIPTOR", "usize", abi::kAllocateFrameSignalDescriptor);
    Constant("ALLOCATE_ACCESS_DESCRIPTOR", "usize", abi::kAllocateAccessDescriptor);
    Constant("ALLOCATE_DESCRIPTOR_COUNT", "usize", abi::kAllocateDescriptorCount);
    Constant("ALLOCATE_SOURCE_DESCRIPTOR", "usize", abi::kAllocateSourceDescriptor);
    Constant("MAXIMUM_DESCRIPTOR_COUNT", "usize", abi::kMaximumDescriptorCount);
    Constant("SOURCE_SLOT_COUNT", "u32", frameworks::gpu::kDmaSlots);
    Constant("SOURCE_SLOT_BYTES", "u32", frameworks::gpu::kDmaSlotBytes);
    Constant("SOURCE_BUFFER_VERSION", "u32", frameworks::gpu::DmaBacking{}.version);
    Enum<frameworks::gpu::SourceLayout>("SOURCE_LAYOUT_");
    Enum<frameworks::gpu::SourceChannels>("SOURCE_CHANNELS_");
    Enum<frameworks::gpu::SourceElement>("SOURCE_ELEMENT_");
    Record<presentation::detail::WorkspaceSourceView>();
    Constant("READY_TIMELINE_DESCRIPTOR", "usize", abi::kReadyTimelineDescriptor);
    Constant("READY_DESCRIPTOR_COUNT", "usize", abi::kReadyDescriptorCount);
    Enum<abi::Opcode>("OPCODE_");
    Enum<abi::FailureCode>("FAILED_");
    Enum<presentation::WorkspacePresentationLayer>("LAYER_");
    Record<abi::Record>();
    Record<abi::LayoutPacket>();
    Record<presentation::WorkspaceContentIdentity>();
    Record<presentation::detail::WorkspaceFrameSignal>();
    SamplingRecords();
    Constant("WORKSPACE_FRAME_MAPPING_BYTES", "usize",
             presentation::detail::kWorkspaceFrameMappingBytes);
    /// Derive shared access states and the signal layout from the GPU framework.
    namespace gpu = frameworks::gpu;
    Constant("WORKSPACE_ACCESS_EMPTY", "u64", gpu::kWorkspaceAccessEmpty);
    Constant("WORKSPACE_ACCESS_WRITING", "u64", gpu::kWorkspaceAccessWriting);
    Constant("WORKSPACE_ACCESS_AVAILABLE", "u64", gpu::kWorkspaceAccessAvailable);
    Constant("WORKSPACE_ACCESS_READING", "u64", gpu::kWorkspaceAccessReading);
    Constant("WORKSPACE_ACCESS_MASK", "u64", gpu::kWorkspaceAccessMask);
    Constant("WORKSPACE_ACCESS_REVOKED", "u64", gpu::kWorkspaceAccessRevoked);
    Record<gpu::ImageWorkspaceAccessSignal>();
  }

private:
  /// Emit metadata capacities, sampling identifiers and the sampling and identity wire records.
  void SamplingRecords() {
    /// Source of graphics envelope dimensions and sampling declarations.
    namespace graphics = presentation::detail;
    Constant("WORKSPACE_METADATA_BYTE_CAPACITY", "usize", graphics::kWorkspaceMetadataByteCapacity);
    Constant("GRAPHICS_METADATA_BYTE_CAPACITY", "usize", graphics::kGraphicsMetadataByteCapacity);
    Constant("SAMPLING_TAG", "u32", graphics::kSamplingTag);
    Constant("SAMPLING_ENVELOPE_BYTES", "usize", graphics::kSamplingEnvelopeBytes);
    SamplingRecord<graphics::SourceSampling>();
    SamplingRecord<graphics::SamplingIdentity>();
  }

  /// Insert separators before interior capitals and uppercase the result for Rust constants.
  static std::string UpperSnake(std::string_view name) {
    std::string result;
    for (const char character : name) {
      if (!result.empty() && character >= 'A' && character <= 'Z')
        result += '_';
      result += static_cast<char>(std::toupper(static_cast<unsigned char>(character)));
    }
    return result;
  }

  /// Reject a duplicate graphics symbol before writing its definition.
  void Reserve(std::string_view name) {
    if (!symbols_.emplace(name).second)
      throw std::runtime_error("duplicate graphics projection symbol");
  }

  /// Reserve a name and emit an explicitly typed unsigned constant.
  void Constant(std::string_view name, std::string_view type, std::uint64_t value) {
    Reserve(name);
    output_ << "pub const " << name << ": " << type << " = " << value << ";\n";
  }

  /// Map unsigned widths, enum storage and fixed arrays to Rust, rejecting unsupported ABI fields
  /// at compile time.
  template <class T>
  static std::string WireType() {
    if constexpr (std::is_enum_v<T>)
      return WireType<std::underlying_type_t<T>>();
    else if constexpr (std::is_same_v<T, std::uint64_t>)
      return "u64";
    else if constexpr (std::is_same_v<T, std::uint32_t>)
      return "u32";
    else if constexpr (std::is_same_v<T, std::uint16_t>)
      return "u16";
    else if constexpr (std::is_same_v<T, std::uint8_t>)
      return "u8";
    else if constexpr (std::is_array_v<T>)
      return "[" + WireType<std::remove_extent_t<T>>() + "; " + std::to_string(std::extent_v<T>) +
             "]";
    else
      static_assert(sizeof(T) == 0, "graphics ABI field requires a fixed-width data projection");
  }

  /// Emit a typed Rust enum and separately prefixed numeric constants from native enumerators.
  template <class T>
  void Enum(std::string_view prefix) {
    constexpr auto name = std::meta::identifier_of(^^T);
    Reserve(name);
    output_ << "#[repr(" << WireType<T>()
            << ")]\n#[derive(Clone, Copy, Debug, PartialEq, Eq)]\npub enum " << name << " {\n";
    template for (constexpr auto entry : std::define_static_array(std::meta::enumerators_of(^^T))) {
      output_ << std::meta::identifier_of(entry) << " = " << static_cast<std::uint64_t>([:entry:])
              << ",\n";
    }
    output_ << "}\n";
    template for (constexpr auto entry : std::define_static_array(std::meta::enumerators_of(^^T))) {
      Constant(std::string(prefix) + UpperSnake(std::meta::identifier_of(entry)), WireType<T>(),
               static_cast<std::uint64_t>([:entry:]));
    }
  }

  /// Generate a C-layout struct with compile-time size, alignment and member-offset checks against
  /// the native type.
  template <class T>
  void Record() {
    static_assert(std::is_standard_layout_v<T> && std::is_trivially_copyable_v<T>);
    constexpr auto name = std::meta::identifier_of(^^T);
    Reserve(name);
    output_ << "#[repr(C, align(" << alignof(T)
            << "))]\n#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]\npub struct " << name
            << " {\n";
    template for (constexpr auto member : kMembers<T>) {
      /// Reflected native member whose storage type determines the Rust representation.
      using Field = [:std::meta::type_of(member):];
      output_ << "pub " << std::meta::identifier_of(member) << ": " << WireType<Field>() << ",\n";
    }
    output_ << "}\nconst _: () = assert!(std::mem::size_of::<" << name << ">() == " << sizeof(T)
            << ");\n"
            << "const _: () = assert!(std::mem::align_of::<" << name << ">() == " << alignof(T)
            << ");\n";
    template for (constexpr auto member : kMembers<T>) {
      output_ << "const _: () = assert!(std::mem::offset_of!(" << name << ", "
              << std::meta::identifier_of(member) << ") == " << std::meta::offset_of(member).bytes
              << ");\n";
    }
  }

  /// Add little-endian serialization and checked slice decoding to a sampling layout.
  template <class T>
  void SamplingRecord() {
    Record<T>();
    constexpr auto name = std::meta::identifier_of(^^T);
    output_ << "impl " << name << " {\npub fn wire_bytes(self) -> [u8;" << sizeof(T)
            << "] { let mut bytes=[0u8;" << sizeof(T) << "];\n";
    template for (constexpr auto field : kMembers<T>) {
      constexpr auto offset = std::meta::offset_of(field).bytes;
      /// Member width delimiting the output slice at the reflected native offset.
      using Field = [:std::meta::type_of(field):];
      output_ << "bytes[" << offset << ".." << offset + sizeof(Field) << "].copy_from_slice(&self."
              << std::meta::identifier_of(field) << ".to_le_bytes());\n";
    }
    output_ << "bytes }\npub fn from_wire(bytes:&[u8]) -> Option<Self> { Some(Self {\n";
    template for (constexpr auto field : kMembers<T>) {
      /// Member type selecting the little-endian decoder and required input range.
      using Field = [:std::meta::type_of(field):];
      constexpr auto offset = std::meta::offset_of(field).bytes;
      output_ << std::meta::identifier_of(field) << ":" << WireType<Field>()
              << "::from_le_bytes(bytes.get(" << offset << ".." << offset + sizeof(Field)
              << ")?.try_into().ok()?),\n";
    }
    output_ << "}) } }\n";
  }

  /// Caller-owned stream receiving graphics declarations and layout checks.
  std::ostream& output_;
  /// Names already reserved within this generated graphics unit.
  std::set<std::string, std::less<>> symbols_;
};
}  // namespace mmltk::controller::browser
