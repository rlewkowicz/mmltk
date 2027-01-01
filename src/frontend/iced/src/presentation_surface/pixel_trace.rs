use super::renderer::{LinearBinding, sampling_shader};
use super::{SampleRead, Surface, metadata};
use iced::wgpu;
use std::sync::{Arc, Mutex};

thread_local! {
    //// Thread-local switch for optional pixel sampling diagnostics.
    static ENABLED: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

/// Select whether this thread records pixel probes.
pub(super) fn initialize(enabled: bool) {
    ENABLED.with(|flag| flag.set(enabled));
}

/// Check whether pixel sampling diagnostics are active on this thread.
pub(crate) fn enabled() -> bool {
    ENABLED.with(std::cell::Cell::get)
}

/// Diagnostic sampler retaining one active mapping and the newest pending read independently of
/// display authority. Replacing the pending observation releases the old lease in constant time.
pub(super) struct PixelTrace {
    /// Shared probe resources kept alive through asynchronous GPU completion.
    state: Arc<Probe>,
}

/// One diagnostic sample with a lease on the exact publication.
struct Request {
    /// Frame and geometry from which the probe reads pixels.
    surface: Surface,
    /// Retain the exact graphics read until its encoder finishes or its queued request is
    /// displaced.
    read: Arc<SampleRead>,
    /// Optional typed buffer binding for direct source reads.
    linear: Option<LinearBinding>,
}

/// Work returned from a queue mutation so reentrant actions occur outside its lock. Both starting a
/// probe and releasing its read can reenter the page.
#[derive(Debug, PartialEq, Eq)]
#[must_use]
enum Action<T> {
    /// Start the next mapping after releasing the queue guard.
    Start(
        /// Request transferred to the GPU probe.
        T,
    ),
    /// Release a displaced or declined request outside the lock.
    Release(
        /// Request whose retained resources can now be dropped.
        T,
    ),
    /// The queue requires no immediate action.
    None,
}

/// Bounded diagnostic queue allowing one active and one replacement sample.
struct Requests<T> {
    /// Whether a mapping has been started and awaits settlement.
    active: bool,
    /// Whether new work must be returned for release.
    closed: bool,
    /// Newest sample waiting behind the active operation.
    pending: Option<T>,
}

impl<T> Default for Requests<T> {
    /// Create an open queue with no retained samples.
    fn default() -> Self {
        Self {
            active: false,
            closed: false,
            pending: None,
        }
    }
}

impl<T> Requests<T> {
    /// Start idle work immediately or replace the pending request and return displaced work.
    fn enqueue(&mut self, request: T) -> Action<T> {
        if self.closed {
            Action::Release(request)
        } else if self.active {
            self.pending
                .replace(request)
                .map_or(Action::None, Action::Release)
        } else {
            self.active = true;
            Action::Start(request)
        }
    }

    /// Stop accepting new samples and return any pending request to its owner.
    fn close(&mut self) -> Option<T> {
        self.closed = true;
        self.pending.take()
    }

    /// Advance to the newest request on success or close and release waiting work on failure.
    fn finish(&mut self, succeeded: bool) -> Action<T> {
        self.active = false;
        if !succeeded {
            return self.close().map_or(Action::None, Action::Release);
        }
        match self.pending.take() {
            Some(next) => self.enqueue(next),
            None => Action::None,
        }
    }
}

/// GPU resources shared by successive asynchronous pixel observations.
struct Probe {
    /// Surface allocation associated with the diagnostic texture.
    bound: Surface,
    /// Device used for probe commands and validation scopes.
    device: wgpu::Device,
    /// Submission queue for probe uploads and compute work.
    queue: wgpu::Queue,
    /// Host-readable staging buffer for the sampled pixels.
    buffer: wgpu::Buffer,
    /// Synchronized scheduling state for active and pending requests.
    requests: Mutex<Requests<Request>>,
    /// Compute pipeline sampling selected source coordinates.
    pipeline: wgpu::ComputePipeline,
    /// Texture view retained for the bound image.
    view: wgpu::TextureView,
    /// Resource bindings for the probe dispatch.
    bindings: wgpu::BindGroup,
    /// GPU parameters identifying the requested sample and geometry.
    parameters: wgpu::Buffer,
    /// Device buffer receiving pixel results before readback.
    pixels: wgpu::Buffer,
}

impl PixelTrace {
    /// Allocate reusable probe resources for one imported texture and bound surface.
    pub(super) fn new(
        device: &wgpu::Device,
        queue: &wgpu::Queue,
        texture: &wgpu::Texture,
        bound: Surface,
    ) -> Option<Arc<Self>> {
        if !enabled() {
            return None;
        }
        let validation = device.push_error_scope(wgpu::ErrorFilter::Validation);
        let module = device.create_shader_module(wgpu::ShaderModuleDescriptor {
            label: Some("mmltk sample pixel evidence"),
            source: sampling_shader(PROBE),
        });
        let pipeline = device.create_compute_pipeline(&wgpu::ComputePipelineDescriptor {
            label: Some("mmltk sample pixel evidence"),
            layout: None,
            module: &module,
            entry_point: Some("probe"),
            compilation_options: Default::default(),
            cache: None,
        });
        let buffer = |label, size, usage| {
            device.create_buffer(&wgpu::BufferDescriptor {
                label: Some(label),
                size,
                usage,
                mapped_at_creation: false,
            })
        };
        let parameters = buffer(
            "mmltk probe extent and slot",
            16,
            wgpu::BufferUsages::UNIFORM | wgpu::BufferUsages::COPY_DST,
        );
        let pixels = buffer(
            "mmltk probe pixels",
            25 * 256,
            wgpu::BufferUsages::STORAGE | wgpu::BufferUsages::COPY_SRC,
        );
        let view = texture.create_view(&wgpu::TextureViewDescriptor {
            dimension: Some(wgpu::TextureViewDimension::D2Array),
            ..Default::default()
        });
        let empty = buffer(
            "mmltk empty probe geometry",
            LinearBinding::PARAMETER_BYTES,
            wgpu::BufferUsages::UNIFORM | wgpu::BufferUsages::STORAGE,
        );
        let bindings = device.create_bind_group(&wgpu::BindGroupDescriptor {
            label: Some("mmltk probe sample"),
            layout: &pipeline.get_bind_group_layout(0),
            entries: &[
                wgpu::BindGroupEntry {
                    binding: 0,
                    resource: wgpu::BindingResource::TextureView(&view),
                },
                wgpu::BindGroupEntry {
                    binding: 1,
                    resource: parameters.as_entire_binding(),
                },
                wgpu::BindGroupEntry {
                    binding: 2,
                    resource: pixels.as_entire_binding(),
                },
                wgpu::BindGroupEntry {
                    binding: 3,
                    resource: empty.as_entire_binding(),
                },
                wgpu::BindGroupEntry {
                    binding: 4,
                    resource: empty.as_entire_binding(),
                },
            ],
        });
        let state = Arc::new(Probe {
            bound,
            device: device.clone(),
            queue: queue.clone(),
            pipeline,
            view,
            bindings,
            parameters,
            pixels,
            buffer: buffer(
                "mmltk bounded pixel evidence",
                25 * 256,
                wgpu::BufferUsages::COPY_DST | wgpu::BufferUsages::MAP_READ,
            ),
            requests: Mutex::new(Requests::default()),
        });
        state.report_validation(bound, "create", validation);
        Some(Arc::new(Self { state }))
    }

    /// Queue a nonempty publication for sampling and return any displaced read for release. The
    /// caller may still hold a renderer borrow while preparing the binding.
    pub(super) fn sample(
        &self,
        surface: Surface,
        read: &Arc<SampleRead>,
    ) -> Option<Arc<SampleRead>> {
        let frame = surface.frame?;
        if frame.content_width == 0 || frame.content_height == 0 {
            return None;
        }
        let linear = metadata::linear_binding(frame, |sampling| {
            LinearBinding::new(
                &self.state.device,
                &self.state.queue,
                frame,
                sampling,
                &mut None,
            )
        });
        let request = Request {
            surface,
            read: read.clone(),
            linear,
        };
        let action = self
            .state
            .requests
            .lock()
            .unwrap_or_else(|error| error.into_inner())
            .enqueue(request);
        match action {
            Action::Start(request) => self.state.clone().start(request),
            Action::Release(displaced) => return Some(displaced.read),
            Action::None => {}
        }
        None
    }
}

impl Drop for PixelTrace {
    /// Close the request queue and drop pending work outside its lock.
    fn drop(&mut self) {
        let cancelled = self
            .state
            .requests
            .lock()
            .unwrap_or_else(|error| error.into_inner())
            .close();
        drop(cancelled);
    }
}

impl Probe {
    /// Emit browser probe phase, source identity and any validation error.
    fn trace(bound: Surface, surface: Surface, phase: &str, outcome: bool, error: Option<&str>) {
        #[cfg(target_arch = "wasm32")]
        {
            let error = error
                .and_then(|error| {
                    js_sys::JSON::stringify(&wasm_bindgen::JsValue::from_str(error))
                        .ok()
                        .and_then(|value| value.as_string())
                })
                .unwrap_or_else(|| "null".to_owned());
            super::emit_surface_trace(&format!(
                "{{\"event\":\"iced.surface.pixel_probe\",\"phase\":\"{phase}\",{}, {},\"outcome\":{outcome},\"error\":{error}}}",
                super::surface_trace_fields(surface, surface),
                Self::bound_fields(bound),
            ));
        }
        #[cfg(not(target_arch = "wasm32"))]
        let _ = (bound, surface, phase, outcome, error);
    }

    /// Format diagnostic fields describing the allocation to which the probe is bound.
    #[cfg(target_arch = "wasm32")]
    fn bound_fields(bound: Surface) -> String {
        let frame = bound.frame.expect("probe texture has an exact source");
        format!(
            "\"bound_surface\":\"{:016x}{:016x}\",\"bound_source\":\"{:016x}{:016x}\",\"bound_slot\":{},\"bound_direct_sampling\":{},\"bound_width\":{},\"bound_height\":{},\"bound_publication\":{}",
            bound.high,
            bound.low,
            frame.source_high,
            frame.source_low,
            frame.slot,
            frame.direct_sampling,
            bound.width,
            bound.height,
            frame.presentation_revision,
        )
    }

    /// Pop the validation scope immediately and report its asynchronous result separately.
    fn report_validation(
        &self,
        surface: Surface,
        phase: &'static str,
        scope: wgpu::ErrorScopeGuard,
    ) {
        // Pop now, before any unrelated work can run. Awaiting only reports
        // the result; it must never extend the device's error scope.
        let result = scope.pop();
        #[cfg(target_arch = "wasm32")]
        {
            use iced::Executor as _;
            let bound = self.bound;
            iced::executor::Default::new()
                .expect("browser executor")
                .spawn(async move {
                    let error = result.await.map(|error| error.to_string());
                    Self::trace(bound, surface, phase, error.is_none(), error.as_deref());
                });
        }
        #[cfg(not(target_arch = "wasm32"))]
        let _ = (surface, phase, result);
    }

    /// Submit a five-by-five probe. Release the read on GPU completion independently of the
    /// diagnostic buffer mapping.
    fn start(self: Arc<Self>, request: Request) {
        let surface = request.surface;
        let frame = surface.frame.expect("validated sample probe frame");
        let coordinate = |index: usize, size: u32| {
            [
                0,
                191.min(size - 1),
                383.min(size - 1),
                (size - 1) / 2,
                size - 1,
            ][index]
        };
        let coordinates: [(u32, u32); 25] = std::array::from_fn(|index| {
            (
                coordinate(index % 5, frame.content_width),
                coordinate(index / 5, frame.content_height),
            )
        });
        let validation = self.device.push_error_scope(wgpu::ErrorFilter::Validation);
        let mut encoder = self
            .device
            .create_command_encoder(&wgpu::CommandEncoderDescriptor {
                label: Some("mmltk receiver pixel evidence"),
            });
        let mut parameters = [0u8; 16];
        for (index, value) in [
            frame.content_width,
            frame.content_height,
            if frame.direct_sampling { 0 } else { frame.slot },
            // An echoed diagnostic word identifies stale probe output without
            // participating in publication or resource ownership decisions.
            frame.presentation_revision as u32,
        ]
        .into_iter()
        .enumerate()
        {
            parameters[index * 4..index * 4 + 4].copy_from_slice(&value.to_le_bytes());
        }
        self.queue.write_buffer(&self.parameters, 0, &parameters);
        let typed = request.linear.as_ref().map(|binding| {
            self.device.create_bind_group(&wgpu::BindGroupDescriptor {
                label: Some("mmltk occupied linear sample probe"),
                layout: &self.pipeline.get_bind_group_layout(0),
                entries: &[
                    wgpu::BindGroupEntry {
                        binding: 0,
                        resource: wgpu::BindingResource::TextureView(&self.view),
                    },
                    wgpu::BindGroupEntry {
                        binding: 1,
                        resource: self.parameters.as_entire_binding(),
                    },
                    wgpu::BindGroupEntry {
                        binding: 2,
                        resource: self.pixels.as_entire_binding(),
                    },
                    wgpu::BindGroupEntry {
                        binding: 3,
                        resource: binding.pixels.as_entire_binding(),
                    },
                    wgpu::BindGroupEntry {
                        binding: 4,
                        resource: binding.parameters.as_entire_binding(),
                    },
                ],
            })
        });
        {
            let mut pass = encoder.begin_compute_pass(&wgpu::ComputePassDescriptor {
                label: Some("mmltk sample read evidence"),
                timestamp_writes: None,
            });
            pass.set_pipeline(&self.pipeline);
            pass.set_bind_group(0, typed.as_ref().unwrap_or(&self.bindings), &[]);
            pass.dispatch_workgroups(1, 1, 1);
        }
        // The external image remains a shader resource, including on hidden
        // pages. A texture-to-buffer copy would leave it in COPY_SRC layout.
        encoder.copy_buffer_to_buffer(&self.pixels, 0, &self.buffer, 0, 25 * 256);
        // The read's physical custody follows the copy's encoder separately
        // from optional mapping success, request coalescing and owner disposal.
        let bound = self.bound;
        encoder.on_submitted_work_done(move || {
            drop(request.read);
            // This callback has no GPU status parameter. Record its arrival,
            // independently from validation and the map's explicit result.
            Self::trace(bound, surface, "submit_callback", true, None);
        });
        self.queue.submit([encoder.finish()]);
        self.report_validation(surface, "submit_validation", validation);
        Self::trace(bound, surface, "submit_returned", true, None);
        let buffer = self.buffer.clone();
        let callback_buffer = buffer.clone();
        let mapping = self.clone();
        let validation = self.device.push_error_scope(wgpu::ErrorFilter::Validation);
        buffer.slice(..).map_async(wgpu::MapMode::Read, move |result| {
            let error = result.as_ref().err().map(|error| error.to_string());
            Self::trace(bound, surface, "map_completed", result.is_ok(), error.as_deref());
            if result.is_ok() {
                {
                    let bytes = callback_buffer.slice(..).get_mapped_range();
                    for (index, &(x, y)) in coordinates.iter().enumerate() {
                        let offset = index * 256;
                        let word = |index: usize| {
                            let start = offset + index * 4;
                            u32::from_le_bytes(bytes[start..start + 4].try_into().expect("four-byte probe word"))
                        };
                        let rgba = word(0);
                        #[cfg(target_arch = "wasm32")]
                        super::emit_surface_trace(&format!(
                            "{{\"event\":\"iced.surface.pixel\",{}, {},\"sample_index\":{index},\"sample_x\":{x},\"sample_y\":{y},\"sample_rgba\":{rgba},\"typed_source\":{},\"probe_stamp\":{},\"probe_width\":{},\"probe_height\":{},\"probe_layer\":{},\"texture_width\":{},\"texture_height\":{},\"texture_layers\":{},\"probe_request_word\":{}}}",
                            super::surface_trace_fields(surface, surface),
                            Self::bound_fields(bound), word(9)!=0, word(1), word(2), word(3), word(4),
                            word(5), word(6), word(7), word(8),
                        ));
                        #[cfg(not(target_arch = "wasm32"))]
                        let _ = (x, y, rgba);
                    }
                }
                callback_buffer.unmap();
            }
            // Device-loss/error completion clears the one pending sample hold;
            // successful unmapping immediately admits the newest request.
            let action = self.requests.lock().unwrap_or_else(|error| error.into_inner()).finish(result.is_ok());
            match action {
                Action::Start(next) => self.start(next),
                Action::Release(cancelled) => drop(cancelled),
                Action::None => {}
            }
        });
        mapping.report_validation(surface, "map_validation", validation);
    }
}

#[cfg(test)]
mod tests {
    use super::{Action, Mutex, Requests, SampleRead};
    use crate::presentation_surface::{accept_publication, assert_releases, reset_test_releases};
    use crate::view_model::test_support::physical_frame;

    #[test]
    fn overlapping_probes_keep_only_the_latest_owned_request() {
        let mut requests = Requests::default();
        assert_eq!(requests.enqueue(1), Action::Start(1));
        assert_eq!(requests.enqueue(2), Action::None);
        assert_eq!(requests.enqueue(3), Action::Release(2));
        assert_eq!(requests.finish(true), Action::Start(3));
        assert!(requests.active);
        assert_eq!(requests.finish(true), Action::None);
        assert!(!requests.active);
        assert_eq!(requests.enqueue(4), Action::Start(4));
        assert_eq!(requests.enqueue(5), Action::None);
        assert_eq!(requests.finish(false), Action::Release(5));
        assert_eq!(requests.enqueue(6), Action::Release(6));
        assert!(!requests.active && requests.closed && requests.pending.is_none());
    }

    #[test]
    fn owner_drop_discards_pending_work_without_restarting_the_active_probe() {
        for disposed in [false, true] {
            reset_test_releases();
            let requests = Mutex::new(Requests::default());
            let frames = [1, 2, 3, 4].map(|id| {
                let mut frame = physical_frame(1, id, id, 8, 8);
                frame.high = id;
                frame
            });
            let enqueue = |frame| {
                assert!(accept_publication(frame));
                let read = SampleRead::acquire(frame).unwrap();
                requests.lock().unwrap().enqueue(read)
            };
            let Action::Start(submitted) = enqueue(frames[0]) else {
                panic!("first mapping")
            };
            assert!(matches!(enqueue(frames[1]), Action::None));
            let Action::Release(replaced) = enqueue(frames[2]) else {
                panic!("displaced request")
            };
            assert_releases(&[]);
            drop(replaced);
            assert_releases(&[frames[1]]);

            let cancelled = if disposed {
                let cancelled = requests.lock().unwrap().close().unwrap();
                assert!(requests.lock().unwrap().active);
                cancelled
            } else {
                let action = requests.lock().unwrap().finish(false);
                let Action::Release(cancelled) = action else {
                    panic!("failed mapping")
                };
                cancelled
            };
            let Action::Release(refused) = enqueue(frames[3]) else {
                panic!("closed probe")
            };
            assert!(matches!(
                requests.lock().unwrap().finish(true),
                Action::None
            ));
            assert!(requests.lock().unwrap().close().is_none());
            assert_releases(&[frames[1]]);
            drop(cancelled);
            drop(refused);
            assert_releases(&[frames[1], frames[2], frames[3]]);
            // The submitted encoder owns its read beyond mapping failure or disposal.
            drop(submitted);
            assert_releases(&[frames[1], frames[2], frames[3], frames[0]]);
        }
    }
}

/// Compute shader for gathering diagnostic pixels from the selected source.
const PROBE: &str = r#"
@group(0) @binding(0) var sample: texture_2d_array<f32>;
@group(0) @binding(1) var<uniform> parameters: vec4<u32>;
@group(0) @binding(2) var<storage, read_write> pixels: array<u32>;
fn coordinate(index: u32, size: u32) -> u32 {
    switch index {
        case 0u: { return 0u; }
        case 1u: { return min(191u, size - 1u); }
        case 2u: { return min(383u, size - 1u); }
        case 3u: { return (size - 1u) / 2u; }
        default: { return size - 1u; }
    }
}
@compute @workgroup_size(25)
fn probe(@builtin(local_invocation_index) index: u32) {
    let xy = vec2<i32>(i32(coordinate(index % 5u, parameters.x)), i32(coordinate(index / 5u, parameters.y)));
    if sampling.src_bytes!=0u {
        pixels[index*64u]=pack4x8unorm(vec4<f32>(source_pixel(u32(xy.x),u32(xy.y)),1.0));
    } else {
        pixels[index * 64u] = pack4x8unorm(textureLoad(sample, xy, i32(parameters.z), 0));
    }
    pixels[index*64u+9u]=sampling.src_bytes;
    // Existing per-sample padding carries effect-only execution evidence.
    let dimensions = textureDimensions(sample, 0);
    pixels[index * 64u + 1u] = 0x4d4d4c54u;
    pixels[index * 64u + 2u] = parameters.x;
    pixels[index * 64u + 3u] = parameters.y;
    pixels[index * 64u + 4u] = parameters.z;
    pixels[index * 64u + 5u] = dimensions.x;
    pixels[index * 64u + 6u] = dimensions.y;
    pixels[index * 64u + 7u] = textureNumLayers(sample);
    pixels[index * 64u + 8u] = parameters.w;
}
"#;
