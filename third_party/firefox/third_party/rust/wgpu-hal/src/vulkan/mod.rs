/*!
# Vulkan API internals.

## Stack memory

Ash expects slices, which we don't generally have available.
We cope with this requirement by the combination of the following ways:
  - temporarily allocating `Vec` on heap, where overhead is permitted
  - growing temporary local storage

## Framebuffers and Render passes

Render passes are cached on the device and kept forever.

Framebuffers are also cached on the device, but they are removed when
any of the image views (they have) gets removed.
If Vulkan supports image-less framebuffers,
then the actual views are excluded from the framebuffer key.

## Fences

If timeline semaphores are available, they are used 1:1 with wgpu-hal fences.
Otherwise, we manage a pool of `VkFence` objects behind each `hal::Fence`.

!*/

mod adapter;
mod command;
pub mod conv;
mod descriptor;
mod device;
mod drm;
mod instance;
mod sampler;
mod semaphore_list;
mod swapchain;

pub use adapter::PhysicalDeviceFeatures;

use alloc::{
    boxed::Box,
    collections::VecDeque,
    ffi::CString,
    sync::Arc,
    vec::Vec,
};
use core::{
    borrow::Borrow,
    ffi::CStr,
    fmt,
    marker::PhantomData,
    mem,
    num::NonZeroU32,
    sync::atomic::{AtomicBool, AtomicU64, Ordering},
};

use arrayvec::ArrayVec;
use ash::{ext, khr, vk};
use bytemuck::{Pod, Zeroable};
use hashbrown::HashSet;
use parking_lot::{Mutex, RwLock};

use naga::FastHashMap;
use wgt::InternalCounter;

use semaphore_list::SemaphoreList;

use crate::vulkan::semaphore_list::{SemaphoreListMode, SemaphoreType};

const MAX_TOTAL_ATTACHMENTS: usize = crate::MAX_COLOR_ATTACHMENTS * 2 + 1;

/// Bounded ordinary fatal reporting, independent of the Gecko/log logger. This
/// is not a signal handler. Context contains only identities known by the caller;
/// status keeps the original OS, wgpu, or Vulkan error instead of a mapped cause.
pub fn report_fatal(
    operation: &str,
    status: fmt::Arguments<'_>,
    context: impl FnOnce(&mut dyn fmt::Write) -> fmt::Result,
) {
    use core::fmt::Write;

    struct Line {
        bytes: [u8; 2048],
        len: usize,
        truncated: bool,
    }
    impl Write for Line {
        fn write_str(&mut self, value: &str) -> fmt::Result {
            for character in value.chars() {
                let character = if character.is_control() { ' ' } else { character };
                let mut encoded = [0; 4];
                let bytes = character.encode_utf8(&mut encoded).as_bytes();
                // Reserve a truncation marker and the terminating newline.
                if self.len + bytes.len() > self.bytes.len() - 4 {
                    self.truncated = true;
                    return Err(fmt::Error);
                }
                self.bytes[self.len..self.len + bytes.len()].copy_from_slice(bytes);
                self.len += bytes.len();
            }
            Ok(())
        }
    }

    let saved_errno = unsafe { *libc::__errno_location() };
    let mut line = Line { bytes: [0; 2048], len: 0, truncated: false };
    let _ = write!(line, "fatal: firefox.webgpu: operation={operation} pid={} ppid={} pgid={} ",
        unsafe { libc::getpid() }, unsafe { libc::getppid() }, unsafe { libc::getpgrp() });
    let _ = context(&mut line);
    let _ = write!(line, "status={status}");
    if line.truncated {
        line.bytes[line.len..line.len + 3].copy_from_slice(b"...");
        line.len += 3;
    }
    line.bytes[line.len] = b'\n';
    line.len += 1;
    // One pipe-atomic-sized write in the ordinary case. A failed stderr never
    // panics or changes the fatal path; retries and partial writes are bounded.
    let mut offset = 0;
    for _ in 0..8 {
        let written = unsafe { libc::write(libc::STDERR_FILENO,
            line.bytes.as_ptr().add(offset).cast(), line.len - offset) };
        if written > 0 {
            offset += written as usize;
            if offset == line.len { break; }
        } else if written == 0 || unsafe { *libc::__errno_location() } != libc::EINTR {
            break;
        }
    }
    unsafe { *libc::__errno_location() = saved_errno };
}

#[derive(Clone, Debug)]
pub struct Api;

impl crate::Api for Api {
    const VARIANT: wgt::Backend = wgt::Backend::Vulkan;

    type Instance = Instance;
    type Surface = Surface;
    type Adapter = Adapter;
    type Device = Device;

    type Queue = Queue;
    type CommandEncoder = CommandEncoder;
    type CommandBuffer = CommandBuffer;

    type Buffer = Buffer;
    type Texture = Texture;
    type SurfaceTexture = SurfaceTexture;
    type TextureView = TextureView;
    type Sampler = Sampler;
    type QuerySet = QuerySet;
    type Fence = Fence;
    type AccelerationStructure = AccelerationStructure;
    type PipelineCache = PipelineCache;

    type BindGroupLayout = BindGroupLayout;
    type BindGroup = BindGroup;
    type PipelineLayout = PipelineLayout;
    type ShaderModule = ShaderModule;
    type RenderPipeline = RenderPipeline;
    type ComputePipeline = ComputePipeline;
    type RayTracingPipeline = RayTracingPipeline;
}

crate::impl_dyn_resource!(
    Adapter,
    AccelerationStructure,
    BindGroup,
    BindGroupLayout,
    Buffer,
    CommandBuffer,
    CommandEncoder,
    ComputePipeline,
    Device,
    Fence,
    Instance,
    PipelineCache,
    PipelineLayout,
    QuerySet,
    Queue,
    RenderPipeline,
    RayTracingPipeline,
    Sampler,
    ShaderModule,
    Surface,
    SurfaceTexture,
    Texture,
    TextureView
);

struct DebugUtils {
    extension: ext::debug_utils::Instance,
    messenger: vk::DebugUtilsMessengerEXT,

    /// Owning pointer to the debug messenger callback user data.
    ///
    /// `InstanceShared::drop` destroys the debug messenger before
    /// dropping this, so the callback should never receive a dangling
    /// user data pointer.
    #[allow(dead_code)]
    callback_data: Box<DebugUtilsMessengerUserData>,
}

#[derive(Debug)]
pub struct DebugUtilsCreateInfo {
    severity: vk::DebugUtilsMessageSeverityFlagsEXT,
    message_type: vk::DebugUtilsMessageTypeFlagsEXT,
    callback_data: Box<DebugUtilsMessengerUserData>,
}

#[derive(Debug)]
/// The properties related to the validation layer needed for the
/// DebugUtilsMessenger for their workarounds
struct ValidationLayerProperties {
    /// Validation layer description, from `vk::LayerProperties`.
    layer_description: CString,

    /// Validation layer specification version, from `vk::LayerProperties`.
    layer_spec_version: u32,
}

/// User data needed by `instance::debug_utils_messenger_callback`.
///
/// When we create the [`vk::DebugUtilsMessengerEXT`], the `pUserData`
/// pointer refers to one of these values.
#[derive(Debug)]
pub struct DebugUtilsMessengerUserData {
    /// The properties related to the validation layer, if present
    validation_layer_properties: Option<ValidationLayerProperties>,

    /// If the OBS layer is present. OBS never increments the version of their layer,
    /// so there's no reason to have the version.
    has_obs_layer: bool,
}

pub struct InstanceShared {
    raw: ash::Instance,
    extensions: Vec<&'static CStr>,
    flags: wgt::InstanceFlags,
    memory_budget_thresholds: wgt::MemoryBudgetThresholds,
    debug_utils: Option<DebugUtils>,
    get_physical_device_properties: Option<khr::get_physical_device_properties2::Instance>,
    entry: ash::Entry,
    has_nv_optimus: bool,
    android_sdk_version: u32,
    /// The instance API version.
    ///
    /// Which is the version of Vulkan supported for instance-level functionality.
    ///
    /// It is associated with a `VkInstance` and its children,
    /// except for a `VkPhysicalDevice` and its children.
    instance_api_version: u32,

    drop_guard: Option<crate::DropGuard>,
}

impl fmt::Debug for InstanceShared {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let Self {
            raw: _,
            extensions,
            flags,
            memory_budget_thresholds,
            debug_utils: _,
            get_physical_device_properties: _,
            entry: _,
            has_nv_optimus,
            android_sdk_version,
            instance_api_version,
            drop_guard: _,
        } = self;
        f.debug_struct("InstanceShared")
            .field("extensions", extensions)
            .field("flags", flags)
            .field("memory_budget_thresholds", memory_budget_thresholds)
            .field("has_nv_optimus", has_nv_optimus)
            .field("android_sdk_version", android_sdk_version)
            .field("instance_api_version", instance_api_version)
            .finish_non_exhaustive()
    }
}

#[derive(Debug)]
pub struct Instance {
    shared: Arc<InstanceShared>,
}

#[expect(missing_debug_implementations, reason = "TODO?")]
pub struct Surface {
    swapchain: RwLock<Option<Box<dyn swapchain::Swapchain>>>,
    inner: Box<dyn swapchain::Surface>,
}

impl Surface {
    /// Returns the raw Vulkan surface handle.
    ///
    /// Returns `None` if the surface is a DXGI surface.
    pub unsafe fn raw_native_handle(&self) -> Option<vk::SurfaceKHR> {
        Some(
            self.inner
                .as_any()
                .downcast_ref::<swapchain::NativeSurface>()?
                .as_raw(),
        )
    }

    /// Get the raw Vulkan swapchain associated with this surface.
    ///
    /// Returns [`None`] if the surface is not configured or if the swapchain
    /// is a DXGI swapchain.
    pub fn raw_native_swapchain(&self) -> Option<vk::SwapchainKHR> {
        let read = self.swapchain.read();
        Some(
            read.as_ref()?
                .as_any()
                .downcast_ref::<swapchain::NativeSwapchain>()?
                .as_raw(),
        )
    }

    /// Set the present timing information which will be used for the next [presentation](crate::Queue::present()) of this surface,
    /// using [VK_GOOGLE_display_timing].
    ///
    /// This can be used to give an id to presentations, for future use of [`vk::PastPresentationTimingGOOGLE`].
    /// Note that `wgpu-hal` does *not* provide a way to use that API - you should manually access this through [`ash`].
    ///
    /// This can also be used to add a "not before" timestamp to the presentation.
    ///
    /// The exact semantics of the fields are also documented in the [specification](https://registry.khronos.org/vulkan/specs/1.3-extensions/man/html/VkPresentTimeGOOGLE.html) for the extension.
    ///
    /// # Panics
    ///
    /// - If the surface hasn't been configured.
    /// - If the surface has been configured for a DXGI swapchain.
    /// - If the device doesn't [support present timing](wgt::Features::VULKAN_GOOGLE_DISPLAY_TIMING).
    ///
    /// [VK_GOOGLE_display_timing]: https://registry.khronos.org/vulkan/specs/1.3-extensions/man/html/VK_GOOGLE_display_timing.html
    #[track_caller]
    pub fn set_next_present_time(&self, present_timing: vk::PresentTimeGOOGLE) {
        let mut swapchain = self.swapchain.write();
        swapchain
            .as_mut()
            .expect("Surface should have been configured")
            .as_any_mut()
            .downcast_mut::<swapchain::NativeSwapchain>()
            .expect("Surface should have a native Vulkan swapchain")
            .set_next_present_time(present_timing);
    }
}

#[derive(Debug)]
pub struct SurfaceTexture {
    index: u32,
    texture: Texture,
    metadata: Box<dyn swapchain::SurfaceTextureMetadata>,
}

impl crate::DynSurfaceTexture for SurfaceTexture {}

impl Borrow<Texture> for SurfaceTexture {
    fn borrow(&self) -> &Texture {
        &self.texture
    }
}

impl Borrow<dyn crate::DynTexture> for SurfaceTexture {
    fn borrow(&self) -> &dyn crate::DynTexture {
        &self.texture
    }
}

#[derive(Debug)]
pub struct Adapter {
    raw: vk::PhysicalDevice,
    instance: Arc<InstanceShared>,
    known_memory_flags: vk::MemoryPropertyFlags,
    phd_capabilities: adapter::PhysicalDeviceProperties,
    phd_features: PhysicalDeviceFeatures,
    downlevel_flags: wgt::DownlevelFlags,
    private_caps: PrivateCapabilities,
    workarounds: Workarounds,
}

enum ExtensionFn<T> {
    /// The loaded function pointer struct for an extension.
    Extension(T),
    /// The extension was promoted to a core version of Vulkan and the functions on `ash`'s `DeviceV1_x` traits should be used.
    Promoted,
}

struct DeviceExtensionFunctions {
    debug_utils: Option<ext::debug_utils::Device>,
    draw_indirect_count: Option<khr::draw_indirect_count::Device>,
    timeline_semaphore: Option<ExtensionFn<khr::timeline_semaphore::Device>>,
    ray_tracing: Option<RayTracingDeviceExtensionFunctions>,
    ray_tracing_pipelines: Option<khr::ray_tracing_pipeline::Device>,
    mesh_shading: Option<ext::mesh_shader::Device>,
external_memory_fd: Option<khr::external_memory_fd::Device>,
}

struct RayTracingDeviceExtensionFunctions {
    acceleration_structure: khr::acceleration_structure::Device,
    buffer_device_address: khr::buffer_device_address::Device,
}

/// Set of internal capabilities, which don't show up in the exposed
/// device geometry, but affect the code paths taken internally.
#[derive(Clone, Debug)]
struct PrivateCapabilities {
    image_view_usage: bool,
    timeline_semaphores: bool,
    texture_d24: bool,
    texture_d24_s8: bool,
    texture_s8: bool,
    /// Ability to present contents to any screen. Only needed to work around broken platform configurations.
    can_present: bool,
    non_coherent_map_mask: wgt::BufferAddress,
    multi_draw_indirect: bool,
    max_draw_indirect_count: u32,

    /// True if this adapter advertises the [`robustBufferAccess`][vrba] feature.
    ///
    /// Note that Vulkan's `robustBufferAccess` is not sufficient to implement
    /// `wgpu_hal`'s guarantee that shaders will not access buffer contents via
    /// a given bindgroup binding outside that binding's [accessible
    /// region][ar]. Enabling `robustBufferAccess` does ensure that
    /// out-of-bounds reads and writes are not undefined behavior (that's good),
    /// but still permits out-of-bounds reads to return data from anywhere
    /// within the buffer, not just the accessible region.
    ///
    /// [ar]: ../struct.BufferBinding.html#accessible-region
    /// [vrba]: https://registry.khronos.org/vulkan/specs/1.3-extensions/html/vkspec.html#features-robustBufferAccess
    robust_buffer_access: bool,

    robust_image_access: bool,

    /// True if this adapter supports the [`VK_EXT_robustness2`] extension's
    /// [`robustBufferAccess2`] feature.
    ///
    /// This is sufficient to implement `wgpu_hal`'s [required bounds-checking][ar] of
    /// shader accesses to buffer contents. If this feature is not available,
    /// this backend must have Naga inject bounds checks in the generated
    /// SPIR-V.
    ///
    /// [`VK_EXT_robustness2`]: https://registry.khronos.org/vulkan/specs/1.3-extensions/man/html/VK_EXT_robustness2.html
    /// [`robustBufferAccess2`]: https://registry.khronos.org/vulkan/specs/1.3-extensions/man/html/VkPhysicalDeviceRobustness2FeaturesEXT.html#features-robustBufferAccess2
    /// [ar]: ../struct.BufferBinding.html#accessible-region
    robust_buffer_access2: bool,

    robust_image_access2: bool,
    zero_initialize_workgroup_memory: bool,
    image_format_list: bool,
    maximum_samplers: u32,

    /// True if this adapter supports the [`VK_KHR_shader_integer_dot_product`] extension
    /// (promoted to Vulkan 1.3).
    ///
    /// This is used to generate optimized code for WGSL's `dot4{I, U}8Packed`.
    ///
    /// [`VK_KHR_shader_integer_dot_product`]: https://registry.khronos.org/vulkan/specs/1.3-extensions/man/html/VK_KHR_shader_integer_dot_product.html
    shader_integer_dot_product: bool,

    /// True if this adapter supports 8-bit integers provided by the
    /// [`VK_KHR_shader_float16_int8`] extension (promoted to Vulkan 1.2).
    ///
    /// Allows shaders to declare the "Int8" capability. Note, however, that this
    /// feature alone allows the use of 8-bit integers "only in the `Private`,
    /// `Workgroup` (for non-Block variables), and `Function` storage classes"
    /// ([see spec]). To use 8-bit integers in the interface storage classes (e.g.,
    /// `StorageBuffer`), you also need to enable the corresponding feature in
    /// `VkPhysicalDevice8BitStorageFeatures` and declare the corresponding SPIR-V
    /// capability (e.g., `StorageBuffer8BitAccess`).
    ///
    /// [`VK_KHR_shader_float16_int8`]: https://registry.khronos.org/vulkan/specs/latest/man/html/VK_KHR_shader_float16_int8.html
    /// [see spec]: https://registry.khronos.org/vulkan/specs/latest/man/html/VkPhysicalDeviceShaderFloat16Int8Features.html#extension-features-shaderInt8
    shader_int8: bool,

    /// This is done to panic before undefined behavior, and is imperfect.
    /// Basically, to allow implementations to emulate mv using instancing, if you
    /// want to draw `n` instances to VR, you must draw `2n` instances, but you
    /// can never draw more than `u32::MAX` instances. Therefore, when drawing
    /// multiview on some vulkan implementations, it might restrict the instance
    /// count, which isn't usually a thing in webgpu. We don't expose this limit
    /// because its strange, i.e. only occurs on certain vulkan implementations
    /// if you are drawing more than 128 million instances. We still want to avoid
    /// undefined behavior in this situation, so we panic if the limit is violated.
    multiview_instance_index_limit: u32,

    /// BufferUsages::ACCELERATION_STRUCTURE_SCRATCH allows usage as a scratch buffer.
    /// Vulkan has no way to specify this as a usage, and it maps to other usages, but
    /// these usages do not have as high of an alignment requirement using the buffer as
    ///  a scratch buffer when building acceleration structures.
    scratch_buffer_alignment: u32,

    /// `get_raytracing_pipeline_group_data` requires both a group count and a data size.
    /// The data size parameter is just this * the group count, so we store this to not
    /// require an unnecessary parameter.
    ray_tracing_pipeline_group_data_size: u32,
}

bitflags::bitflags!(
    /// Workaround flags.
    #[derive(Debug, Copy, Clone, PartialEq, Eq, Hash)]
    pub struct Workarounds: u32 {
        /// Only generate SPIR-V for one entry point at a time.
        const SEPARATE_ENTRY_POINTS = 0x1;
        /// Qualcomm OOMs when there are zero color attachments but a non-null pointer
        /// to a subpass resolve attachment array. This nulls out that pointer in that case.
        const EMPTY_RESOLVE_ATTACHMENT_LISTS = 0x2;
        /// If the following code returns false, then nvidia will end up filling the wrong range.
        ///
        /// ```skip
        /// fn nvidia_succeeds() -> bool {
        ///   # let (copy_length, start_offset) = (0, 0);
        ///     if copy_length >= 4096 {
        ///         if start_offset % 16 != 0 {
        ///             if copy_length == 4096 {
        ///                 return true;
        ///             }
        ///             if copy_length % 16 == 0 {
        ///                 return false;
        ///             }
        ///         }
        ///     }
        ///     true
        /// }
        /// ```
        ///
        /// As such, we need to make sure all calls to vkCmdFillBuffer are aligned to 16 bytes
        /// if they cover a range of 4096 bytes or more.
        const FORCE_FILL_BUFFER_WITH_SIZE_GREATER_4096_ALIGNED_OFFSET_16 = 0x4;
    }
);

#[derive(Clone, Debug, Eq, Hash, PartialEq)]
struct AttachmentKey {
    format: vk::Format,
    layout: vk::ImageLayout,
    ops: crate::AttachmentOps,
}

impl AttachmentKey {
    /// Returns an attachment key for a compatible attachment.
    fn compatible(format: vk::Format, layout: vk::ImageLayout) -> Self {
        Self {
            format,
            layout,
            ops: crate::AttachmentOps::all(),
        }
    }
}

#[derive(Clone, Eq, Hash, PartialEq)]
struct ColorAttachmentKey {
    base: AttachmentKey,
    resolve: Option<AttachmentKey>,
}

#[derive(Clone, Eq, Hash, PartialEq)]
struct DepthStencilAttachmentKey {
    base: AttachmentKey,
    stencil_ops: crate::AttachmentOps,
}

#[derive(Clone, Eq, Default, Hash, PartialEq)]
struct RenderPassKey {
    colors: ArrayVec<Option<ColorAttachmentKey>, { crate::MAX_COLOR_ATTACHMENTS }>,
    depth_stencil: Option<DepthStencilAttachmentKey>,
    sample_count: u32,
    multiview_mask: Option<NonZeroU32>,
}

struct DeviceShared {
    raw: ash::Device,
    family_index: u32,
    queue_index: u32,
    raw_queue: vk::Queue,
    // Vulkan queue handles are externally synchronized. This gate is shared
    // with the shell's generic external-memory bridge, so every queue submit,
    // present, and idle operation has one owner.
    queue_operation_gate: Arc<std::sync::Mutex<()>>,
    instance: Arc<InstanceShared>,
    physical_device: vk::PhysicalDevice,
    enabled_extensions: Vec<&'static CStr>,
    extension_fns: DeviceExtensionFunctions,
    vendor_id: u32,
    pipeline_cache_validation_key: [u8; 16],
    timestamp_period: f32,
    private_caps: PrivateCapabilities,
    workarounds: Workarounds,
    features: wgt::Features,
    render_passes: Mutex<FastHashMap<RenderPassKey, vk::RenderPass>>,
    sampler_cache: Mutex<sampler::SamplerCache>,
    memory_allocations_counter: InternalCounter,

    /// Because we have cached framebuffers which are not deleted from until
    /// the device is destroyed, if the implementation of vulkan re-uses handles
    /// we need some way to differentiate between the old handle and the new handle.
    /// This factory allows us to have a dedicated identity value for each texture.
    texture_identity_factory: ResourceIdentityFactory<vk::Image>,
    /// As above, for texture views.
    texture_view_identity_factory: ResourceIdentityFactory<vk::ImageView>,

    empty_descriptor_set_layout: vk::DescriptorSetLayout,

    drop_guard: Option<crate::DropGuard>,
}

impl Drop for DeviceShared {
    fn drop(&mut self) {
        for &raw in self.render_passes.lock().values() {
            unsafe { self.raw.destroy_render_pass(raw, None) };
        }
        unsafe {
            self.raw
                .destroy_descriptor_set_layout(self.empty_descriptor_set_layout, None)
        };
        if self.drop_guard.is_none() {
            unsafe { self.raw.destroy_device(None) };
        }
    }
}

/// Queue and release ownership for one external timeline semaphore. Odd values
/// are ready work supplied by another API. The event owner supplies one prepared
/// physical copy for an authorized frame; every other edge uses the registered
/// release-only command and leaves the destination unchanged.
pub struct ExternalTimelineQueueSubmission {
    device: Arc<DeviceShared>,
    copy_slot_count: usize,
    release_command_buffer: vk::CommandBuffer,
    timeline: vk::Semaphore,
    submitted_release: AtomicU64,
    /// Exact acquired direct read; offers and eventfd edges own no GPU read.
    acquired_ready: AtomicU64,
    destination_attached: AtomicBool,
    active: AtomicBool,
}

impl fmt::Debug for ExternalTimelineQueueSubmission {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter
            .debug_struct("ExternalTimelineQueueSubmission")
            .field("timeline", &self.timeline)
            .field("copy_slot_count", &self.copy_slot_count)
            .finish_non_exhaustive()
    }
}

/// One shell-prepared command and its original physical destination mailbox.
#[cfg(test)]
#[derive(Clone, Copy, Debug)]
pub struct ExternalTimelineCopy {
    pub slot: usize,
    pub command: vk::CommandBuffer,
}

#[cfg(test)]
impl ExternalTimelineCopy {
    fn validate(self, slot_count: usize) -> Result<Self, vk::Result> {
        if self.slot >= slot_count || self.command == vk::CommandBuffer::null() {
            return Err(vk::Result::ERROR_UNKNOWN);
        }
        Ok(self)
    }
}

/// The exact odd timeline value consumed at the external transfer boundary.
/// `copied_slot` is present only when the destination mailbox was written.
#[derive(Debug)]
pub struct ExternalTimelineSubmittedFrame {
    ready: u64,
    copied_slot: Option<usize>,
}

impl ExternalTimelineSubmittedFrame {
    pub fn ready(&self) -> u64 {
        self.ready
    }

    pub fn copied_slot(&self) -> Option<usize> {
        self.copied_slot
    }
}

fn reconcile_external_timeline_edges(preconsumed: u64, edges: u64) -> (u64, u64) {
    let consumed = preconsumed.min(edges);
    (preconsumed - consumed, edges - consumed)
}

fn plan_external_timeline_edge(
    submitted_release: u64,
    preconsumed_edges: u64,
    edges: u64,
    published_ready: Option<u64>,
    copy_slot: Option<usize>,
    destination_attached: bool,
    observed_timeline: Option<u64>,
) -> Result<(u64, Option<(u64, Option<usize>)>), vk::Result> {
    if submitted_release & 1 != 0 {
        return Err(vk::Result::ERROR_UNKNOWN);
    }
    let (remaining_credits, unconsumed_edges) =
        reconcile_external_timeline_edges(preconsumed_edges, edges);
    if unconsumed_edges == 0 {
        return Ok((remaining_credits, None));
    }
    // One externally-owned image cannot publish a second frame until this
    // submission signals the first frame's even release.
    if unconsumed_edges != 1 {
        return Err(vk::Result::ERROR_UNKNOWN);
    }
    let ready = submitted_release
        .checked_add(1)
        .ok_or(vk::Result::ERROR_UNKNOWN)?;
    let copy = destination_attached
        .then_some(copy_slot)
        .flatten()
        .filter(|_| published_ready == Some(ready));
    let release_authorized = published_ready == Some(ready);
    if copy.is_none() && !release_authorized {
        let observed = observed_timeline.ok_or(vk::Result::ERROR_UNKNOWN)?;
        if observed <= submitted_release {
            return Ok((remaining_credits, None));
        }
        if observed != ready {
            return Err(vk::Result::ERROR_UNKNOWN);
        }
    }
    Ok((remaining_credits, Some((ready, copy))))
}

impl ExternalTimelineQueueSubmission {
    fn timeline_value(&self) -> Result<u64, vk::Result> {
        Ok(match self.device.extension_fns.timeline_semaphore {
            Some(ExtensionFn::Extension(ref extension)) => unsafe {
                extension.get_semaphore_counter_value(self.timeline)
            },
            Some(ExtensionFn::Promoted) => unsafe {
                self.device.raw.get_semaphore_counter_value(self.timeline)
            },
            None => return Err(vk::Result::ERROR_FEATURE_NOT_PRESENT),
        }?)
    }

    fn submit_acquired_locked(
        &self, ready: u64, commands: &[vk::CommandBuffer], release: bool,
    ) -> Result<(), vk::Result> {
        if !self.active.load(Ordering::Acquire) || ready == 0 || ready & 1 == 0
            || commands.is_empty() || commands.contains(&vk::CommandBuffer::null()) {
            return Err(vk::Result::ERROR_UNKNOWN);
        }
        let signals = [self.timeline];
        let waits = [self.timeline];
        let wait_values = [ready];
        let wait_stages = [vk::PipelineStageFlags::ALL_COMMANDS];
        let values = [ready.checked_add(1).ok_or(vk::Result::ERROR_UNKNOWN)?];
        let mut timeline = vk::TimelineSemaphoreSubmitInfo::default().wait_semaphore_values(&wait_values);
        if release { timeline = timeline.signal_semaphore_values(&values); }
        let mut submit = vk::SubmitInfo::default().command_buffers(commands)
            .wait_semaphores(&waits).wait_dst_stage_mask(&wait_stages).push_next(&mut timeline);
        if release { submit = submit.signal_semaphores(&signals); }
        // The shared CPU gate already grants exclusive read custody and the
        // ready value was observed complete. The already-satisfied semaphore
        // wait establishes memory visibility; a counter query alone does not.
        unsafe { self.device.raw.queue_submit(self.device.raw_queue, &[submit], vk::Fence::null())?; }
        if release {
            self.submitted_release.store(values[0], Ordering::Release);
            self.acquired_ready.store(0, Ordering::Release);
        } else {
            self.acquired_ready.store(ready, Ordering::Release);
        }
        Ok(())
    }

    pub fn acquire_completed(
        &self, ready: u64, command: vk::CommandBuffer, copied_slot: Option<usize>,
    ) -> Result<ExternalTimelineSubmittedFrame, vk::Result> {
        let _queue_operation = self.device.queue_operation_gate.lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        if !self.destination_attached.load(Ordering::Acquire)
            || self.acquired_ready.load(Ordering::Acquire) != 0
            || ready <= self.submitted_release.load(Ordering::Acquire)
            || self.timeline_value()? < ready
            || copied_slot.is_some_and(|slot| slot >= self.copy_slot_count) {
            return Err(vk::Result::ERROR_UNKNOWN);
        }
        self.submit_acquired_locked(ready, &[command], copied_slot.is_some())?;
        Ok(ExternalTimelineSubmittedFrame { ready, copied_slot })
    }

    pub fn release_acquired(&self, ready: u64) -> Result<(), vk::Result> {
        let _queue_operation = self.device.queue_operation_gate.lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        if ready == 0 || self.acquired_ready.load(Ordering::Acquire) != ready {
            return Err(vk::Result::ERROR_UNKNOWN);
        }
        self.submit_acquired_locked(ready, &[self.release_command_buffer], true)
    }

    pub fn release_completed(&self, ready: u64, acquire: Option<vk::CommandBuffer>) -> Result<ExternalTimelineSubmittedFrame, vk::Result> {
        let _queue_operation = self.device.queue_operation_gate.lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        if self.acquired_ready.load(Ordering::Acquire) != 0 || self.timeline_value()? < ready {
            return Err(vk::Result::ERROR_UNKNOWN);
        }
        let (_, planned) = plan_external_timeline_edge(
            self.submitted_release.load(Ordering::Acquire), 0, 1, Some(ready), None,
            self.destination_attached.load(Ordering::Acquire), Some(ready))?;
        if planned != Some((ready, None)) {
            return Err(vk::Result::ERROR_UNKNOWN);
        }
        let commands = [acquire.unwrap_or(self.release_command_buffer), self.release_command_buffer];
        self.submit_acquired_locked(ready, &commands[..if acquire.is_some() { 2 } else { 1 }], true)?;
        Ok(ExternalTimelineSubmittedFrame { ready, copied_slot: None })
    }

    /// A single nonblocking observation for effect-only receiver diagnostics.
    /// It neither consumes producer edges nor changes queue ownership.
    pub fn submitted_release_complete(&self, release: u64) -> Result<bool, vk::Result> {
        if release == 0 || release & 1 != 0
            || release > self.submitted_release.load(Ordering::Acquire) {
            return Err(vk::Result::ERROR_UNKNOWN);
        }
        Ok(self.timeline_value()? >= release)
    }

    fn wait_for_submitted_release(&self, timeout_ns: u64) -> Result<(), vk::Result> {
        let release = self.submitted_release.load(Ordering::Acquire);
        if release == 0 {
            return Ok(());
        }
        let semaphores = [self.timeline];
        let values = [release];
        let wait = vk::SemaphoreWaitInfo::default()
            .semaphores(&semaphores)
            .values(&values);
        match self.device.extension_fns.timeline_semaphore {
            Some(ExtensionFn::Extension(ref extension)) => unsafe {
                extension.wait_semaphores(&wait, timeout_ns)
            },
            Some(ExtensionFn::Promoted) => unsafe {
                self.device.raw.wait_semaphores(&wait, timeout_ns)
            },
            None => Err(vk::Result::ERROR_FEATURE_NOT_PRESENT),
        }
    }

    /// Serializes retirement with every queue operation. Retirement uses only
    /// the release command, so cancellation and shutdown cannot overwrite the
    /// last frame whose identity reached the page. A failure is reported once
    /// with its physical release identity; the caller must terminate instead
    /// of continuing destructive cleanup without completion proof.
    pub fn retire(
        &self, timeout_ns: u64,
        fatal_context: impl FnOnce(&mut dyn fmt::Write) -> fmt::Result,
    ) -> Result<(), vk::Result> {
        let result = (|| {
            {
                let _queue_operation = self.device.queue_operation_gate.lock()
                    .unwrap_or_else(|poisoned| poisoned.into_inner());
                if !self.active.load(Ordering::Acquire) { return Ok(()); }
                self.destination_attached.store(false, Ordering::Release);
                let ready = self.acquired_ready.load(Ordering::Acquire);
                if ready != 0 {
                    self.submit_acquired_locked(ready, &[self.release_command_buffer], true)
                        .map_err(|error| ("workspace_retire_submit", error))?;
                }
                self.active.store(false, Ordering::Release);
            }
            self.wait_for_submitted_release(timeout_ns)
                .map_err(|error| ("workspace_retire_wait", error))
        })();
        if let Err((operation, error)) = result {
            report_fatal(operation, format_args!("{error:?}"), |line| {
                fatal_context(line)?;
                write!(line, "vk_device={:?} vk_queue={:?} vk_semaphore={:?} ",
                    self.device.raw.handle(), self.device.raw_queue, self.timeline)?;
                let release = self.submitted_release.load(Ordering::Acquire);
                if release != 0 { write!(line, "timeline_submitted_release={release} ")?; }
                Ok(())
            });
            return Err(error);
        }
        Ok(())
    }

}

#[cfg(test)]
mod external_timeline_submission_tests {
    use super::{plan_external_timeline_edge, reconcile_external_timeline_edges, ExternalTimelineCopy};
    use ash::vk;
    use ash::vk::Handle;

    #[test]
    fn prepared_commands_retain_physical_slots_and_release_only_edges() {
        // Normal and optional commands have different handles but the same
        // physical mailbox identity. HAL never treats the handle as a slot.
        for command in [vk::CommandBuffer::from_raw(11), vk::CommandBuffer::from_raw(29)] {
            let copy = ExternalTimelineCopy { slot: 3, command }.validate(6).unwrap();
            assert_eq!(copy.slot, 3);
            assert_eq!(copy.command, command);
            assert_eq!(plan_external_timeline_edge(0, 0, 1, Some(1), Some(copy.slot), true, None),
                Ok((0, Some((1, Some(3))))));
            assert_eq!(plan_external_timeline_edge(0, 0, 1, Some(1), Some(copy.slot), false, None),
                Ok((0, Some((1, None)))));
            assert_eq!(plan_external_timeline_edge(2, 1, 1, Some(1), Some(copy.slot), false, None),
                Ok((0, None)));
        }
        assert!(ExternalTimelineCopy { slot: 6, command: vk::CommandBuffer::from_raw(11) }.validate(6).is_err());
        assert!(ExternalTimelineCopy { slot: 3, command: vk::CommandBuffer::null() }.validate(6).is_err());
        assert_eq!(plan_external_timeline_edge(0, 0, 1, Some(1), None, true, None),
            Ok((0, Some((1, None)))));
    }

    #[derive(Debug, Eq, PartialEq)]
    struct FrameQueue {
        submitted_release: u64,
        preconsumed_edges: u64,
        destination_attached: bool,
        visible_ready: Option<u64>,
    }

    impl FrameQueue {
        fn attached() -> Self {
            Self {
                submitted_release: 0,
                preconsumed_edges: 0,
                destination_attached: true,
                visible_ready: None,
            }
        }

        fn submit_edges(
            &mut self,
            edges: u64,
            published_ready: Option<u64>,
            copy_slot: Option<usize>,
            observed_timeline: Option<u64>,
        ) -> Result<(), vk::Result> {
            let (remaining_credits, submission) = plan_external_timeline_edge(
                self.submitted_release,
                self.preconsumed_edges,
                edges,
                published_ready,
                copy_slot,
                self.destination_attached,
                observed_timeline,
            )?;
            self.preconsumed_edges = remaining_credits;
            if let Some((ready, copy_slot)) = submission {
                self.submitted_release = ready + 1;
                if copy_slot.is_some() {
                    self.visible_ready = Some(ready);
                }
            }
            Ok(())
        }
    }

    #[test]
    fn retirement_credit_consumes_only_its_later_edge() {
        assert_eq!(reconcile_external_timeline_edges(1, 1), (0, 0));
        assert_eq!(reconcile_external_timeline_edges(0, 1), (0, 1));
        assert_eq!(reconcile_external_timeline_edges(2, 1), (1, 0));
    }

    #[test]
    fn exact_r1_and_r2_identities_replace_the_visible_destination() {
        let mut queue = FrameQueue::attached();
        queue.submit_edges(1, Some(1), Some(0), None).unwrap();
        assert_eq!(queue.visible_ready, Some(1));
        queue.submit_edges(1, Some(3), Some(1), None).unwrap();
        assert_eq!(queue.visible_ready, Some(3));
        assert_eq!(queue.submitted_release, 4);
    }

    #[test]
    fn invalid_and_stale_edges_release_without_changing_r1() {
        let mut queue = FrameQueue::attached();
        queue.submit_edges(1, Some(1), Some(0), None).unwrap();

        // An ordinary page submission has no input to this state machine and
        // therefore cannot advance external progress between publication and
        // dispatcher admission.
        assert_eq!(queue.visible_ready, Some(1));
        assert_eq!(queue.submitted_release, 2);

        queue.submit_edges(1, Some(1), Some(1), Some(2)).unwrap();
        assert_eq!(queue.visible_ready, Some(1));
        assert_eq!(queue.submitted_release, 2);

        queue.submit_edges(1, None, None, Some(3)).unwrap();
        assert_eq!(queue.visible_ready, Some(1));
        assert_eq!(queue.submitted_release, 4);

        queue.submit_edges(1, Some(3), Some(1), Some(5)).unwrap();
        assert_eq!(queue.visible_ready, Some(1));
        assert_eq!(queue.submitted_release, 6);
    }

    #[test]
    fn detach_and_reconnect_cleanup_never_restore_visible_copy_authority() {
        let mut queue = FrameQueue::attached();
        queue.submit_edges(1, Some(1), Some(0), None).unwrap();
        queue.destination_attached = false;
        queue.submit_edges(1, Some(3), Some(1), None).unwrap();
        assert_eq!(queue.visible_ready, Some(1));

        // Detachment observed and released ready=5 before its callback edge
        // became readable.
        queue.submitted_release = 6;
        queue.preconsumed_edges = 1;
        queue.submit_edges(1, Some(5), Some(0), None).unwrap();
        assert_eq!(queue.visible_ready, Some(1));
        assert_eq!(queue.submitted_release, 6);

        queue.submit_edges(1, Some(7), Some(1), None).unwrap();
        assert_eq!(queue.visible_ready, Some(1));
        assert_eq!(queue.submitted_release, 8);

        let mut replacement = FrameQueue::attached();
        replacement.submit_edges(1, Some(1), Some(0), None).unwrap();
        assert_eq!(replacement.visible_ready, Some(1));
        assert_eq!(queue.visible_ready, Some(1));
    }
}

impl DeviceShared {
    fn begin_queue_operation(
        &self,
    ) -> Result<std::sync::MutexGuard<'_, ()>, vk::Result> {
        Ok(self
            .queue_operation_gate
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner()))
    }
}

/// Owned preparation for ordinary and externally backed Vulkan texture images.
/// `image` has no pNext chain; `view_formats` supplies the optional format list.
#[derive(Debug)]
pub struct TextureImageDescriptor {
    pub image: vk::ImageCreateInfo<'static>,
    pub view_formats: Vec<vk::Format>,
}

#[expect(
    missing_debug_implementations,
    reason = "needs work to not be disastrously verbose"
)]
pub struct Device {
    mem_allocator: Mutex<gpu_allocator::vulkan::Allocator>,
    desc_allocator: Mutex<descriptor::DescriptorAllocator>,
    valid_ash_memory_types: u32,
    naga_options: naga::back::spv::Options<'static>,
    #[cfg(feature = "renderdoc")]
    render_doc: crate::auxil::renderdoc::RenderDoc,
    counters: Arc<wgt::HalCounters>,
    shared: Arc<DeviceShared>,
}

impl Drop for Device {
    fn drop(&mut self) {}
}

/// Semaphores for forcing queue submissions to run in order.
///
/// The [`wgpu_hal::Queue`] trait promises that if two calls to [`submit`] are
/// ordered, then the first submission will finish on the GPU before the second
/// submission begins. To get this behavior on Vulkan we need to pass semaphores
/// to [`vkQueueSubmit`] for the commands to wait on before beginning execution,
/// and to signal when their execution is done.
///
/// Normally this can be done with a single semaphore, waited on and then
/// signalled for each submission. At any given time there's exactly one
/// submission that would signal the semaphore, and exactly one waiting on it,
/// as Vulkan requires.
///
/// However, as of Oct 2021, bug [#5508] in the Mesa ANV drivers caused them to
/// hang if we use a single semaphore. The workaround is to alternate between
/// two semaphores. The bug has been fixed in Mesa, but we should probably keep
/// the workaround until, say, Oct 2026.
///
/// [`wgpu_hal::Queue`]: crate::Queue
/// [`submit`]: crate::Queue::submit
/// [`vkQueueSubmit`]: https://registry.khronos.org/vulkan/specs/1.3-extensions/html/vkspec.html#vkQueueSubmit
/// [#5508]: https://gitlab.freedesktop.org/mesa/mesa/-/issues/5508
#[derive(Clone)]
struct RelaySemaphores {
    /// The semaphore the next submission should wait on before beginning
    /// execution on the GPU. This is `None` for the first submission, which
    /// should not wait on anything at all.
    wait: Option<vk::Semaphore>,

    /// The semaphore the next submission should signal when it has finished
    /// execution on the GPU.
    signal: vk::Semaphore,

    /// Prepared second semaphore until the first submission succeeds. Failed
    /// preparation/submission keeps both the current relay state and this spare.
    spare: Option<vk::Semaphore>,
}

impl RelaySemaphores {
    fn new(device: &DeviceShared) -> Result<Self, crate::DeviceError> {
        Ok(Self {
            wait: None,
            signal: device.new_binary_semaphore("RelaySemaphores: 1")?,
            spare: None,
        })
    }

    /// Prepare without advancing the dependency to work that may be rejected.
    fn prepare(&mut self, device: &DeviceShared) -> Result<Self, crate::DeviceError> {
        if self.wait.is_none() && self.spare.is_none() {
            self.spare = Some(device.new_binary_semaphore("RelaySemaphores: 2")?);
        }
        Ok(self.clone())
    }

    /// Called only after Vulkan accepted the submission using the current pair.
    fn advance(&mut self) {
        match self.wait {
            None => {
                self.wait = Some(self.signal);
                self.signal = self.spare.take().expect("relay was prepared");
            }
            Some(ref mut wait) => {
                mem::swap(wait, &mut self.signal);
            }
        }
    }

    /// Destroys the semaphores.
    unsafe fn destroy(&self, device: &ash::Device) {
        unsafe {
            if let Some(wait) = self.wait {
                device.destroy_semaphore(wait, None);
            }
            if let Some(spare) = self.spare {
                device.destroy_semaphore(spare, None);
            }
            device.destroy_semaphore(self.signal, None);
        }
    }
}

pub struct Queue {
    raw: vk::Queue,
    device: Arc<DeviceShared>,
    family_index: u32,
    relay_semaphores: Mutex<RelaySemaphores>,
    signal_semaphores: Arc<Mutex<Vec<Arc<ExternalSignal>>>>,
    wait_semaphores: Mutex<SemaphoreList>,
}

/// Effect-only diagnostics supplied by the external signal's caller. Implementations
/// must gate collection and formatting, and must not affect resource ownership.
pub trait ExternalSignalContext: fmt::Display + Send + Sync {
    fn diagnostics_enabled(&self) -> bool;

    fn observe(
        &self, event: &'static str, device: vk::Device, queue: vk::Queue,
        semaphore: vk::Semaphore, submission: crate::FenceValue,
        signal_count: usize, batch_count: usize,
    );
}

struct ExternalSignal {
    raw: vk::Semaphore,
    device: Arc<DeviceShared>,
    value: Option<u64>,
    timeout_ns: u64,
    context: Box<dyn ExternalSignalContext>,
}

impl fmt::Debug for ExternalSignal {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("ExternalSignal")
            .field("raw", &self.raw)
            .finish_non_exhaustive()
    }
}

impl ExternalSignal {
    fn observe(&self, event: &'static str, submission: crate::FenceValue) {
        if !self.context.diagnostics_enabled() {
            return;
        }
        self.context.observe(event, self.device.raw.handle(), self.device.raw_queue,
            self.raw, submission, 1, 0);
    }

    fn observe_submission(&self, submission: crate::FenceValue, signals: usize, batches: usize) {
        if !self.context.diagnostics_enabled() {
            return;
        }
        self.context.observe("batch_submitted", self.device.raw.handle(), self.device.raw_queue,
            self.raw, submission, signals, batches);
    }

    fn abort(&self, operation: &str, status: fmt::Arguments<'_>, submission: crate::FenceValue) -> ! {
        report_fatal(operation, status, |line|
            write!(line, "{}vk_device={:?} vk_queue={:?} vk_semaphore={:?} submission={submission} ",
                self.context, self.device.raw.handle(), self.device.raw_queue, self.raw));
        std::process::abort();
    }
}

impl Drop for ExternalSignal {
    fn drop(&mut self) {
        // Submitted references are released only by the fence's physical
        // completion path. Neither this owner nor DeviceShared owns that fence.
        unsafe { self.device.raw.destroy_semaphore(self.raw, None) };
        self.observe("retired", 0);
    }
}

/// Canvas custody, independent of the reference held by an actual submission.
/// Dropping an unsent handle cancels that exact pending signal; dropping a
/// submitted handle never submits work or waits for the GPU on the calling thread.
#[derive(Debug)]
pub struct ExternalSignalSemaphore {
    signal: Arc<ExternalSignal>,
    pending: Arc<Mutex<Vec<Arc<ExternalSignal>>>>,
}

impl ExternalSignalSemaphore {
    pub fn as_raw(&self) -> vk::Semaphore {
        self.signal.raw
    }
}

impl Drop for ExternalSignalSemaphore {
    fn drop(&mut self) {
        // Submit holds this lock until custody has moved to the fence. Drop
        // never takes the queue gate, so it cannot invert submit's lock order.
        let cancelled = {
            let mut pending = self.pending.lock();
            pending.iter().position(|signal| Arc::ptr_eq(signal, &self.signal))
                .map(|index| pending.swap_remove(index))
        };
        if cancelled.is_some() {
            self.signal.observe("cancelled", 0);
        }
        self.signal.observe("handle_released", 0);
    }
}

/// Submit external work on the shared queue and establish physical completion
/// within a bounded wait. Failure after submission is terminal: callers must
/// never resume resource cleanup while that work may still be using it.
///
/// # Safety
///
/// The device and queue must be live, `queue_gate` must serialize every operation
/// on this queue, and command buffers and their resources must remain valid.
/// `fatal_context` formats caller-owned identity only after a terminal wait
/// failure; successful and recoverable pre-submission paths do not invoke it.
pub unsafe fn submit_external_commands_and_wait(
    device: &ash::Device,
    queue: vk::Queue,
    queue_gate: &Arc<std::sync::Mutex<()>>,
    command_buffers: &[vk::CommandBuffer],
    timeout_ns: u64,
    fatal_context: impl FnOnce(&mut dyn fmt::Write) -> fmt::Result,
) -> Result<(), vk::Result> {
    let fence = unsafe { device.create_fence(&vk::FenceCreateInfo::default(), None) }?;
    let submission = [vk::SubmitInfo::default().command_buffers(command_buffers)];
    let submit_result = {
        let _serialized = queue_gate.lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        unsafe { device.queue_submit(queue, &submission, fence) }
    };
    if let Err(error) = submit_result {
        unsafe { device.destroy_fence(fence, None) };
        return Err(error);
    }
    if let Err(error) = unsafe { device.wait_for_fences(&[fence], true, timeout_ns) } {
        report_fatal("external_queue_wait", format_args!("{error:?}"), |line| {
            fatal_context(line)?;
            write!(line, "vk_device={:?} vk_queue={queue:?} vk_fence={fence:?} timeout_ns={timeout_ns} ",
                device.handle())
        });
        std::process::abort();
    }
    unsafe { device.destroy_fence(fence, None) };
    Ok(())
}

impl fmt::Debug for Queue {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let Self {
            raw: _,
            device: _,
            family_index,
            relay_semaphores: _,
            signal_semaphores: _,
            wait_semaphores: _,
        } = self;
        f.debug_struct("Queue")
            .field("family_index", family_index)
            .finish_non_exhaustive()
    }
}

impl Queue {
    pub fn as_raw(&self) -> vk::Queue {
        self.raw
    }

    pub fn family_index(&self) -> u32 {
        self.family_index
    }
}

impl Drop for Queue {
    fn drop(&mut self) {
        unsafe { self.relay_semaphores.lock().destroy(&self.device.raw) };
    }
}
#[derive(Debug)]
enum BufferMemoryBacking {
    Managed(gpu_allocator::vulkan::Allocation),
    VulkanMemory {
        memory: vk::DeviceMemory,
        offset: u64,
        size: u64,
    },
}
impl BufferMemoryBacking {
    fn memory(&self) -> vk::DeviceMemory {
        match self {
            Self::Managed(m) => unsafe { m.memory() },
            Self::VulkanMemory { memory, .. } => *memory,
        }
    }
    fn offset(&self) -> u64 {
        match self {
            Self::Managed(m) => m.offset(),
            Self::VulkanMemory { offset, .. } => *offset,
        }
    }
    fn size(&self) -> u64 {
        match self {
            Self::Managed(m) => m.size(),
            Self::VulkanMemory { size, .. } => *size,
        }
    }
}
/// Describes who owns a [`Buffer`]'s `vk::Buffer` handle and its backing memory,
/// and therefore what cleanup is required when the buffer is destroyed.
#[derive(Debug)]
enum BufferOwnership {
    /// wgpu-hal owns the `vk::Buffer` and its backing memory. On cleanup the buffer
    /// handle is destroyed and the memory is released.
    Managed(Mutex<BufferMemoryBacking>),
    /// wgpu-hal owns the `vk::Buffer` handle but the backing memory is kept alive
    /// by the caller. On cleanup only the buffer handle is destroyed.
    RawHandle,
    /// Caller owns the `vk::Buffer` and its backing memory. On cleanup the
    /// [`crate::DropGuard`] runs the caller's cleanup callback and wgpu-hal touches
    /// neither the handle nor the memory.
    External(crate::DropGuard),
}

#[derive(Debug)]
pub struct Buffer {
    raw: vk::Buffer,
    // The external allocation may be dedicated to the full VkBuffer.
    // Only this checked range participates in descriptor and barrier setup.
    external_slice: Option<(u64,u64)>,

    ownership: BufferOwnership,
}
impl Buffer {
    /// # Safety
    /// Caller owns an initialized, storage-aligned read-only subrange and
    /// keeps the complete allocation alive until all submitted reads retire.
    pub unsafe fn from_external_storage_range(
        vk_buffer: vk::Buffer, offset:u64, bytes:u64, drop_callback:crate::DropCallback,
    ) -> Self {
        let mut buffer=unsafe { Self::from_raw_externally_owned(vk_buffer,drop_callback) };
        buffer.external_slice=Some((offset,bytes));
        buffer
    }

    /// # Safety
    ///
    /// - `vk_buffer`'s memory must be managed by the caller
    /// - Externally imported buffers can't be mapped by `wgpu`
    pub unsafe fn from_raw(vk_buffer: vk::Buffer) -> Self {
        Self {
            raw: vk_buffer,
            external_slice: None,
            ownership: BufferOwnership::RawHandle,
        }
    }

    /// # Safety
    /// - `vk_buffer` must outlive the returned `Buffer`.
    /// - wgpu-hal will NOT call `vkDestroyBuffer`; the caller remains responsible for the buffer handle's destruction.
    ///   The `drop_callback` runs when the `Buffer` drops and may be used to release caller-side bookkeeping.
    /// - Externally imported buffers can't be mapped by `wgpu`.
    pub unsafe fn from_raw_externally_owned(
        vk_buffer: vk::Buffer,
        drop_callback: crate::DropCallback,
    ) -> Self {
        Self {
            raw: vk_buffer,
            external_slice: None,
            ownership: BufferOwnership::External(crate::DropGuard::new(drop_callback)),
        }
    }

    /// # Safety
    /// - We will use this buffer and the buffer's backing memory range as if we have exclusive ownership over it, until the wgpu resource is dropped and the wgpu-hal object is cleaned up
    /// - Externally imported buffers can't be mapped by `wgpu`
    /// - `offset` and `size` must be valid with the allocation of `memory`
    pub unsafe fn from_raw_managed(
        vk_buffer: vk::Buffer,
        memory: vk::DeviceMemory,
        offset: u64,
        size: u64,
    ) -> Self {
        Self {
            raw: vk_buffer,
            external_slice: None,
            ownership: BufferOwnership::Managed(Mutex::new(BufferMemoryBacking::VulkanMemory {
                memory,
                offset,
                size,
            })),
        }
    }

    /// # Safety
    /// - The buffer handle must not be manually destroyed
    pub unsafe fn raw_handle(&self) -> vk::Buffer {
        self.raw
    }
}

impl crate::DynBuffer for Buffer {}

#[derive(Debug)]
pub struct AccelerationStructure {
    raw: vk::AccelerationStructureKHR,
    buffer: vk::Buffer,
    allocation: gpu_allocator::vulkan::Allocation,
    compacted_size_query: Option<vk::QueryPool>,
}

impl crate::DynAccelerationStructure for AccelerationStructure {}

#[derive(Debug)]
pub enum TextureMemory {
    Allocation(gpu_allocator::vulkan::Allocation),

    Dedicated(vk::DeviceMemory),

    External,
}

#[derive(Debug)]
pub struct Texture {
    raw: vk::Image,
    memory: TextureMemory,
    format: wgt::TextureFormat,
    copy_size: crate::CopyExtent,
    identity: ResourceIdentity<vk::Image>,
    external_layout: Option<vk::ImageLayout>,
    initial_alias_usage: wgt::TextureUses,

    drop_guard: Option<crate::DropGuard>,
}

impl crate::DynTexture for Texture {}

impl Texture {
    /// Order initialization after earlier accesses through an alias of this
    /// image's backing memory, even though this image starts in UNDEFINED.
    ///
    /// # Safety
    /// `usage` must cover every earlier alias access on this queue. The caller
    /// must separately settle external users and prevent concurrent alias use.
    pub unsafe fn set_initial_alias_usage(&mut self, usage: wgt::TextureUses) {
        self.initial_alias_usage = usage;
    }

    /// Preserve the layout negotiated for an externally owned sampled image.
    ///
    /// # Safety
    /// The image must already contain initialized pixels in GENERAL, and its
    /// importer must hold external ownership through every encoded use.
    pub unsafe fn use_external_general_layout(&mut self) {
        assert!(matches!(self.memory, TextureMemory::External));
        self.external_layout = Some(vk::ImageLayout::GENERAL);
    }

    /// # Safety
    ///
    /// - The image handle must not be manually destroyed
    pub unsafe fn raw_handle(&self) -> vk::Image {
        self.raw
    }

    /// # Safety
    ///
    /// - The caller must not free the `vk::DeviceMemory` or
    ///   `gpu_alloc::MemoryBlock` in the returned `TextureMemory`.
    pub unsafe fn memory(&self) -> &TextureMemory {
        &self.memory
    }
}

#[derive(Debug)]
pub struct TextureView {
    raw_texture: vk::Image,
    raw: vk::ImageView,
    _layers: NonZeroU32,
    format: wgt::TextureFormat,
    raw_format: vk::Format,
    base_mip_level: u32,
    dimension: wgt::TextureViewDimension,
    texture_identity: ResourceIdentity<vk::Image>,
    view_identity: ResourceIdentity<vk::ImageView>,
    external_layout: Option<vk::ImageLayout>,
}

impl crate::DynTextureView for TextureView {}

impl TextureView {
    /// # Safety
    ///
    /// - The image view handle must not be manually destroyed
    pub unsafe fn raw_handle(&self) -> vk::ImageView {
        self.raw
    }

    /// Returns the raw texture view, along with its identity.
    fn identified_raw_view(&self) -> IdentifiedTextureView {
        IdentifiedTextureView {
            raw: self.raw,
            identity: self.view_identity,
        }
    }
}

#[derive(Debug)]
pub struct Sampler {
    raw: vk::Sampler,
    create_info: vk::SamplerCreateInfo<'static>,
}

impl crate::DynSampler for Sampler {}

/// Information about a binding within a specific BindGroupLayout / BindGroup.
/// This will be used to construct a [`naga::back::spv::BindingInfo`], where
/// the descriptor set value will be taken from the index of the group.
#[derive(Copy, Clone, Debug)]
struct BindingInfo {
    binding: u32,
    binding_array_size: Option<NonZeroU32>,
}

#[derive(Debug)]
pub struct BindGroupLayout {
    raw: vk::DescriptorSetLayout,
    desc_count: descriptor::DescriptorCounts,
    /// Sorted list of entries.
    entries: Box<[wgt::BindGroupLayoutEntry]>,
    /// Map of original binding index to remapped binding index and optional
    /// array size.
    binding_map: Vec<(u32, BindingInfo)>,
    contains_binding_arrays: bool,
}

impl crate::DynBindGroupLayout for BindGroupLayout {}

#[derive(Debug)]
pub struct PipelineLayout {
    raw: vk::PipelineLayout,
    binding_map: naga::back::spv::BindingMap,
}

impl crate::DynPipelineLayout for PipelineLayout {}

#[derive(Debug)]
pub struct BindGroup {
    set: descriptor::DescriptorSet,
}

impl crate::DynBindGroup for BindGroup {}

/// Miscellaneous allocation recycling pool for `CommandAllocator`.
#[derive(Default)]
struct Temp {
    marker: Vec<u8>,
    buffer_barriers: Vec<vk::BufferMemoryBarrier<'static>>,
    image_barriers: Vec<vk::ImageMemoryBarrier<'static>>,
}

impl Temp {
    fn clear(&mut self) {
        self.marker.clear();
        self.buffer_barriers.clear();
        self.image_barriers.clear();
    }

    fn make_c_str(&mut self, name: &str) -> &CStr {
        self.marker.clear();
        self.marker.extend_from_slice(name.as_bytes());
        self.marker.push(0);
        unsafe { CStr::from_bytes_with_nul_unchecked(&self.marker) }
    }
}

/// Generates unique IDs for each resource of type `T`.
///
/// Because vk handles are not permanently unique, this
/// provides a way to generate unique IDs for each resource.
struct ResourceIdentityFactory<T> {
    #[cfg(not(target_has_atomic = "64"))]
    next_id: Mutex<u64>,
    #[cfg(target_has_atomic = "64")]
    next_id: AtomicU64,
    _phantom: PhantomData<T>,
}

impl<T> ResourceIdentityFactory<T> {
    fn new() -> Self {
        Self {
            #[cfg(not(target_has_atomic = "64"))]
            next_id: Mutex::new(0),
            #[cfg(target_has_atomic = "64")]
            next_id: AtomicU64::new(0),
            _phantom: PhantomData,
        }
    }

    /// Returns a new unique ID for a resource of type `T`.
    fn next(&self) -> ResourceIdentity<T> {
        #[cfg(not(target_has_atomic = "64"))]
        {
            let mut next_id = self.next_id.lock();
            let id = *next_id;
            *next_id += 1;
            ResourceIdentity {
                id,
                _phantom: PhantomData,
            }
        }

        #[cfg(target_has_atomic = "64")]
        ResourceIdentity {
            id: self
                .next_id
                .fetch_add(1, Ordering::Relaxed),
            _phantom: PhantomData,
        }
    }
}

/// A unique identifier for a resource of type `T`.
///
/// This is used as a hashable key for resources, which
/// is permanently unique through the lifetime of the program.
#[derive(Debug, Copy, Clone, Eq, Hash, PartialEq)]
struct ResourceIdentity<T> {
    id: u64,
    _phantom: PhantomData<T>,
}

#[derive(Clone, Eq, Hash, PartialEq)]
struct FramebufferKey {
    raw_pass: vk::RenderPass,
    /// Because this is used as a key in a hash map, we need to include the identity
    /// so that this hashes differently, even if the ImageView handles are the same
    /// between different views.
    attachment_identities: ArrayVec<ResourceIdentity<vk::ImageView>, { MAX_TOTAL_ATTACHMENTS }>,
    /// While this is redundant for calculating the hash, we need access to an array
    /// of all the raw ImageViews when we are creating the actual framebuffer,
    /// so we store this here.
    attachment_views: ArrayVec<vk::ImageView, { MAX_TOTAL_ATTACHMENTS }>,
    extent: wgt::Extent3d,
}

impl FramebufferKey {
    fn push_view(&mut self, view: IdentifiedTextureView) {
        self.attachment_identities.push(view.identity);
        self.attachment_views.push(view.raw);
    }
}

/// A texture view paired with its identity.
#[derive(Copy, Clone)]
struct IdentifiedTextureView {
    raw: vk::ImageView,
    identity: ResourceIdentity<vk::ImageView>,
}

#[derive(Clone, Eq, Hash, PartialEq)]
struct TempTextureViewKey {
    texture: vk::Image,
    /// As this is used in a hashmap, we need to
    /// include the identity so that this hashes differently,
    /// even if the Image handles are the same between different images.
    texture_identity: ResourceIdentity<vk::Image>,
    format: vk::Format,
    mip_level: u32,
    depth_slice: u32,
}

pub struct CommandEncoder {
    raw: vk::CommandPool,
    device: Arc<DeviceShared>,

    /// The current command buffer, if `self` is in the ["recording"]
    /// state.
    ///
    /// ["recording"]: crate::CommandEncoder
    ///
    /// If non-`null`, the buffer is in the Vulkan "recording" state.
    active: vk::CommandBuffer,

    /// What kind of pass we are currently within: compute or render.
    bind_point: vk::PipelineBindPoint,

    /// Allocation recycling pool for this encoder.
    temp: Temp,

    /// A pool of available command buffers.
    ///
    /// These are all in the Vulkan "initial" state.
    free: Vec<vk::CommandBuffer>,

    /// A pool of discarded command buffers.
    ///
    /// These could be in any Vulkan state except "pending".
    discarded: Vec<vk::CommandBuffer>,

    /// If this is true, the active renderpass enabled a debug span,
    /// and needs to be disabled on renderpass close.
    rpass_debug_marker_active: bool,

    /// If set, the end of the next render/compute pass will write a timestamp at
    /// the given pool & location.
    end_of_pass_timer_query: Option<(vk::QueryPool, u32)>,

    framebuffers: FastHashMap<FramebufferKey, vk::Framebuffer>,
    temp_texture_views: FastHashMap<TempTextureViewKey, IdentifiedTextureView>,

    counters: Arc<wgt::HalCounters>,

    current_pipeline_is_multiview: bool,
}

impl Drop for CommandEncoder {
    fn drop(&mut self) {
        unsafe {
            self.device.raw.destroy_command_pool(self.raw, None);
        }

        for (_, fb) in self.framebuffers.drain() {
            unsafe { self.device.raw.destroy_framebuffer(fb, None) };
        }

        for (_, view) in self.temp_texture_views.drain() {
            unsafe { self.device.raw.destroy_image_view(view.raw, None) };
        }

        self.counters.command_encoders.sub(1);
    }
}

impl CommandEncoder {
    /// # Safety
    ///
    /// - The command buffer handle must not be manually destroyed
    pub unsafe fn raw_handle(&self) -> vk::CommandBuffer {
        self.active
    }
}

impl fmt::Debug for CommandEncoder {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("CommandEncoder")
            .field("raw", &self.raw)
            .finish()
    }
}

#[derive(Debug)]
pub struct CommandBuffer {
    raw: vk::CommandBuffer,
}

impl crate::DynCommandBuffer for CommandBuffer {}

#[derive(Debug)]
pub enum ShaderModule {
    Raw(vk::ShaderModule),
    Intermediate {
        naga_shader: crate::NagaShader,
        runtime_checks: wgt::ShaderRuntimeChecks,
    },
}

impl crate::DynShaderModule for ShaderModule {}

#[derive(Debug)]
pub struct RenderPipeline {
    raw: vk::Pipeline,
    is_multiview: bool,
}

impl crate::DynRenderPipeline for RenderPipeline {}

#[derive(Debug)]
pub struct ComputePipeline {
    raw: vk::Pipeline,
}

impl crate::DynComputePipeline for ComputePipeline {}

#[derive(Debug)]
pub struct RayTracingPipeline {
    raw: vk::Pipeline,
}

impl crate::DynRayTracingPipeline for RayTracingPipeline {}

#[derive(Debug)]
pub struct PipelineCache {
    raw: vk::PipelineCache,
}

impl crate::DynPipelineCache for PipelineCache {}

#[derive(Debug)]
pub struct QuerySet {
    raw: vk::QueryPool,
}

impl crate::DynQuerySet for QuerySet {}

/// The [`Api::Fence`] type for [`vulkan::Api`].
///
/// This is an `enum` because there are two possible implementations of
/// `wgpu-hal` fences on Vulkan: Vulkan fences, which work on any version of
/// Vulkan, and Vulkan timeline semaphores, which are easier and cheaper but
/// require non-1.0 features.
///
/// [`Device::create_fence`] uses a Vulkan timeline semaphore if
/// [`VK_KHR_timeline_semaphore`] is available and enabled, and a [`FencePool`]
/// otherwise.
///
/// [`Api::Fence`]: crate::Api::Fence
/// [`vulkan::Api`]: Api
/// [`Device::create_fence`]: crate::Device::create_fence
/// [`VK_KHR_timeline_semaphore`]: https://registry.khronos.org/vulkan/specs/1.3-extensions/html/vkspec.html#VK_KHR_timeline_semaphore
/// [`FencePool`]: FencePool
#[derive(Debug)]
pub struct Fence {
    raw: FenceKind,
    /// One entry per admitted signal, in successful submission order. Capacity
    /// is reused as completed entries leave the front; this owns no queue/core
    /// device and therefore cannot form a device/fence ownership cycle.
    external_signals: Mutex<VecDeque<(crate::FenceValue, Arc<ExternalSignal>)>>,
}

#[derive(Debug)]
enum FenceKind {
    /// A Vulkan [timeline semaphore].
    ///
    /// These are simpler to use than Vulkan fences, since timeline semaphores
    /// work exactly the way [`wpgu_hal::Api::Fence`] is specified to work.
    ///
    /// [timeline semaphore]: https://registry.khronos.org/vulkan/specs/1.3-extensions/html/vkspec.html#synchronization-semaphores
    /// [`wpgu_hal::Api::Fence`]: crate::Api::Fence
    TimelineSemaphore(vk::Semaphore),

    /// A collection of Vulkan [fence]s, each associated with a [`FenceValue`].
    ///
    /// The effective [`FenceValue`] of this variant is the greater of
    /// `last_completed` and the maximum value associated with a signalled fence
    /// in `active`.
    ///
    /// Fences are available in all versions of Vulkan, but since they only have
    /// two states, "signaled" and "unsignaled", we need to use a separate fence
    /// for each queue submission we might want to wait for, and remember which
    /// [`FenceValue`] each one represents.
    ///
    /// One should keep the fence pool read while there are any references to the
    /// fences inside of them. This ensures there are no race conditions when
    /// resetting the fences
    ///
    /// [fence]: https://registry.khronos.org/vulkan/specs/1.3-extensions/html/vkspec.html#synchronization-fences
    /// [`FenceValue`]: crate::FenceValue
    FencePool(RwLock<FencePool>),
}

/// A shared fence type. The arc is expect to have a ref-count of one once a function has finished being called
///
/// A fence should have access synchronised as fence resetting might happen at any point. Resetting checks the ref-count
/// of the fence, so instead of copying the fence, it should have its `Arc` container cloned which shows not to reset
/// this fence as it is being used.
pub(super) type SynchronizedFence = Arc<vk::Fence>;

#[derive(Debug)]
pub struct FencePool {
    last_completed: crate::FenceValue,
    /// The pending fence values have to be ascending.
    active: Vec<(crate::FenceValue, SynchronizedFence)>,
    free: Vec<vk::Fence>,
}

impl crate::DynFence for Fence {}

impl Fence {
    fn new(raw: FenceKind) -> Self {
        Self { raw, external_signals: Mutex::new(VecDeque::new()) }
    }

    fn retire_external_signals(&self, completed: crate::FenceValue) {
        loop {
            let retired = {
                let mut signals = self.external_signals.lock();
                if signals.front().is_some_and(|(value, _)| *value <= completed) {
                    signals.pop_front()
                } else {
                    None
                }
            };
            let Some((submission, signal)) = retired else { break };
            // Neither destruction nor the diagnostic sink runs under the
            // retirement lock. Only a queried/waited physical fence reaches here.
            signal.observe("completed", submission);
        }
    }

    fn last_external_signal(&self) -> Option<(crate::FenceValue, Arc<ExternalSignal>)> {
        self.external_signals.lock().back().cloned()
    }

    /// Return the highest [`FenceValue`] among the signalled fences in `active`.
    ///
    /// As an optimization, assume that we already know that the fence has
    /// reached `last_completed`, and don't bother checking fences whose values
    /// are less than that: those fences remain in the `active` array only
    /// because we haven't called `maintain` yet to clean them up.
    ///
    /// [`FenceValue`]: crate::FenceValue
    fn check_active(
        device: &ash::Device,
        mut last_completed: crate::FenceValue,
        active: &[(crate::FenceValue, SynchronizedFence)],
    ) -> Result<crate::FenceValue, crate::DeviceError> {
        for &(value, ref raw) in active.iter() {
            unsafe {
                if value > last_completed
                    && device
                        .get_fence_status(**raw)
                        .map_err(map_host_device_oom_and_lost_err)?
                {
                    last_completed = value;
                }
            }
        }
        Ok(last_completed)
    }

    /// Return the highest signalled [`FenceValue`] for `self`.
    ///
    /// [`FenceValue`]: crate::FenceValue
    fn get_latest(
        &self,
        device: &ash::Device,
        extension: Option<&ExtensionFn<khr::timeline_semaphore::Device>>,
    ) -> Result<crate::FenceValue, crate::DeviceError> {
        let completed = match self.raw {
            FenceKind::TimelineSemaphore(raw) => unsafe {
                Ok(match *extension.unwrap() {
                    ExtensionFn::Extension(ref ext) => ext
                        .get_semaphore_counter_value(raw)
                        .map_err(map_host_device_oom_and_lost_err)?,
                    ExtensionFn::Promoted => device
                        .get_semaphore_counter_value(raw)
                        .map_err(map_host_device_oom_and_lost_err)?,
                })
            },
            FenceKind::FencePool(ref pool) => {
                let FencePool {
                    last_completed,
                    ref active,
                    free: _,
                } = *pool.read();
                Self::check_active(device, last_completed, active)
            }
        }?;
        self.retire_external_signals(completed);
        Ok(completed)
    }

    /// Trim the internal state of this [`Fence`].
    ///
    /// This function has no externally visible effect, but you should call it
    /// periodically to keep this fence's resource consumption under control.
    ///
    /// For fences using the [`FencePool`] implementation, this function
    /// recycles fences that have been signaled. If you don't call this,
    /// [`Queue::submit`] will just keep allocating a new Vulkan fence every
    /// time it's called.
    ///
    /// [`FencePool`]: FencePool
    /// [`Queue::submit`]: crate::Queue::submit
    fn maintain(&self, device: &ash::Device) -> Result<(), crate::DeviceError> {
        match self.raw {
            FenceKind::TimelineSemaphore(_) => {}
            FenceKind::FencePool(ref pool) => {
                let FencePool {
                    ref mut last_completed,
                    ref mut active,
                    ref mut free,
                } = *pool.write();

                let base_free = free.len();
                let latest = Self::check_active(device, *last_completed, active)?;

                active.retain_mut(|&mut (value, ref mut fence)| {
                    if value > latest {
                        true
                    } else if let Some(fence) = Arc::get_mut(fence) {
                        free.push(*fence);
                        false
                    } else {
                        true
                    }
                });

                if free.len() != base_free {
                    unsafe { device.reset_fences(&free[base_free..]) }
                        .map_err(map_device_oom_err)?
                }
                *last_completed = latest;
            }
        }
        Ok(())
    }
}

impl crate::Queue for Queue {
    type A = Api;

    unsafe fn submit(
        &self,
        command_buffers: &[&CommandBuffer],
        surface_textures: &[&SurfaceTexture],
        (signal_fence, signal_value): (&Fence, crate::FenceValue),
    ) -> Result<(), crate::DeviceError> {
        let _queue_operation = self
            .device
            .begin_queue_operation()
            .map_err(map_host_device_oom_and_lost_err)?;
        let mut fence_raw = vk::Fence::null();

        let mut wait_semaphores = SemaphoreList::new(SemaphoreListMode::Wait);
        let mut signal_semaphores = SemaphoreList::new(SemaphoreListMode::Signal);

        debug_assert!(
            {
                let mut check = HashSet::with_capacity(surface_textures.len());
                for st in surface_textures {
                    let ptr: *const () = <*const _>::cast(&*st.metadata);
                    check.insert(ptr as usize);
                }
                check.len() == surface_textures.len()
            },
            "More than one surface texture is being used from the same swapchain. This will cause a deadlock in release."
        );

        let locked_swapchain_semaphores = surface_textures
            .iter()
            .map(|st| st.metadata.get_semaphore_guard())
            .collect::<Vec<_>>();

        for mut semaphores in locked_swapchain_semaphores {
            semaphores.set_used_fence_value(signal_value);

            if let Some(sem) = semaphores.get_acquire_wait_semaphore() {
                wait_semaphores.push_wait(sem, vk::PipelineStageFlags::TOP_OF_PIPE);
            }

            let signal_semaphore = semaphores.get_submit_signal_semaphore(&self.device)?;
            signal_semaphores.push_signal(signal_semaphore);
        }

        let mut wait_guard = self.wait_semaphores.lock();
        if !wait_guard.is_empty() {
            wait_semaphores.append(&mut wait_guard);
        }

        let semaphore_state = self.relay_semaphores.lock().prepare(&self.device)?;

        if let Some(sem) = semaphore_state.wait {
            wait_semaphores.push_wait(
                SemaphoreType::Binary(sem),
                vk::PipelineStageFlags::TOP_OF_PIPE,
            );
        }

        signal_semaphores.push_signal(SemaphoreType::Binary(semaphore_state.signal));

        signal_fence.maintain(&self.device.raw)?;
        let mut pending_signals = self.signal_semaphores.lock();
        let mut completion_semaphore = None;
        let shared_fence = match signal_fence.raw {
            FenceKind::TimelineSemaphore(raw) => {
                if pending_signals.is_empty() {
                    signal_semaphores.push_signal(SemaphoreType::Timeline(raw, signal_value));
                } else {
                    completion_semaphore = Some(raw);
                }
                None
            }
            FenceKind::FencePool(ref pool) => {
                let FencePool {
                    ref mut free,
                    ..
                } = *pool.write();
                let shared_fence = match free.pop() {
                    Some(raw) => Arc::new(raw),
                    None => unsafe {
                        let fence = self
                            .device
                            .raw
                            .create_fence(&vk::FenceCreateInfo::default(), None)
                            .map_err(map_host_device_oom_err)?;
                        Arc::new(fence)
                    },
                };
                fence_raw = *shared_fence;
                Some(shared_fence)
            }
        };

        // Keep unsent owners in the pending list through every fallible setup
        // step. Cancellation serializes here, without acquiring the queue gate.
        for signal in pending_signals.iter() {
            signal_semaphores.push_signal(match signal.value {
                Some(value) => SemaphoreType::Timeline(signal.raw, value),
                None => SemaphoreType::Binary(signal.raw),
            });
        }
        let mut submitted_signals = signal_fence.external_signals.lock();
        submitted_signals.reserve(pending_signals.len());

        let vk_cmd_buffers = command_buffers
            .iter()
            .map(|cmd| cmd.raw)
            .collect::<Vec<_>>();

        let mut vk_info = vk::SubmitInfo::default().command_buffers(&vk_cmd_buffers);
        let mut vk_timeline_info = mem::MaybeUninit::uninit();
        vk_info = SemaphoreList::add_to_submit(
            &mut wait_semaphores,
            &mut signal_semaphores,
            vk_info,
            &mut vk_timeline_info,
        );

        // Signals in one VkSubmitInfo are unordered relative to one another.
        // Put the existing core timeline signal after the exported signals in
        // the same queue-submit call, making its value proof that they finished.
        // A VkFence already signals after every semaphore in the call.
        let completion_semaphores = [completion_semaphore.unwrap_or(vk::Semaphore::null())];
        let completion_values = [signal_value];
        let mut completion_timeline = vk::TimelineSemaphoreSubmitInfo::default()
            .signal_semaphore_values(&completion_values);
        let completion_info = vk::SubmitInfo::default()
            .signal_semaphores(&completion_semaphores)
            .push_next(&mut completion_timeline);
        let vk_infos = [vk_info, completion_info];
        let info_count = if completion_semaphore.is_some() { 2 } else { 1 };
        let result = unsafe {
            self.device
                .raw
                .queue_submit(self.raw, &vk_infos[..info_count], fence_raw)
        };
        if let Err(error) = result {
            if !matches!(error, vk::Result::ERROR_OUT_OF_HOST_MEMORY | vk::Result::ERROR_OUT_OF_DEVICE_MEMORY) {
                if let Some(signal) = pending_signals.first() {
                    // Only OOM guarantees Vulkan left the submitted operations
                    // untouched. Device loss/unknown status cannot cancel custody.
                    signal.abort("external_signal_submit", format_args!("{error:?}"), signal_value);
                }
            }
            if let (FenceKind::FencePool(pool), Some(fence)) = (&signal_fence.raw, shared_fence) {
                pool.write().free.push(*fence);
            }
            return Err(map_host_device_oom_and_lost_err(error));
        }

        // Publish only actual Vk success. The retirement lock spans submit and
        // transfer so a concurrent completion query cannot miss a finished batch.
        if let Some(signal) = pending_signals.first() {
            signal.observe_submission(signal_value, pending_signals.len(), info_count);
        }
        for signal in pending_signals.drain(..) {
            signal.observe("submitted", signal_value);
            submitted_signals.push_back((signal_value, signal));
        }
        if let (FenceKind::FencePool(pool), Some(fence)) = (&signal_fence.raw, shared_fence) {
            pool.write().active.push((signal_value, fence));
        }
        self.relay_semaphores.lock().advance();
        Ok(())
    }

    unsafe fn present(
        &self,
        surface: &Surface,
        texture: SurfaceTexture,
    ) -> Result<(), crate::SurfaceError> {
        // Configure and unconfigure already hold the swapchain lock while they
        // enter queue-gated release. Use the same order here so present cannot
        // invert those two ownership locks.
        let mut swapchain = surface.swapchain.write();
        let _queue_operation = self
            .device
            .begin_queue_operation()
            .map_err(|error| match error {
                vk::Result::ERROR_DEVICE_LOST => crate::SurfaceError::Lost,
                _ => crate::SurfaceError::Other("external queue submission failed"),
            })?;
        unsafe { swapchain.as_mut().unwrap().present(self, texture) }
    }

    unsafe fn get_timestamp_period(&self) -> f32 {
        self.device.timestamp_period
    }

    unsafe fn wait_for_idle(&self) -> Result<(), crate::DeviceError> {
        let _queue_operation = self
            .device
            .begin_queue_operation()
            .map_err(map_host_device_oom_and_lost_err)?;
        unsafe { self.device.raw.queue_wait_idle(self.raw) }
            .map_err(map_host_device_oom_and_lost_err)
    }
}

impl Queue {
    pub fn raw_device(&self) -> &ash::Device {
        &self.device.raw
    }

    pub fn queue_operation_gate(&self) -> Arc<std::sync::Mutex<()>> {
        Arc::clone(&self.device.queue_operation_gate)
    }

    /// Take ownership of an external semaphore and signal it on the next submit.
    /// Caller identity is retained without formatting for fatal and opt-in diagnostics.
    ///
    /// # Safety
    ///
    /// `semaphore` must belong to this device. The returned handle and submission
    /// fence share its sole Vulkan owner; callers must not submit other operations
    /// using this handle.
    pub unsafe fn own_signal_semaphore<C: ExternalSignalContext + 'static>(
        &self, semaphore: vk::Semaphore, semaphore_value: Option<u64>, timeout_ns: u64,
        fatal_context: C,
    ) -> ExternalSignalSemaphore {
        let signal = Arc::new(ExternalSignal {
            raw: semaphore,
            device: Arc::clone(&self.device),
            value: semaphore_value,
            timeout_ns,
            context: Box::new(fatal_context),
        });
        signal.observe("created", 0);
        self.signal_semaphores.lock().push(Arc::clone(&signal));
        ExternalSignalSemaphore {
            signal,
            pending: Arc::clone(&self.signal_semaphores),
        }
    }

    /// Stage a semaphore wait on the next [`crate::Queue::submit`] call.
    ///
    /// `semaphore_value` selects the kind of payload the wait targets:
    ///
    /// - `Some(value)` - wait until `semaphore` (a timeline semaphore) has been signalled to at least `value`.
    /// - `None` - wait on a binary semaphore signal.
    ///
    /// `stage` is the pipeline stage at which the wait blocks downstream
    /// work (e.g. `vk::PipelineStageFlags::TOP_OF_PIPE` to gate the
    /// entire submission, or a more specific stage when only that stage
    /// reads the synchronised resource).
    pub fn add_wait_semaphore(
        &self,
        semaphore: vk::Semaphore,
        semaphore_value: Option<u64>,
        stage: vk::PipelineStageFlags,
    ) {
        let mut guard = self.wait_semaphores.lock();
        if let Some(value) = semaphore_value {
            guard.push_wait(SemaphoreType::Timeline(semaphore, value), stage);
        } else {
            guard.push_wait(SemaphoreType::Binary(semaphore), stage);
        }
    }

    /// Remove `semaphore` from the pending wait list if it is still present.
    ///
    /// Returns `true` if the semaphore was found and removed. If the submit
    /// already consumed it, this is a no-op that returns `false`.
    pub fn remove_wait_semaphore(&self, semaphore: vk::Semaphore) -> bool {
        self.wait_semaphores.lock().remove(semaphore)
    }
}

/// Maps
///
/// - VK_ERROR_OUT_OF_HOST_MEMORY
/// - VK_ERROR_OUT_OF_DEVICE_MEMORY
fn map_host_device_oom_err(err: vk::Result) -> crate::DeviceError {
    match err {
        vk::Result::ERROR_OUT_OF_HOST_MEMORY | vk::Result::ERROR_OUT_OF_DEVICE_MEMORY => {
            get_oom_err(err)
        }
        e => get_unexpected_err(e),
    }
}

/// Maps
///
/// - VK_ERROR_OUT_OF_HOST_MEMORY
/// - VK_ERROR_OUT_OF_DEVICE_MEMORY
/// - VK_ERROR_DEVICE_LOST
fn map_host_device_oom_and_lost_err(err: vk::Result) -> crate::DeviceError {
    match err {
        vk::Result::ERROR_DEVICE_LOST => get_lost_err(),
        other => map_host_device_oom_err(other),
    }
}

/// Maps
///
/// - VK_ERROR_OUT_OF_HOST_MEMORY
/// - VK_ERROR_OUT_OF_DEVICE_MEMORY
/// - VK_ERROR_FRAGMENTATION
fn map_host_device_oom_and_fragmentation_err(err: vk::Result) -> crate::DeviceError {
    match err {
        vk::Result::ERROR_FRAGMENTATION => get_oom_err(err),
        other => map_host_device_oom_err(other),
    }
}

/// Maps
///
/// - VK_ERROR_OUT_OF_HOST_MEMORY
/// - VK_ERROR_OUT_OF_DEVICE_MEMORY
/// - VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS_KHR
fn map_host_device_oom_and_ioca_err(err: vk::Result) -> crate::DeviceError {
    map_host_device_oom_err(err)
}

/// Maps
///
/// - VK_ERROR_OUT_OF_HOST_MEMORY
fn map_host_oom_err(err: vk::Result) -> crate::DeviceError {
    match err {
        vk::Result::ERROR_OUT_OF_HOST_MEMORY => get_oom_err(err),
        e => get_unexpected_err(e),
    }
}

/// Maps
///
/// - VK_ERROR_OUT_OF_DEVICE_MEMORY
fn map_device_oom_err(err: vk::Result) -> crate::DeviceError {
    match err {
        vk::Result::ERROR_OUT_OF_DEVICE_MEMORY => get_oom_err(err),
        e => get_unexpected_err(e),
    }
}

/// Maps
///
/// - VK_ERROR_OUT_OF_HOST_MEMORY
/// - VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS_KHR
fn map_host_oom_and_ioca_err(err: vk::Result) -> crate::DeviceError {
    map_host_oom_err(err)
}

/// Maps
///
/// - VK_ERROR_OUT_OF_HOST_MEMORY
/// - VK_ERROR_OUT_OF_DEVICE_MEMORY
/// - VK_PIPELINE_COMPILE_REQUIRED_EXT
/// - VK_ERROR_INVALID_SHADER_NV
fn map_pipeline_err(err: vk::Result) -> crate::DeviceError {
    map_host_device_oom_err(err)
}

/// Returns [`crate::DeviceError::Unexpected`] or panics if the `internal_error_panic`
/// feature flag is enabled.
fn get_unexpected_err(_err: vk::Result) -> crate::DeviceError {
    #[cfg(feature = "internal_error_panic")]
    panic!("Unexpected Vulkan error: {_err:?}");

    #[allow(unreachable_code)]
    crate::DeviceError::Unexpected
}

/// Returns [`crate::DeviceError::OutOfMemory`].
fn get_oom_err(_err: vk::Result) -> crate::DeviceError {
    crate::DeviceError::OutOfMemory
}

/// Returns [`crate::DeviceError::Lost`] or panics if the `device_lost_panic`
/// feature flag is enabled.
fn get_lost_err() -> crate::DeviceError {
    #[cfg(feature = "device_lost_panic")]
    panic!("Device lost");

    #[allow(unreachable_code)]
    crate::DeviceError::Lost
}

#[derive(Clone, Copy, Pod, Zeroable)]
#[repr(C)]
struct RawTlasInstance {
    transform: [f32; 12],
    custom_data_and_mask: u32,
    shader_binding_table_record_offset_and_flags: u32,
    acceleration_structure_reference: u64,
}

/// Arguments to the [`CreateDeviceCallback`].
#[derive(Debug)]
pub struct CreateDeviceCallbackArgs<'arg, 'pnext, 'this>
where
    'this: 'pnext,
{
    /// The extensions to enable for the device. You must not remove anything from this list,
    /// but you may add to it.
    pub extensions: &'arg mut Vec<&'static CStr>,
    /// The physical device features to enable. You may enable features, but must not disable any.
    pub device_features: &'arg mut PhysicalDeviceFeatures,
    /// The queue create infos for the device. You may add or modify queue create infos as needed.
    pub queue_create_infos: &'arg mut Vec<vk::DeviceQueueCreateInfo<'pnext>>,
    /// The create info for the device. You may add or modify things in the pnext chain, but
    /// do not turn features off. Additionally, do not add things to the list of extensions,
    /// or to the feature set, as all changes to that member will be overwritten.
    pub create_info: &'arg mut vk::DeviceCreateInfo<'pnext>,
    /// We need to have `'this` in the struct, so we can declare that all lifetimes coming from
    /// captures in the closure will live longer (and hence satisfy) `'pnext`. However, we
    /// don't actually directly use `'this`
    _phantom: PhantomData<&'this ()>,
}

/// Callback to allow changing the vulkan device creation parameters.
///
/// # Safety:
/// - If you want to add extensions, add the to the `Vec<'static CStr>` not the create info,
///   as the create info value will be overwritten.
/// - Callback must not remove features.
/// - Callback must not change anything to what the instance does not support.
pub type CreateDeviceCallback<'this> =
    dyn for<'arg, 'pnext> FnOnce(CreateDeviceCallbackArgs<'arg, 'pnext, 'this>) + 'this;

/// Arguments to the [`CreateInstanceCallback`].
#[expect(missing_debug_implementations, reason = "TODO?")]
pub struct CreateInstanceCallbackArgs<'arg, 'pnext, 'this>
where
    'this: 'pnext,
{
    /// The extensions to enable for the instance. You must not remove anything from this list,
    /// but you may add to it.
    pub extensions: &'arg mut Vec<&'static CStr>,
    /// The create info for the instance. You may add or modify things in the pnext chain, but
    /// do not turn features off. Additionally, do not add things to the list of extensions,
    /// all changes to that member will be overwritten.
    pub create_info: &'arg mut vk::InstanceCreateInfo<'pnext>,
    /// Vulkan entry point.
    pub entry: &'arg ash::Entry,
    /// We need to have `'this` in the struct, so we can declare that all lifetimes coming from
    /// captures in the closure will live longer (and hence satisfy) `'pnext`. However, we
    /// don't actually directly use `'this`
    _phantom: PhantomData<&'this ()>,
}

/// Callback to allow changing the vulkan instance creation parameters.
///
/// # Safety:
/// - If you want to add extensions, add the to the `Vec<'static CStr>` not the create info,
///   as the create info value will be overwritten.
/// - Callback must not remove features.
/// - Callback must not change anything to what the instance does not support.
pub type CreateInstanceCallback<'this> =
    dyn for<'arg, 'pnext> FnOnce(CreateInstanceCallbackArgs<'arg, 'pnext, 'this>) + 'this;
