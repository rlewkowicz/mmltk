use std::mem::{offset_of, size_of};

use iced::wgpu::{VertexAttribute, VertexBufferLayout, VertexFormat, VertexStepMode};

const SIZE_MODE_MASK: u32 = 0b001;
const PICKABLE: u32 = 0b010;
const HIDDEN: u32 = 0b100;
const RADIUS_MASK: u32 = !(SIZE_MODE_MASK | PICKABLE | HIDDEN);

/// Shared input to the marker paint and pick passes.
#[repr(C)]
#[derive(Clone, Copy, bytemuck::Pod, bytemuck::Zeroable)]
pub(crate) struct MarkerInstance {
    position: [f32; 2],
    rgba: [f32; 4],
    shape: u32,
    size: f32,
    flags: u32,
}

impl MarkerInstance {
    /// A zero paint radius uses the original size. None hides only the paint.
    pub(crate) fn new(
        position: [f32; 2],
        rgba: [f32; 4],
        shape: u32,
        size: f32,
        size_mode: u32,
        pickable: bool,
        radius: Option<f32>,
    ) -> Self {
        let paint = radius.map_or(HIDDEN, |px| px.to_bits() & RADIUS_MASK);
        let flags = paint | (size_mode & SIZE_MODE_MASK) | if pickable { PICKABLE } else { 0 };
        Self { position, rgba, shape, size, flags }
    }

    pub(crate) const LAYOUT: VertexBufferLayout<'static> = VertexBufferLayout {
        array_stride: size_of::<Self>() as u64,
        step_mode: VertexStepMode::Instance,
        attributes: &[
            VertexAttribute {
                offset: offset_of!(Self, position) as u64,
                shader_location: 0,
                format: VertexFormat::Float32x2,
            },
            VertexAttribute {
                offset: offset_of!(Self, rgba) as u64,
                shader_location: 1,
                format: VertexFormat::Float32x4,
            },
            VertexAttribute {
                offset: offset_of!(Self, shape) as u64,
                shader_location: 2,
                format: VertexFormat::Uint32,
            },
            VertexAttribute {
                offset: offset_of!(Self, size) as u64,
                shader_location: 3,
                format: VertexFormat::Float32,
            },
            VertexAttribute {
                offset: offset_of!(Self, flags) as u64,
                shader_location: 4,
                format: VertexFormat::Uint32,
            },
        ],
    };
}
