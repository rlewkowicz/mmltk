//! Static site images use the fork's Iced shader path. Each renderer owns its
//! own pipeline. Its cache is bounded by the immutable set of compiled imports.
use super::ImageAsset;
use iced::Rectangle;
use iced::widget::shader;
use wgpu::util::DeviceExt;

impl<M> shader::Program<M> for ImageAsset {
    /// Static images need no persistent per-widget shader state.
    type State = ();
    /// Use the compiled asset itself as the deferred draw primitive.
    type Primitive = Self;

    /// Copy the immutable image descriptor into the draw without per-frame decoding.
    fn draw(&self, _: &(), _: iced::mouse::Cursor, _: Rectangle) -> Self {
        *self
    }
}

/// Renderer-local pipeline with one lazy binding per compiled image.
pub(in crate::studio) struct Pipeline {
    /// Quad pipeline using premultiplied alpha blending.
    render: wgpu::RenderPipeline,
    /// Linear filtering used for minification and magnification.
    sampler: wgpu::Sampler,
    /// Cached GPU resource groups indexed by the compiled asset slot.
    bindings: Vec<Option<wgpu::BindGroup>>,
}

impl shader::Pipeline for Pipeline {
    /// Build a premultiplied image pipeline and sampler for the target format.
    fn new(device: &wgpu::Device, _: &wgpu::Queue, format: wgpu::TextureFormat) -> Self {
        let render = crate::view::shared::quad::pipeline(
            device,
            format,
            "site image",
            SHADER,
            None,
            wgpu::BlendState::PREMULTIPLIED_ALPHA_BLENDING,
        );
        let sampler = device.create_sampler(&wgpu::SamplerDescriptor {
            min_filter: wgpu::FilterMode::Linear,
            mag_filter: wgpu::FilterMode::Linear,
            ..Default::default()
        });
        Self {
            render,
            sampler,
            bindings: Vec::new(),
        }
    }
}

impl shader::Primitive for ImageAsset {
    /// Use the static image rendering pipeline for this asset's GPU work.
    type Pipeline = Pipeline;

    /// Upload the image and cache its binding on first use within this renderer.
    fn prepare(
        &self,
        pipeline: &mut Pipeline,
        device: &wgpu::Device,
        queue: &wgpu::Queue,
        _: &Rectangle,
        _: &shader::Viewport,
    ) {
        if pipeline.bindings.len() <= self.slot {
            pipeline.bindings.resize_with(self.slot + 1, || None);
        }
        pipeline.bindings[self.slot].get_or_insert_with(|| {
            let texture = device.create_texture_with_data(
                queue,
                &wgpu::TextureDescriptor {
                    label: Some("site image"),
                    size: wgpu::Extent3d {
                        width: self.size.width,
                        height: self.size.height,
                        depth_or_array_layers: 1,
                    },
                    mip_level_count: 1,
                    sample_count: 1,
                    dimension: wgpu::TextureDimension::D2,
                    format: wgpu::TextureFormat::Rgba8Unorm,
                    usage: wgpu::TextureUsages::TEXTURE_BINDING,
                    view_formats: &[],
                },
                Default::default(),
                self.pixels,
            );
            let view = texture.create_view(&Default::default());
            device.create_bind_group(&wgpu::BindGroupDescriptor {
                label: Some("site image"),
                layout: &pipeline.render.get_bind_group_layout(0),
                entries: &[
                    wgpu::BindGroupEntry {
                        binding: 0,
                        resource: wgpu::BindingResource::TextureView(&view),
                    },
                    wgpu::BindGroupEntry {
                        binding: 1,
                        resource: wgpu::BindingResource::Sampler(&pipeline.sampler),
                    },
                ],
            })
        });
    }

    /// Draw the asset quad through the binding prepared for its slot.
    fn draw(
        &self,
        pipeline: &Pipeline,
        pass: &mut wgpu::RenderPass<'_>,
        bounds: &Rectangle,
        _: &Rectangle<u32>,
        _: &mut shader::Resources,
    ) -> bool {
        let binding = pipeline.bindings[self.slot]
            .as_ref()
            .expect("prepared image");
        pass.set_viewport(bounds.x, bounds.y, bounds.width, bounds.height, 0.0, 1.0);
        pass.set_pipeline(&pipeline.render);
        pass.set_bind_group(0, binding, &[]);
        pass.draw(0..3, 0..1);
        true
    }
}

/// Shader sampling a static premultiplied image onto the widget quad.
const SHADER: &str = r#"
@group(0) @binding(0) var pixels: texture_2d<f32>;
@group(0) @binding(1) var filtering: sampler;
struct Vertex { @builtin(position) position: vec4<f32>, @location(0) uv: vec2<f32> }
@vertex fn vertex(@builtin(vertex_index) index: u32) -> Vertex {
    let uv = array<vec2<f32>, 3>(vec2(0., 0.), vec2(2., 0.), vec2(0., 2.))[index];
    return Vertex(vec4(uv.x * 2. - 1., 1. - uv.y * 2., 0., 1.), uv);
}
@fragment fn fragment(input: Vertex) -> @location(0) vec4<f32> {
    return textureSample(pixels, filtering, input.uv);
}
"#;
