//! Alpha-composited Iced primitives share the same unbuffered quad pipeline.
//! Site images own their textures. Small analytic widgets share a retained
//! uniform binding per widget, with a separate pipeline per shader and device.
use iced::Rectangle;
use iced::widget::shader;
use std::sync::{Arc, Mutex};

/// Build a bufferless WGSL render pipeline with caller-supplied target format, layout and blending.
pub(crate) fn pipeline(
    device: &wgpu::Device,
    format: wgpu::TextureFormat,
    label: &str,
    source: &str,
    layout: Option<&wgpu::PipelineLayout>,
    blend: wgpu::BlendState,
) -> wgpu::RenderPipeline {
    let module = device.create_shader_module(wgpu::ShaderModuleDescriptor {
        label: Some(label),
        source: wgpu::ShaderSource::Wgsl(source.into()),
    });
    device.create_render_pipeline(&wgpu::RenderPipelineDescriptor {
        label: Some(label),
        layout,
        vertex: wgpu::VertexState {
            module: &module,
            entry_point: Some("vertex"),
            buffers: &[],
            compilation_options: Default::default(),
        },
        fragment: Some(wgpu::FragmentState {
            module: &module,
            entry_point: Some("fragment"),
            targets: &[Some(wgpu::ColorTargetState {
                format,
                blend: Some(blend),
                write_mask: wgpu::ColorWrites::ALL,
            })],
            compilation_options: Default::default(),
        }),
        primitive: Default::default(),
        depth_stencil: None,
        multisample: Default::default(),
        multiview_mask: None,
        cache: None,
    })
}

/// Defines a quad shader with one aligned four-float vector per uniform row.
pub(super) trait Paint<const N: usize>: std::fmt::Debug + Send + Sync + 'static {
    /// Debug name applied to the shader and associated GPU resources.
    const LABEL: &'static str;
    /// WGSL program providing vertex and fragment entry points.
    const SOURCE: &'static str;
    /// Number of quads to draw per primitive, defaulting to one.
    const INSTANCES: u32 = 1;
    /// Encode widget bounds and display scale into the shader's uniform rows.
    fn params(&self, bounds: &Rectangle, scale: f32) -> [[f32; 4]; N];
}

/// Shares a widget's retained GPU binding across successive paint primitives.
#[derive(Clone, Default, Debug)]
pub(super) struct Resources<const N: usize>(
    /// Shared synchronized storage for an optional device-specific binding.
    Arc<Mutex<Option<Binding<N>>>>,
);

/// Holds uniform data and its binding for one pipeline instance.
#[derive(Debug)]
struct Binding<const N: usize> {
    /// Pipeline identity used to reject resources created for a different device context.
    device: u64,
    /// GPU buffer receiving packed four-float rows.
    uniform: wgpu::Buffer,
    /// Bind group exposing the uniform at slot zero.
    group: wgpu::BindGroup,
    /// Last uploaded values used to skip redundant writes.
    last: [[f32; 4]; N],
}

/// Pairs one paint specification with a widget's reusable binding.
#[derive(Debug)]
pub(super) struct Painted<P, const N: usize> {
    /// Current shader inputs used to derive uniform values.
    pub paint: P,
    /// Retained resources shared with previous draws of this widget.
    pub resources: Resources<N>,
}

/// Specializes the shared quad pipeline for one paint type and uniform layout.
pub(super) struct Pipeline<P, const N: usize> {
    /// Instance identifier used to match retained GPU resources.
    identity: u64,
    /// Alpha-blended pipeline created for this shader and target format.
    render: wgpu::RenderPipeline,
    /// Associates the pipeline with its paint type without storing a paint value.
    marker: std::marker::PhantomData<P>,
}

impl<P: Paint<N>, const N: usize> shader::Pipeline for Pipeline<P, N> {
    /// Compile the paint shader and assign a fresh pipeline identity.
    fn new(device: &wgpu::Device, _: &wgpu::Queue, format: wgpu::TextureFormat) -> Self {
        /// Atomic sequence supplying unique identities to new pipeline instances.
        static NEXT_DEVICE: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(1);
        Self {
            identity: NEXT_DEVICE.fetch_add(1, std::sync::atomic::Ordering::Relaxed),
            render: pipeline(
                device,
                format,
                P::LABEL,
                P::SOURCE,
                None,
                wgpu::BlendState::ALPHA_BLENDING,
            ),
            marker: std::marker::PhantomData,
        }
    }
}

impl<P: Paint<N>, const N: usize> shader::Primitive for Painted<P, N> {
    /// Select the matching pipeline for this paint type and uniform row count.
    type Pipeline = Pipeline<P, N>;
    /// Rebuild mismatched device bindings and upload uniforms only when new or changed.
    fn prepare(
        &self,
        pipeline: &mut Self::Pipeline,
        device: &wgpu::Device,
        queue: &wgpu::Queue,
        bounds: &Rectangle,
        viewport: &shader::Viewport,
    ) {
        let params = self.paint.params(bounds, viewport.scale_factor());
        let mut retained = self.resources.0.lock().expect(P::LABEL);
        if let Some(binding) = retained.as_mut().filter(|b| b.device == pipeline.identity) {
            if binding.last == params {
                return;
            }
            binding.last = params;
        } else {
            let uniform = device.create_buffer(&wgpu::BufferDescriptor {
                label: Some(P::LABEL),
                size: std::mem::size_of_val(&params) as u64,
                usage: wgpu::BufferUsages::UNIFORM | wgpu::BufferUsages::COPY_DST,
                mapped_at_creation: false,
            });
            let group = device.create_bind_group(&wgpu::BindGroupDescriptor {
                label: Some(P::LABEL),
                layout: &pipeline.render.get_bind_group_layout(0),
                entries: &[wgpu::BindGroupEntry {
                    binding: 0,
                    resource: uniform.as_entire_binding(),
                }],
            });
            *retained = Some(Binding {
                device: pipeline.identity,
                uniform,
                group,
                last: params,
            });
        }
        let bytes = params.map(|row| row.map(f32::to_ne_bytes));
        queue.write_buffer(
            &retained.as_ref().expect(P::LABEL).uniform,
            0,
            bytes.as_flattened().as_flattened(),
        );
    }
    /// Report the draw as handled, issuing six vertices per instance only with a matching pipeline
    /// binding.
    fn draw(
        &self,
        pipeline: &Self::Pipeline,
        pass: &mut wgpu::RenderPass<'_>,
        bounds: &Rectangle,
        _: &Rectangle<u32>,
        _: &mut shader::Resources,
    ) -> bool {
        let retained = self.resources.0.lock().expect(P::LABEL);
        if let Some(binding) = retained.as_ref().filter(|b| b.device == pipeline.identity) {
            pass.set_viewport(bounds.x, bounds.y, bounds.width, bounds.height, 0.0, 1.0);
            pass.set_pipeline(&pipeline.render);
            pass.set_bind_group(0, &binding.group, &[]);
            pass.draw(0..6, 0..P::INSTANCES);
        }
        true
    }
}
